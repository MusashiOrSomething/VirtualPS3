#pragma once

#include "util/types.hpp"

#include <array>
#include <cstdlib>
#include <optional>
#include <string_view>

namespace xmb_bdvd
{
	// The normal build stays poll-only. Opt in for one process, with no
	// persistent setting and no changes to LLVM's generated code or cache.
	enum class trace_mode { off, full, event_only };

	constexpr trace_mode parse_trace_mode(std::string_view value)
	{
		// "event" keeps the original boot reply to isolate the manual event.
		if (value == "event")
		{
			return trace_mode::event_only;
		}
		return value == "1" ? trace_mode::full : trace_mode::off;
	}

	inline trace_mode requested_mode()
	{
		const auto* value = std::getenv("VIRTUALPS3_XMB_TRACE");
		return value ? parse_trace_mode(value) : trace_mode::off;
	}

	inline bool trace_requested()
	{
		return requested_mode() != trace_mode::off;
	}

	struct trace_session
	{
		bool enabled = false;
		bool polled = false;
		bool sent = false;

		constexpr bool can_notify(bool passive) const
		{
			return enabled && polled && !sent && !passive;
		}
	};

	// Only inspect ordinary non-updating, immediate integer loads. The PPU
	// interpreter still executes the original operation with its normal rules.
	constexpr std::optional<u32> trace_load_address(u32 op, u64 base)
	{
		switch (op >> 26)
		{
		case 32: // lwz
		case 34: // lbz
		case 40: // lhz
		case 42: // lha
			break;
		case 58: // ld / lwa (DS-form)
			if (op & 1)
			{
				return {};
			}
			op &= ~3u;
			break;
		default:
			return {};
		}

		const u32 ra = (op >> 16) & 31;
		return (ra ? static_cast<u32>(base) : 0u) + static_cast<u32>(static_cast<s16>(op));
	}

	// StorageDriverAccess can receive a null first argument before it calls
	// the core getter. Retain recent caller loads, register copies and changes
	// to the low word of r3, without saving firmware bytes or register contents.
	struct caller_history
	{
		struct step
		{
			u32 pc;
			u32 opcode;
			u32 target;
			u32 source;
			std::optional<u32> address;
			bool zero;
		};

		std::array<step, 32> steps{};
		usz next = 0;
		usz count = 0;

		template <typename Registers>
		void record(u32 pc, u32 op, std::optional<u32> address, u32 old_arg, const Registers& regs)
		{
			const u32 rt = (op >> 21) & 31;
			const u32 ra = (op >> 16) & 31;
			const bool copy = (op & 0xfc0007fe) == 0x7c000378 && rt == ((op >> 11) & 31); // mr
			const bool clear_high = (op & 0xfc00fffe) == 0x78000020; // clrldi ...,32
			const bool transfer = copy || clear_high;
			if (!address && !transfer && old_arg == static_cast<u32>(regs[3]))
			{
				return;
			}

			// 32 marks a change from an instruction we didn't decode.
			const u32 target = address ? rt : transfer ? ra : 3;
			const u32 source = address ? ra : transfer ? rt : 32;
			steps[next] = {pc, op >> 26, target, source, address, static_cast<u32>(regs[target]) == 0};
			next = (next + 1) % steps.size();
			if (count < steps.size())
			{
				++count;
			}
		}

		template <typename Visitor>
		void visit(Visitor visitor) const
		{
			for (usz i = 0; i < count; ++i)
			{
				visitor(steps[(next + steps.size() - count + i) % steps.size()]);
			}
		}
	};
}
