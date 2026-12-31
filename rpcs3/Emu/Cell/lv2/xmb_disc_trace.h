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
	enum class trace_mode { off, full, event_only, bind };

	constexpr trace_mode parse_trace_mode(std::string_view value)
	{
		// "event" keeps the original boot reply to isolate the manual event.
		if (value == "event")
		{
			return trace_mode::event_only;
		}
		if (value == "bind")
		{
			return trace_mode::bind;
		}
		return value == "1" ? trace_mode::full : trace_mode::off;
	}

	constexpr bool full_profile(trace_mode mode)
	{
		return mode == trace_mode::full || mode == trace_mode::bind;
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

	// Relative to the resolved x3 StorageDriverAccess entry on the observed
	// VSH layout. Never infer a drive argument from a fixed guest address.
	constexpr bool driver_load(u32 driver, u32 pc, u32 op)
	{
		return driver >= 0x10284 && pc == driver - 0x284 && (op & 0xfc1fffff) == 0x80030000; // lwz ...,0(r3)
	}

	struct drive_probe
	{
		u32 service = 0;
		u32 bd_service = 0;
		u32 fd_slot = 0;
		u32 fd = 0;
		u32 driver = 0;
		u32 context = 0;
		bool polled = false;
		bool armed = false;

		constexpr u32 slot() const
		{
			const u32 base = service ? service : bd_service;
			return base >= 0x10000 && !(base & 3) && base <= 0xffffffbcu ? base + 0x40 : 0;
		}

		constexpr bool matches(u32 entry, u32 source) const
		{
			return armed && polled && context && driver == entry && entry && fd && fd_slot &&
				service == bd_service && source && source == slot();
		}
	};

	// A job may make many unrelated calls. Only associate a load with the
	// following storage syscall on this same interpreter thread, for a short
	// instruction window. A nested sample restores the outer one on exit.
	struct profile_sample
	{
		u32 driver = 0;
		u32 context = 0;
		u32 fd_slot = 0;
		u32 remaining = 0;
		bool saw_fd = false;
		bool finished = false;
		u32 fd_load_pc = 0;

		constexpr void observe(u32 pc, u32 op, u64 base, u64 arg)
		{
			if (driver_load(driver, pc, op))
			{
				context = static_cast<u32>(arg);
				remaining = 4096;
				saw_fd = false;
			}
			if ((op >> 26) == 32 && ((op >> 16) & 31) && static_cast<u32>(base) + static_cast<u32>(static_cast<s16>(op)) == fd_slot)
			{
				fd_load_pc = pc;
				saw_fd = remaining != 0;
			}
			remaining -= remaining != 0;
		}
	};

	inline thread_local profile_sample* active_sample = nullptr;

	struct sample_scope
	{
		profile_sample* previous = active_sample;
		explicit sample_scope(profile_sample& sample) { active_sample = &sample; }
		sample_scope(const sample_scope&) = delete;
		sample_scope& operator=(const sample_scope&) = delete;
		~sample_scope() { active_sample = previous; }
	};

	void observe_service(bool bd, u32 base);
	u32 profile_slot();
	u32 bind_disc_info(u32 driver, u32 source);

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

		// Only the last assignment to r3 can supply this call. An intervening
		// register copy or a different caller invalidates the observation.
		u32 disc_info_source(u32 driver, u64 link) const
		{
			if (!driver || link != u64{driver} + 0x3c30)
			{
				return 0;
			}
			u32 source = 0;
			visit([&](const step& item)
			{
				if (item.target == 3)
				{
					source = item.opcode == 32 && item.source == 27 && item.zero && item.pc == link - 0x5c
						? item.address.value_or(0) : 0;
				}
			});
			return source;
		}
	};
}
