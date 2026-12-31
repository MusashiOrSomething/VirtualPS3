#pragma once

#include "util/types.hpp"

#include <array>
#include <optional>
#include <span>
#include <string_view>

namespace xmb_bdvd
{
	// Boot mounts precede storage_manager initialization. Runtime swaps also
	// update media status and the existing Emulation menu.
	bool mount_paths(std::string_view root, std::string_view game);
	bool unmount_paths();
	void start_session();
	bool insert(std::string_view root, std::string_view game);
	bool eject();

	constexpr u8 ps3_bd = 0x71;
	// The drive's GET CONFIGURATION response has a two-byte Current Profile.
	constexpr u16 ps3_bd_profile = 0xff00 | ps3_bd;
	constexpr u64 insertion_data = u64{ps3_bd_profile} << 32;
	constexpr u64 get_profile = 0x11;
	constexpr u64 atapi = 0x01;
	constexpr u8 set_cd_speed = 0xbb;
	constexpr u32 speed_packet_size = 12;

	// MMC SET CD SPEED has no data phase. Bytes 2 and 3 hold the read
	// speed hint in kB/s. A folder-backed drive has no spindle to adjust.
	constexpr std::optional<u32> speed_hint(u64 cmd, std::span<const u8> packet)
	{
		if (cmd != atapi || packet.size() < speed_packet_size || packet[0] != set_cd_speed)
		{
			return {};
		}
		return (u32{packet[2]} << 8) | packet[3];
	}

	struct reply
	{
		alignas(8) std::array<u8, 34> bytes{};
		u32 size = 0;
		bool media_poll = false;
		bool disc_info = false;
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
			return {{0, 0, 0, 4, 0, 0, ps3_bd_profile >> 8, ps3_bd}, size};
		case 0x4a: // GET EVENT STATUS NOTIFICATION: polled media class
			if ((cdb[1] & 1) && (cdb[4] & 0x10))
			{
				// Closed tray with media present. See media_state for the event code.
				return {{0, 6, 4, 0x10, 0, 2, 0, 0}, size, true};
			}
			break;
		case 0x51: // READ DISC INFORMATION, standard data only
			if ((cdb[1] & 7) == 0)
			{
				// Finalized read-only disc with one session and one track.
				// The two-byte length excludes itself, even on a short read.
				return {{0, 32, 0x0e, 1, 1, 1, 1}, allocation < 34 ? allocation : 34, false, true};
			}
			break;
		}
		return {};
	}

	// One pending change per disc transition, shared by all handles to this drive.
	// VSH polls for media with GET EVENT STATUS NOTIFICATION. Do not also
	// inject unsolicited storage events into the media listener.
	struct media_state
	{
		bool pending = true;
		bool present = true;
		bool full_profile = false;

		constexpr void set_present(bool loaded)
		{
			if (present != loaded)
			{
				present = loaded;
				pending = true;
			}
		}

		constexpr reply prepare(u64 cmd, std::span<const u8> cdb, bool passive) const
		{
			auto result = identify(cmd, cdb);
			if (cmd == get_profile && present && full_profile && !passive)
			{
				// Test whether VSH expects the same 16-bit profile here as
				// in GET CONFIGURATION. Leave normal boots on the old reply.
				result.bytes[2] = ps3_bd_profile >> 8;
			}
			if (!present)
			{
				if (cmd == get_profile)
				{
					result.bytes[3] = 0;
				}
				else if (result.media_poll)
				{
					result.bytes[5] = 0; // Tray closed, no media
				}
				else if (result.size && cdb[0] == 0x46)
				{
					result.bytes[6] = 0;
					result.bytes[7] = 0;
				}
				else
				{
					return {};
				}
			}
			if (result.media_poll && result.size == 8 && pending && !passive)
			{
				result.bytes[4] = present ? 2 : 3; // MMC NewMedia / MediaRemoval
			}
			return result;
		}

		// Commit only after the guest copy and any async completion succeed.
		constexpr void complete(const reply& result)
		{
			if (result.media_poll && result.bytes[4] == (present ? 2 : 3))
			{
				pending = false;
			}
		}
	};
}
