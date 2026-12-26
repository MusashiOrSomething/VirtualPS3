#pragma once

#include "util/types.hpp"

#include <cstdlib>
#include <optional>
#include <string_view>

namespace xmb_bdvd
{
	// The normal build stays poll-only. Opt in for one process, with no
	// persistent setting and no changes to LLVM's generated code or cache.
	inline bool trace_requested()
	{
		const auto* value = std::getenv("VIRTUALPS3_XMB_TRACE");
		return value && std::string_view(value) == "1";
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
}
