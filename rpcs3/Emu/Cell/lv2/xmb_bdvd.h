#pragma once

#include "util/types.hpp"

#include <array>
#include <span>

namespace xmb_bdvd
{
	constexpr u8 ps3_bd = 0x71;
	constexpr u64 get_profile = 0x11;
	constexpr u64 atapi = 0x01;

	struct reply
	{
		alignas(8) std::array<u8, 8> bytes{};
		u32 size = 0;
	};

	// A folder-backed disc has no raw sectors. Only answer identification
	// requests. Zero size means leave this command to the existing handler.
	constexpr reply identify(u64 cmd, std::span<const u8> cdb)
	{
		if (cmd == get_profile)
		{
			return {{0, 0, 0, ps3_bd}, 4};
		}

		if (cmd != atapi || cdb.size() < 10)
		{
			return {};
		}

		// MMC 10-byte commands specify the allocation length in bytes 7-8.
		const u32 allocation = (u32{cdb[7]} << 8) | cdb[8];
		const u32 size = allocation < 8 ? allocation : 8;
		switch (cdb[0])
		{
		case 0x46: // GET CONFIGURATION: header with the current PS3 BD-ROM profile
			return {{0, 0, 0, 4, 0, 0, 0xff, ps3_bd}, size};
		case 0x4a: // GET EVENT STATUS NOTIFICATION: polled media class
			if ((cdb[1] & 1) && (cdb[4] & 0x10))
			{
				// Tray closed, media present. Polling is not a new insertion.
				return {{0, 6, 4, 0x10, 0, 2, 0, 0}, size};
			}
			break;
		}
		return {};
	}
}
