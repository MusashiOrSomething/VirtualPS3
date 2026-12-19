#include <gtest/gtest.h>
#include "Emu/Cell/lv2/xmb_bdvd.h"

TEST(XmbBdvd, ProfileAloneNeverAnnouncesDuringStartup)
{
	xmb_bdvd::boot_probe probe;
	EXPECT_FALSE(probe.reconfigured());
	probe.sent(xmb_bdvd::get_profile, false);
	EXPECT_FALSE(probe.reconfigured());
	EXPECT_FALSE(probe.reconfigured());
	probe.sent(xmb_bdvd::atapi, false);
	EXPECT_FALSE(probe.reconfigured());
	probe.sent(0x20, true);
	EXPECT_FALSE(probe.reconfigured());
}

TEST(XmbBdvd, MenuQueryNeedsCompletedProfileOnSameProbe)
{
	xmb_bdvd::boot_probe probe;
	probe.sent(xmb_bdvd::atapi, true);
	EXPECT_FALSE(probe.reconfigured());
	probe.sent(xmb_bdvd::get_profile, true);
	probe.sent(xmb_bdvd::atapi, true);
	EXPECT_FALSE(probe.reconfigured());

	xmb_bdvd::boot_probe other;
	other.sent(xmb_bdvd::atapi, true);
	EXPECT_FALSE(other.reconfigured());
	probe.sent(xmb_bdvd::atapi, true);
	EXPECT_TRUE(probe.reconfigured());
	EXPECT_FALSE(probe.reconfigured());
}

TEST(XmbBdvd, WaitsForMenuQueryThenAnnouncesExactlyOnce)
{
	xmb_bdvd::boot_probe probe;
	xmb_bdvd::insertion disc;
	u32 events = 0;
	const auto configure = [&]()
	{
		disc.ready = disc.ready || probe.reconfigured();
		disc.notify([&](u64, u64) { ++events; return true; });
	};
	configure();
	probe.sent(xmb_bdvd::get_profile, false);
	configure();
	configure();
	EXPECT_EQ(events, 0u);
	probe.sent(xmb_bdvd::atapi, true);
	EXPECT_EQ(events, 0u);
	configure();
	configure();
	EXPECT_EQ(events, 2u);
}

TEST(XmbBdvd, WaitsForDriveAndAnnouncesOnlyOnce)
{
	xmb_bdvd::insertion disc;
	u32 events = 0;
	const auto send = [&](u64 event, u64 data)
	{
		EXPECT_EQ(event, events == 0 ? 7u : 3u);
		EXPECT_EQ(data, events == 0 ? 0ull : 0x7100000000ull);
		++events;
		return true;
	};

	disc.notify(send);
	disc.notify(send);
	EXPECT_EQ(events, 0u);
	disc.ready = true;
	disc.notify(send);
	disc.notify(send);
	EXPECT_EQ(events, 2u);
	EXPECT_TRUE(disc.inserted);
}

TEST(XmbBdvd, RetriesOnlyUnsentMediaEvents)
{
	xmb_bdvd::insertion disc;
	disc.ready = true;
	disc.notify([](u64, u64) { return false; });
	EXPECT_FALSE(disc.mounting_sent);
	disc.notify([](u64 event, u64) { return event == 7; });
	EXPECT_TRUE(disc.mounting_sent);
	EXPECT_FALSE(disc.inserted);
	disc.notify([](u64 event, u64)
	{
		EXPECT_EQ(event, 3u);
		return true;
	});
	EXPECT_TRUE(disc.inserted);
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
