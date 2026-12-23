#pragma once

#include "util/types.hpp"

#include <array>
#include <optional>

namespace xmb_bdvd
{
	// A diagnostic snapshot, never a condition for executing guest code.
	// Read only aligned guest words. No writes, callbacks into VSH or raw dumps.
	struct core_snapshot
	{
		const char* status;
		u32 steps = 0;
		u32 opcode = 0;
		u32 loads = 0;
	};

	template <typename Reader>
	core_snapshot inspect_core(u32 getter_opd, u32 storage_opd, Reader read)
	{
		// Relative branch with link, no absolute addressing.
		auto calls_getter = [](u32 driver, u32 call, u32 target)
		{
			const s32 displacement = static_cast<s32>((call & 0x03fffffc) << 6) >> 6;
			return (call & 0xfc000003) == 0x48000001 && static_cast<s64>(driver) + 0x44 + displacement == target;
		};

		auto word = [&](u32 base, u32 offset, u32& out)
		{
			return base && !(base & 3) && base <= 0xffffffffu - offset && read(base + offset, out);
		};

		u32 entry = 0, toc = 0;
		if (!word(getter_opd, 0, entry) || !word(getter_opd, 4, toc) || !entry || !toc)
		{
			return {"getter unavailable"};
		}

		// Resolve only short, straight-line getters based on the descriptor's
		// TOC or constants. Never follow control flow or guess caller registers.
		std::array<std::optional<u32>, 32> regs{};
		regs[2] = toc;
		core_snapshot result{"getter limit"};
		for (u32 i = 0; i < 12; ++i)
		{
			u32 op = 0;
			if (!word(entry, i * 4, op))
			{
				return {"getter unreadable", i};
			}

			result.steps = i + 1;
			result.opcode = op >> 26;
			if (op == 0x4e800020) // blr
			{
				if (!regs[3])
				{
					return {"unknown return", i + 1};
				}

				const u32 core = *regs[3];
				if (!core)
				{
					result.status = "null core";
					return result;
				}

				// Check the observed StorageDriverAccess call and both loads
				// before interpreting any fields. Layouts may differ by firmware.
				u32 driver = 0, driver_toc = 0, call = 0, first = 0, second = 0;
				if (!word(storage_opd, 0, driver) || !word(storage_opd, 4, driver_toc) || driver_toc != toc ||
					!word(driver, 0x44, call) || !word(driver, 0x48, first) || !word(driver, 0x5c, second) ||
					!calls_getter(driver, call, entry) ||
					first != 0x8123002c || second != 0x80090068)
				{
					result.status = "core nonzero, unrecognized storage layout";
					return result;
				}

				u32 slot = 0, field = 0;
				if (!word(core, 0x2c, slot))
				{
					result.status = "core field unreadable";
				}
				else if (!slot)
				{
					result.status = "null storage slot";
				}
				else if (!word(slot, 0x68, field))
				{
					result.status = "storage field unreadable";
				}
				else
				{
					result.status = field ? "chain readable, field nonzero" : "chain readable, field zero";
				}
				return result;
			}

			if (op == 0x60000000) // nop
			{
				continue;
			}

			const u32 rt = (op >> 21) & 31;
			const u32 ra = (op >> 16) & 31;
			const u32 rb = (op >> 11) & 31;
			// Only the low 32 bits are used in the guest address space.
			if (((op & 0xfc0007ff) == 0x7c000378 && rt == rb) || // mr
				(op & 0xfc00ffff) == 0x78000020) // clrldi ...,32
			{
				regs[ra] = regs[rt];
				continue;
			}
			const bool load_double = result.opcode == 58 && !(op & 3); // ld, no update
			if (result.opcode != 14 && result.opcode != 15 && result.opcode != 32 && !load_double)
			{
				result.status = "unsupported getter";
				return result;
			}
			if (ra && !regs[ra])
			{
				result.status = "caller-dependent getter";
				return result;
			}

			const u32 base = ra ? *regs[ra] : 0;
			const u32 imm = static_cast<u32>(static_cast<s16>(op));
			switch (result.opcode)
			{
			case 14: regs[rt] = base + imm; break; // addi
			case 15: regs[rt] = base + (imm << 16); break; // addis
			case 32: // lwz
			case 58: // ld, low word at +4 on big-endian PPU
			{
				const s64 addr = static_cast<s64>(base) + static_cast<s16>(op);
				u32 value = 0;
				if (addr <= 0 || addr > 0xffffffffll || !word(static_cast<u32>(addr), load_double ? 4 : 0, value))
				{
					result.status = "getter load unreadable";
					return result;
				}
				++result.loads;
				regs[rt] = value;
				break;
			}
			}
		}
		return result;
	}
}
