#include <gtest/gtest.h>
#include "Emu/Cell/lv2/xmb_bdvd.h"

namespace
{
	constexpr std::array<u8, 10> media_poll{0x4a, 1, 0, 0, 0x10, 0, 0, 0, 8};
}

TEST(XmbBdvd, FirstFullPollReportsNewMediaExactlyOnce)
{
	xmb_bdvd::media_state drive;
	const auto first = drive.prepare(1, media_poll, false);
	EXPECT_EQ(first.size, 8u);
	EXPECT_EQ(first.bytes, (decltype(first.bytes){0, 6, 4, 0x10, 2, 2, 0, 0}));
	drive.complete(first);

	for (u32 i = 0; i < 3; ++i)
	{
		const auto next = drive.prepare(1, media_poll, false);
		EXPECT_EQ(next.bytes, (decltype(next.bytes){0, 6, 4, 0x10, 0, 2, 0, 0}));
		drive.complete(next);
	}
}

TEST(XmbBdvd, ShortPollDoesNotConsumeNewMedia)
{
	xmb_bdvd::media_state drive;
	auto cdb = media_poll;
	for (u8 size = 0; size < 8; ++size)
	{
		cdb[8] = size;
		const auto result = drive.prepare(1, cdb, false);
		EXPECT_EQ(result.size, size);
		EXPECT_EQ(result.bytes[4], 0);
		drive.complete(result);
	}

	cdb[7] = 1;
	const auto full = drive.prepare(1, cdb, false);
	EXPECT_EQ(full.size, 8u);
	EXPECT_EQ(full.bytes[4], 2);
}

TEST(XmbBdvd, UnrelatedDriveQueriesDoNotConsumeNewMedia)
{
	xmb_bdvd::media_state drive;
	drive.complete(drive.prepare(xmb_bdvd::get_profile, {}, false));
	auto cdb = media_poll;
	cdb[4] = 0;
	drive.complete(drive.prepare(1, cdb, false));
	cdb[0] = 0x46;
	drive.complete(drive.prepare(1, cdb, false));
	cdb[0] = 0x51;
	cdb[1] = 0;
	drive.complete(drive.prepare(1, cdb, false));
	EXPECT_EQ(drive.prepare(1, media_poll, false).bytes[4], 2);
}

TEST(XmbBdvd, RetryUntilDeliveredAndResetOnColdBoot)
{
	xmb_bdvd::media_state drive;
	const auto failed = drive.prepare(1, media_poll, false);
	EXPECT_EQ(failed.bytes[4], 2);
	// A failed guest write or full completion queue skips complete().
	const auto retry = drive.prepare(1, media_poll, false);
	EXPECT_EQ(retry.bytes, failed.bytes);
	drive.complete(retry);
	EXPECT_EQ(drive.prepare(1, media_poll, false).bytes[4], 0);
	xmb_bdvd::media_state next_boot;
	EXPECT_EQ(next_boot.prepare(1, media_poll, false).bytes[4], 2);
}

TEST(XmbBdvd, PassiveModeKeepsDiscPresentWithoutMediaChange)
{
	xmb_bdvd::media_state drive;
	for (u32 i = 0; i < 2; ++i)
	{
		const auto result = drive.prepare(1, media_poll, true);
		EXPECT_EQ(result.bytes, (decltype(result.bytes){0, 6, 4, 0x10, 0, 2, 0, 0}));
		drive.complete(result);
	}
	EXPECT_TRUE(drive.pending);
}

TEST(XmbBdvd, ProfileIsBigEndian)
{
	const auto profile = xmb_bdvd::identify(0x11, {});
	EXPECT_EQ(profile.size, 4u);
	EXPECT_EQ(profile.bytes, (decltype(profile.bytes){0, 0, 0, 0x71}));
}

TEST(XmbBdvd, ConfigurationHonorsAllocationLength)
{
	std::array<u8, 10> cdb{0x46};
	EXPECT_EQ(xmb_bdvd::identify(1, cdb).size, 0u);
	cdb[8] = 4;
	EXPECT_EQ(xmb_bdvd::identify(1, cdb).size, 4u);
	cdb[8] = 8;
	const auto config = xmb_bdvd::identify(1, cdb);
	EXPECT_EQ(config.size, 8u);
	EXPECT_EQ(config.bytes, (decltype(config.bytes){0, 0, 0, 4, 0, 0, 0xff, 0x71}));
	cdb[7] = 1;
	cdb[8] = 0;
	EXPECT_EQ(xmb_bdvd::identify(1, cdb).size, 8u);
}

TEST(XmbBdvd, PollReportsPresentWithoutNewInsertion)
{
	std::array<u8, 10> cdb{0x4a, 1, 0, 0, 0x10, 0, 0, 0, 8};
	const auto status = xmb_bdvd::identify(1, cdb);
	EXPECT_EQ(status.size, 8u);
	EXPECT_EQ(status.bytes, (decltype(status.bytes){0, 6, 4, 0x10, 0, 2, 0, 0}));
	cdb[4] = 0;
	EXPECT_EQ(xmb_bdvd::identify(1, cdb).size, 0u);
	cdb[4] = 0x10;
	cdb[1] = 0;
	EXPECT_EQ(xmb_bdvd::identify(1, cdb).size, 0u);
}

TEST(XmbBdvd, ReportsFinalizedDiscWithinAllocation)
{
	std::array<u8, 10> cdb{0x51};
	EXPECT_EQ(xmb_bdvd::identify(1, cdb).size, 0u);
	cdb[8] = 2;
	const auto header = xmb_bdvd::identify(1, cdb);
	EXPECT_EQ(header.size, 2u);
	EXPECT_EQ(header.bytes[1], 32u);
	cdb[8] = 35;
	const auto info = xmb_bdvd::identify(1, cdb);
	EXPECT_EQ(info.size, 34u);
	EXPECT_EQ(info.bytes, (decltype(info.bytes){0, 32, 0x0e, 1, 1, 1, 1}));
	cdb[1] = 1;
	EXPECT_EQ(xmb_bdvd::identify(1, cdb).size, 0u);
}

TEST(XmbBdvd, IgnoresTruncatedAndUnsupportedCommands)
{
	std::array<u8, 10> cdb{0x46, 0, 0, 0, 0, 0, 0, 0, 8};
	for (usz i = 0; i < cdb.size(); ++i)
	{
		EXPECT_EQ(xmb_bdvd::identify(1, std::span<const u8>(cdb).first(i)).size, 0u);
	}
	EXPECT_EQ(xmb_bdvd::identify(0x100000011ull, cdb).size, 0u);
	cdb[0] = 0x28; // READ(10)
	EXPECT_EQ(xmb_bdvd::identify(1, cdb).size, 0u);
}
