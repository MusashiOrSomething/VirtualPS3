#include <gtest/gtest.h>
#include "Emu/Cell/lv2/xmb_bdvd.h"

TEST(XmbBdvd, ProfileIsBigEndian)
{
	const auto profile = xmb_bdvd::identify(0x11, {});
	EXPECT_EQ(profile.size, 4u);
	EXPECT_EQ(profile.bytes, (std::array<u8, 8>{0, 0, 0, 0x71}));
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
	EXPECT_EQ(config.bytes, (std::array<u8, 8>{0, 0, 0, 4, 0, 0, 0xff, 0x71}));
	cdb[7] = 1;
	cdb[8] = 0;
	EXPECT_EQ(xmb_bdvd::identify(1, cdb).size, 8u);
}

TEST(XmbBdvd, PollReportsPresentWithoutNewInsertion)
{
	std::array<u8, 10> cdb{0x4a, 1, 0, 0, 0x10, 0, 0, 0, 8};
	const auto status = xmb_bdvd::identify(1, cdb);
	EXPECT_EQ(status.size, 8u);
	EXPECT_EQ(status.bytes, (std::array<u8, 8>{0, 6, 4, 0x10, 0, 2, 0, 0}));
	cdb[4] = 0;
	EXPECT_EQ(xmb_bdvd::identify(1, cdb).size, 0u);
	cdb[4] = 0x10;
	cdb[1] = 0;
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
