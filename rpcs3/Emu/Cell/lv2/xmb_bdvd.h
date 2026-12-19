#pragma once

#include "util/types.hpp"

#include <array>
#include <span>

namespace xmb_bdvd
{
	constexpr u8 ps3_bd = 0x71;
	constexpr u64 get_profile = 0x11;
	constexpr u64 atapi = 0x01;

	// The initial GET PROFILE runs during media database initialization.
	// Wait for a separate drive request from the running shell. VSH follows
	// each async command with another configuration of the same queue.
	struct boot_probe
	{
		enum class phase { idle, profile_sent, waiting_for_menu, query_sent };
		phase state = phase::idle;

		void sent(u64 cmd, bool menu_started)
		{
			if (cmd == get_profile)
			{
				state = phase::profile_sent;
			}
			else if (cmd == atapi && menu_started && state == phase::waiting_for_menu)
			{
				state = phase::query_sent;
			}
		}

		bool reconfigured()
		{
			if (state == phase::query_sent)
			{
				state = phase::idle;
				return true;
			}
			if (state == phase::profile_sent)
			{
				state = phase::waiting_for_menu;
			}
			return false;
		}
	};

	// A cold-boot disc is announced once. A full queue can accept the
	// mounting event but reject the insertion, so remember each separately.
	struct insertion
	{
		bool ready = false;
		bool mounting_sent = false;
		bool inserted = false;

		template <typename Send>
		void notify(Send send)
		{
			if (!ready || inserted)
			{
				return;
			}

			if (!mounting_sent)
			{
				mounting_sent = send(7, 0);
			}
			if (mounting_sent)
			{
				inserted = send(3, u64{ps3_bd} << 32);
			}
		}
	};

	struct reply
	{
		alignas(8) std::array<u8, 34> bytes{};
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
		case 0x51: // READ DISC INFORMATION, standard data only
			if ((cdb[1] & 7) == 0)
			{
				// Finalized read-only disc with one session and one track.
				// The two-byte length excludes itself, even on a short read.
				return {{0, 32, 0x0e, 1, 1, 1, 1}, allocation < 34 ? allocation : 34};
			}
			break;
		}
		return {};
	}
}
