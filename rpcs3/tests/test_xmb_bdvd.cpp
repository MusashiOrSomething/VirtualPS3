#include <gtest/gtest.h>
#include "Emu/Cell/lv2/xmb_bdvd.h"
#include "Emu/Cell/lv2/xmb_core_probe.h"
#include "Emu/Cell/lv2/xmb_disc_trace.h"
#include <map>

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

TEST(XmbBdvd, EmptyBootHasNoDiscOrSpuriousRemoval)
{
	xmb_bdvd::media_state drive{.pending = false, .present = false};
	const auto empty = drive.prepare(1, media_poll, false);
	EXPECT_EQ(empty.bytes, (decltype(empty.bytes){0, 6, 4, 0x10, 0, 0, 0, 0}));
	const auto profile = drive.prepare(xmb_bdvd::get_profile, {}, false);
	EXPECT_EQ(profile.size, 4u);
	EXPECT_EQ(profile.bytes[3], 0);
	std::array<u8, 10> cdb{0x46, 0, 0, 0, 0, 0, 0, 0, 8};
	const auto config = drive.prepare(1, cdb, false);
	EXPECT_EQ(config.bytes[6], 0);
	EXPECT_EQ(config.bytes[7], 0);
	cdb[0] = 0x51;
	EXPECT_EQ(drive.prepare(1, cdb, false).size, 0u);
	EXPECT_EQ(drive.prepare(1, {}, false).size, 0u);
	drive.set_present(true);
	EXPECT_EQ(drive.prepare(1, media_poll, false).bytes[4], 2);
}

TEST(XmbBdvd, RepeatedSwapsReportEachTransitionOnce)
{
	xmb_bdvd::media_state drive;
	drive.complete(drive.prepare(1, media_poll, false));
	for (u32 cycle = 0; cycle < 3; ++cycle)
	{
		drive.set_present(false);
		const auto removed = drive.prepare(1, media_poll, false);
		EXPECT_EQ(removed.bytes, (decltype(removed.bytes){0, 6, 4, 0x10, 3, 0, 0, 0}));
		drive.complete(removed);
		drive.set_present(false);
		EXPECT_EQ(drive.prepare(1, media_poll, false).bytes[4], 0);

		drive.set_present(true);
		const auto inserted = drive.prepare(1, media_poll, false);
		EXPECT_EQ(inserted.bytes[4], 2);
		EXPECT_EQ(inserted.bytes[5], 2);
		EXPECT_EQ(drive.prepare(xmb_bdvd::get_profile, {}, false).bytes[3], xmb_bdvd::ps3_bd);
		drive.complete(inserted);
		drive.set_present(true);
		EXPECT_EQ(drive.prepare(1, media_poll, false).bytes[4], 0);
	}
}

TEST(XmbBdvd, RemovalSurvivesShortAndPassivePolls)
{
	xmb_bdvd::media_state drive;
	drive.set_present(false);
	auto short_poll = media_poll;
	short_poll[8] = 4;
	drive.complete(drive.prepare(1, short_poll, false));
	const auto passive = drive.prepare(1, media_poll, true);
	EXPECT_EQ(passive.bytes[4], 0);
	EXPECT_EQ(passive.bytes[5], 0);
	drive.complete(passive);
	EXPECT_EQ(drive.prepare(1, media_poll, false).bytes[4], 3);
}

TEST(XmbBdvd, SwapBetweenPollsReportsLatestDisc)
{
	xmb_bdvd::media_state drive;
	drive.complete(drive.prepare(1, media_poll, false));
	drive.set_present(false);
	const auto removal = drive.prepare(1, media_poll, false);
	drive.set_present(true);
	drive.complete(removal);
	EXPECT_EQ(drive.prepare(1, media_poll, false).bytes[4], 2);
}

namespace
{
	// Synthetic TOC-relative getter and storage call site. Use disjoint
	// addresses to catch any assumption about the firmware load address.
	struct core_fixture
	{
		std::map<u32, u32> words{
			{0x100, 0x400}, {0x104, 0x2000}, {0x108, 0x300}, {0x10c, 0x2000},
			{0x400, 0x8062fff0}, {0x404, 0x4e800020}, {0x1ff0, 0x3000},
			{0x344, 0x480000bd}, {0x348, 0x8123002c}, {0x35c, 0x80090068},
			{0x302c, 0x4000}, {0x4068, 1}
		};

		xmb_bdvd::core_snapshot snapshot() const
		{
			return xmb_bdvd::inspect_core(0x100, 0x108, [this](u32 address, u32& value)
			{
				const auto it = words.find(address);
				if (it == words.end())
				{
					return false;
				}
				value = it->second;
				return true;
			});
		}

		std::string_view status() const
		{
			return snapshot().status;
		}
	};
}

TEST(XmbBdvd, DistinguishesNullAndUnreadableCore)
{
	core_fixture fixture;
	fixture.words[0x1ff0] = 0;
	EXPECT_EQ(fixture.status(), "null core");
	fixture.words.erase(0x1ff0);
	EXPECT_EQ(fixture.status(), "getter load unreadable");
	fixture.words.erase(0x100);
	EXPECT_EQ(fixture.status(), "getter unavailable");
}

TEST(XmbBdvd, ObservesStorageChainWithoutWriting)
{
	core_fixture fixture;
	const auto before = fixture.words;
	EXPECT_EQ(fixture.status(), "chain readable, field nonzero");
	EXPECT_EQ(fixture.snapshot().loads, 1u);
	EXPECT_EQ(fixture.words, before);
	fixture.words[0x4068] = 0;
	EXPECT_EQ(fixture.status(), "chain readable, field zero");
	fixture.words.erase(0x4068);
	EXPECT_EQ(fixture.status(), "storage field unreadable");
	fixture.words[0x302c] = 0;
	EXPECT_EQ(fixture.status(), "null storage slot");
	fixture.words.erase(0x302c);
	EXPECT_EQ(fixture.status(), "core field unreadable");
}

TEST(XmbBdvd, RejectsDifferentStorageLayout)
{
	for (const u32 address : {0x10cu, 0x344u, 0x348u, 0x35cu})
	{
		core_fixture fixture;
		fixture.words[address] ^= 4;
		EXPECT_EQ(fixture.status(), "core nonzero, unrecognized storage layout");
	}
}

TEST(XmbBdvd, NeverFollowsCallsOrGuessesAnUnknownReturn)
{
	core_fixture fixture;
	fixture.words[0x400] = 0x48000005;
	EXPECT_EQ(fixture.status(), "unsupported getter");
	fixture.words[0x400] = 0x80640004;
	EXPECT_EQ(fixture.status(), "caller-dependent getter");
	fixture.words[0x400] = 0x4e800020;
	EXPECT_EQ(fixture.status(), "unknown return");
	for (u32 i = 0; i < 12; ++i)
	{
		fixture.words[0x400 + i * 4] = 0x60000000;
	}
	EXPECT_EQ(fixture.status(), "getter limit");
}

TEST(XmbBdvd, RejectsMisalignedAndWrappingReads)
{
	core_fixture fixture;
	fixture.words[0x1ff0] = 0xfffffffcu;
	fixture.words[0x28] = 0x4000;
	EXPECT_EQ(fixture.status(), "core field unreadable");
	fixture.words[0x100] = 0x401;
	EXPECT_EQ(fixture.status(), "getter unreadable");
}

TEST(XmbBdvd, ChecksLowWordOfBigEndianTocPointer)
{
	core_fixture fixture;
	fixture.words[0x400] = 0xe922fff0; // ld r9,-16(r2)
	fixture.words[0x404] = 0x79230020; // clrldi r3,r9,32
	fixture.words[0x408] = 0x4e800020;
	fixture.words[0x1ff0] = 0;
	fixture.words[0x1ff4] = 0x3000;
	EXPECT_EQ(fixture.status(), "chain readable, field nonzero");
	fixture.words[0x400] |= 1; // update form
	EXPECT_EQ(fixture.status(), "unsupported getter");
}

TEST(XmbBdvd, TraceRequiresOptInAndCompletedPoll)
{
	xmb_bdvd::trace_session session;
	EXPECT_FALSE(session.can_notify(false));
	session.polled = true;
	EXPECT_FALSE(session.can_notify(false));
	session = {.enabled = true};
	EXPECT_FALSE(session.can_notify(false));
	session.polled = true;
	EXPECT_FALSE(session.can_notify(true));
	EXPECT_TRUE(session.can_notify(false));
	session.sent = true;
	EXPECT_FALSE(session.can_notify(false));
}

TEST(XmbBdvd, TraceComputesActualLoadAddresses)
{
	using xmb_bdvd::trace_load_address;
	EXPECT_EQ(trace_load_address(0x8123002c, 0, 0).value(), 0x2cu);
	EXPECT_EQ(trace_load_address(0x80090068, 0, 0).value(), 0x68u);
	EXPECT_EQ(trace_load_address(0x80090068, 0x20000, 0).value(), 0x20068u);
	EXPECT_EQ(trace_load_address(0x8062fff0, 0x20000, 0).value(), 0x1fff0u);
	EXPECT_EQ(trace_load_address(0x80600000, 0x20000, 0).value(), 0u);
	EXPECT_EQ(trace_load_address(0xe862fffe, 8, 0).value(), 4u);
	EXPECT_EQ(trace_load_address(0xe8620000, 0x100000030ull, 0).value(), 0x30u);
}

TEST(XmbBdvd, TraceIgnoresStoresBranchesAndUpdatingLoads)
{
	for (const u32 op : {0x90030000u, 0x48000001u, 0x4e800020u, 0x84030000u, 0xe8620001u, 0xe8620003u})
	{
		EXPECT_FALSE(xmb_bdvd::trace_load_address(op, 0, 0).has_value());
	}
}

TEST(XmbBdvd, TraceProfilesAgreeAcrossDriveAndEvent)
{
	xmb_bdvd::media_state drive{.full_profile = true};
	const auto profile = drive.prepare(xmb_bdvd::get_profile, {}, false);
	EXPECT_EQ(profile.size, 4u);
	EXPECT_EQ(profile.bytes, (decltype(profile.bytes){0, 0, 0xff, 0x71}));
	const std::array<u8, 10> config{0x46, 0, 0, 0, 0, 0, 0, 0, 8};
	const auto response = drive.prepare(1, config, false);
	EXPECT_EQ(profile.bytes[2], response.bytes[6]);
	EXPECT_EQ(profile.bytes[3], response.bytes[7]);
	EXPECT_EQ(xmb_bdvd::insertion_data, 0x0000ff7100000000ull);
	EXPECT_TRUE(drive.pending);
}

TEST(XmbBdvd, FullProfileRequiresPresentActiveMedia)
{
	xmb_bdvd::media_state drive{.full_profile = true};
	const auto passive = drive.prepare(xmb_bdvd::get_profile, {}, true);
	EXPECT_EQ(passive.bytes, (decltype(passive.bytes){0, 0, 0, 0x71}));
	drive.set_present(false);
	const auto empty = drive.prepare(xmb_bdvd::get_profile, {}, false);
	EXPECT_EQ(empty.bytes, (decltype(empty.bytes){}));
	drive.set_present(true);
	EXPECT_EQ(drive.prepare(xmb_bdvd::get_profile, {}, false).bytes[2], 0xff);
	EXPECT_EQ(drive.prepare(1, media_poll, false).bytes[4], 2);
}

TEST(XmbBdvd, UnknownTraceModesFailClosed)
{
	using namespace xmb_bdvd;
	EXPECT_EQ(parse_trace_mode(""), trace_mode::off);
	EXPECT_EQ(parse_trace_mode("0"), trace_mode::off);
	EXPECT_EQ(parse_trace_mode("1 "), trace_mode::off);
	EXPECT_EQ(parse_trace_mode("event"), trace_mode::event_only);
	EXPECT_EQ(parse_trace_mode("1"), trace_mode::full);
}

TEST(XmbBdvd, CallerRecordsLoadAndMoveBeforeDriver)
{
	xmb_bdvd::caller_history history;
	std::array<u64, 32> regs{};
	regs[3] = 9;
	history.record(0x40, 0x60000000, {}, 9, regs); // nop
	history.record(0x44, 0x813e0004, 0x20004, 9, regs); // lwz r9,4(r30)
	regs[3] = 0;
	history.record(0x48, 0x7d234b78, {}, 9, regs); // mr r3,r9
	EXPECT_EQ(history.count, 2u);
	EXPECT_EQ(history.steps[0].source, 30u);
	EXPECT_EQ(history.steps[0].target, 9u);
	EXPECT_EQ(history.steps[0].address.value(), 0x20004u);
	EXPECT_TRUE(history.steps[0].zero);
	EXPECT_EQ(history.steps[1].source, 9u);
	EXPECT_EQ(history.steps[1].target, 3u);
	EXPECT_FALSE(history.steps[1].address.has_value());
	EXPECT_TRUE(history.steps[1].zero);
}

TEST(XmbBdvd, CallerKeepsOnlyRecentStepsInOrder)
{
	xmb_bdvd::caller_history history;
	std::array<u64, 32> regs{};
	for (u32 i = 0; i < 70; ++i)
	{
		regs[3] = i + 1;
		history.record(i * 4, 0x38630001, {}, i, regs); // addi r3,r3,1
	}
	u32 expected = 38 * 4;
	history.visit([&](const xmb_bdvd::caller_history::step& entry)
	{
		EXPECT_EQ(entry.pc, expected);
		EXPECT_EQ(entry.source, 32u);
		EXPECT_FALSE(entry.zero);
		expected += 4;
	});
	EXPECT_EQ(expected, 70u * 4);
}

TEST(XmbBdvd, DriveBindingRequiresAnExplicitMode)
{
	using namespace xmb_bdvd;
	EXPECT_EQ(parse_trace_mode("bind"), trace_mode::bind);
	EXPECT_EQ(parse_trace_mode("bind "), trace_mode::off);
	EXPECT_TRUE(full_profile(trace_mode::bind));
	EXPECT_TRUE(full_profile(trace_mode::full));
	EXPECT_FALSE(full_profile(trace_mode::event_only));
	EXPECT_FALSE(full_profile(trace_mode::off));
}

TEST(XmbBdvd, DriveProbeRequiresBothServicesAndAPolledDrive)
{
	using namespace xmb_bdvd;
	drive_probe probe{.service = 0x20000, .fd_slot = 0x30000, .fd = 42, .driver = 0x40000, .context = 0x30000};
	EXPECT_EQ(probe.slot(), 0x20040u);
	EXPECT_FALSE(probe.matches(0x40000, 0x20040));
	probe.armed = probe.polled = true;
	EXPECT_FALSE(probe.matches(0x40000, 0x20040));
	probe.bd_service = 0x21000;
	EXPECT_FALSE(probe.matches(0x40000, 0x20040));
	probe.bd_service = probe.service;
	EXPECT_TRUE(probe.matches(0x40000, 0x20040));
	EXPECT_FALSE(probe.matches(0x40004, 0x20040));
	EXPECT_FALSE(probe.matches(0x40000, 0x20044));
	probe.polled = false;
	EXPECT_FALSE(probe.matches(0x40000, 0x20040));
	probe.polled = true;
	probe.armed = false;
	EXPECT_FALSE(probe.matches(0x40000, 0x20040));
	for (const u32 invalid : {0u, 0x8000u, 0x10001u, 0xffffffc0u})
	{
		probe.service = probe.bd_service = invalid;
		EXPECT_EQ(probe.slot(), 0u);
	}
}

TEST(XmbBdvd, DriverObservationRequiresTheSameLoadAndDescriptor)
{
	using namespace xmb_bdvd;
	constexpr u32 entry = 0x40000, pc = entry - 0x284, slot = 0x31000;
	profile_sample sample{entry, 0, slot};
	sample.observe(pc + 4, 0x80030000, slot, slot);
	sample.observe(pc, 0x80030004, slot, slot);
	sample.observe(pc, 0x80040000, slot, slot);
	EXPECT_EQ(sample.context, 0u);
	EXPECT_FALSE(sample.saw_fd);
	sample.observe(pc, 0x81230000, slot, slot);
	EXPECT_TRUE(sample.saw_fd);
	EXPECT_EQ(sample.context, slot);
	sample.observe(pc, 0x81230000, slot + 4, slot + 4);
	EXPECT_FALSE(sample.saw_fd);
	sample.observe(pc + 4, 0x80a9fffc, slot + 4, slot + 4);
	EXPECT_TRUE(sample.saw_fd);
	EXPECT_EQ(sample.fd_load_pc, pc + 4);
	for (u32 i = 0; i < 4096; ++i)
	{
		sample.observe(pc + 8, 0x60000000, 0, 0);
	}
	EXPECT_EQ(sample.remaining, 0u);
}

TEST(XmbBdvd, DriveSampleEndsWithTheNativeJob)
{
	using namespace xmb_bdvd;
	profile_sample first, second;
	EXPECT_FALSE(active_sample);
	{
		const sample_scope outer(first);
		EXPECT_EQ(active_sample, &first);
		{
			const sample_scope inner(second);
			EXPECT_EQ(active_sample, &second);
		}
		EXPECT_EQ(active_sample, &first);
	}
	EXPECT_FALSE(active_sample);
}

TEST(XmbBdvd, DiscInfoRequiresTheObservedNullCaller)
{
	xmb_bdvd::caller_history history;
	std::array<u64, 32> regs{};
	constexpr u32 entry = 0x40000, link = entry + 0x3c30;
	history.record(link - 0x5c, 0x807b0000, 0x20040, 1, regs); // lwz r3,0(r27)
	history.record(link - 0x30, 0x7fa5eb78, {}, 0, regs); // mr r5,r29
	EXPECT_EQ(history.disc_info_source(entry, link), 0x20040u);
	EXPECT_EQ(history.disc_info_source(entry, link + 4), 0u);
	EXPECT_EQ(history.disc_info_source(entry + 4, link + 4), 0u);
	history.record(link - 4, 0x7d234b78, {}, 0, regs); // mr r3,r9
	EXPECT_EQ(history.disc_info_source(entry, link), 0u);
	regs[3] = 123;
	history.record(link - 0x5c, 0x807b0000, 0x20040, 0, regs);
	EXPECT_EQ(history.disc_info_source(entry, link), 0u);
}

TEST(XmbBdvd, ServiceModeIsIndependentOfOneCallBinding)
{
	using namespace xmb_bdvd;
	EXPECT_EQ(parse_trace_mode("service"), trace_mode::service);
	EXPECT_EQ(parse_trace_mode("service "), trace_mode::off);
	EXPECT_EQ(parse_trace_mode("bind"), trace_mode::bind);
	EXPECT_TRUE(full_profile(trace_mode::service));
	EXPECT_TRUE(binds_drive(trace_mode::service));
	EXPECT_TRUE(binds_drive(trace_mode::bind));
	EXPECT_FALSE(binds_drive(trace_mode::full));
	EXPECT_FALSE(binds_drive(trace_mode::event_only));
	EXPECT_FALSE(binds_drive(trace_mode::off));
}

TEST(XmbBdvd, ServiceReadsRequireTheOriginalWorkerAndFullReply)
{
	using namespace xmb_bdvd;
	const drive_probe probe{.service = 0x20000, .bd_service = 0x20000, .fd_slot = 0x30000, .fd = 42,
		.driver = 0x40000, .context = 0x30000, .polled = true};
	service_read session{.worker = 123};
	const std::array<u8, 10> cdb{0x51, 0, 0, 0, 0, 0, 0, 0, 35};
	const auto info = identify(atapi, cdb);
	EXPECT_TRUE(info.disc_info);
	EXPECT_FALSE(identify(atapi, media_poll).disc_info);
	EXPECT_FALSE(session.allows(123, probe, probe.driver, probe.slot()));
	EXPECT_FALSE(session.complete(124, info.disc_info, info.size));
	EXPECT_TRUE(session.complete(123, info.disc_info, info.size));
	EXPECT_FALSE(session.complete(123, info.disc_info, info.size));
	EXPECT_TRUE(session.allows(123, probe, probe.driver, probe.slot()));
	EXPECT_FALSE(session.allows(124, probe, probe.driver, probe.slot()));
	EXPECT_FALSE(session.allows(123, probe, probe.driver + 4, probe.slot()));
	EXPECT_FALSE(session.allows(123, probe, probe.driver, probe.slot() + 4));
	auto stale = probe;
	stale.fd_slot += 4;
	EXPECT_FALSE(session.allows(123, stale, probe.driver, probe.slot()));
	stale = probe;
	stale.bd_service = 0;
	EXPECT_FALSE(session.allows(123, stale, probe.driver, probe.slot()));
	session = {};
	EXPECT_FALSE(session.allows(123, probe, probe.driver, probe.slot()));
}

TEST(XmbBdvd, IncompleteOrUnrelatedDiscRepliesCannotAuthorizeReads)
{
	using namespace xmb_bdvd;
	service_read session{.worker = 123};
	EXPECT_FALSE(session.complete(123, true, 33));
	EXPECT_FALSE(session.complete(123, true, 34));
	session = {.worker = 123};
	EXPECT_FALSE(session.complete(123, false, 34));
	EXPECT_FALSE(session.complete(123, true, 34));
	session = {};
	EXPECT_FALSE(session.complete(0, true, 34));
}

TEST(XmbBdvd, ServiceUsesOnlyExactEmptyWordLoads)
{
	using namespace xmb_bdvd;
	constexpr u32 slot = 0x20040;
	for (const u32 op : {0x807b0000u, 0xe87b0002u, 0x7c7b502eu, 0x7c7b52aau}) // lwz, lwa, lwzx, lwax
	{
		const auto load = trace_load_address(op, slot - (indexed_word(op) ? 64 : 0), 64);
		EXPECT_TRUE(service_load(op, slot, load, 0));
		EXPECT_FALSE(service_load(op, slot + 4, load, 0));
		EXPECT_FALSE(service_load(op, slot, load, 1));
		EXPECT_FALSE(service_load(op, slot, load, 0x100000000ull));
		EXPECT_FALSE(service_load(op, 0, load, 0));
		EXPECT_FALSE(service_load(op, slot, {}, 0));
	}
	for (const u32 op : {0x887b0000u, 0xa07b0000u, 0xe87b0000u, 0x847b0000u, 0x907b0000u, 0x7c7b506eu})
	{
		EXPECT_FALSE(service_load(op, slot, slot, 0)); // partial, wide, updating or store
	}
	EXPECT_EQ(trace_load_address(0x7c60502e, 0x1234, slot).value(), slot);
	EXPECT_EQ(trace_load_address(0x7c7b502e, 0xfffffffcu, 4).value(), 0u);
}

TEST(XmbBdvd, SpeedHintRequiresCompletePacketAndHasNoDataReply)
{
	using namespace xmb_bdvd;
	std::array<u8, 12> packet{0xbb, 0, 0x12, 0x34, 0xff, 0xff};
	EXPECT_EQ(speed_hint(atapi, packet).value(), 0x1234u);
	EXPECT_EQ(identify(atapi, packet).size, 0u);
	for (usz size = 0; size < packet.size(); ++size)
	{
		EXPECT_FALSE(speed_hint(atapi, std::span<const u8>(packet).first(size)));
	}
	EXPECT_FALSE(speed_hint(get_profile, packet));
	packet[2] = packet[3] = 0;
	EXPECT_EQ(speed_hint(atapi, packet).value(), 0u);
	packet[2] = packet[3] = 0xff;
	EXPECT_EQ(speed_hint(atapi, packet).value(), 0xffffu);
	packet[0] = 0x51;
	EXPECT_FALSE(speed_hint(atapi, packet));
}

TEST(XmbBdvd, GuestDiscLabelsExcludeHostAndDigitalPaths)
{
	using namespace xmb_bdvd;
	EXPECT_EQ(disc_label("/dev_bdvd/"), "disc root");
	EXPECT_EQ(disc_label("/dev_bdvd/PS3_GAME"), "PS3_GAME");
	EXPECT_EQ(disc_label("/dev_bdvd/PS3_DISC.SFB"), "PS3_DISC.SFB");
	EXPECT_EQ(disc_label("//dev_bdvd//PS3_GAME/PARAM.SFO"), "PARAM.SFO");
	EXPECT_EQ(disc_label("/dev_bdvd/PS3_GAME/ICON0.PNG"), "ICON0.PNG");
	EXPECT_EQ(disc_label("/dev_bdvd/PS3_GAME/USRDIR/EBOOT.BIN"), "EBOOT.BIN");
	EXPECT_EQ(disc_label("/dev_bdvd/PS3_GAME/USRDIR/PARAM.SFO"), "other");
	EXPECT_EQ(disc_label("/dev_bdvd/PS3_GAME/ICON0.PNG.old"), "other");
	EXPECT_TRUE(disc_label("/dev_bdvd2/PS3_GAME/PARAM.SFO").empty());
	EXPECT_TRUE(disc_label("/dev_hdd0/game/TEST12345/ICON0.PNG").empty());
	EXPECT_TRUE(disc_label("C:/dev_bdvd/PS3_GAME/PARAM.SFO").empty());
}

TEST(XmbBdvd, RepeatedLookupsCannotHideFirstMetadataReads)
{
	xmb_bdvd::disc_watch watch;
	for (u32 i = 0; i < 64; ++i)
	{
		EXPECT_EQ(watch.file("other", true), i < 32);
		EXPECT_EQ(watch.file("PARAM.SFO", false), i < 32);
		EXPECT_EQ(watch.file("ICON0.PNG", false), i < 32);
	}
	EXPECT_FALSE(watch.title_read.load());
	EXPECT_FALSE(watch.icon_read.load());
	EXPECT_TRUE(watch.file("PARAM.SFO", true));
	EXPECT_TRUE(watch.title_read.load());
	EXPECT_FALSE(watch.icon_read.load());
	EXPECT_FALSE(watch.file("PARAM.SFO", true));
	EXPECT_TRUE(watch.file("ICON0.PNG", true));
	EXPECT_TRUE(watch.icon_read.load());
	watch.active = true;
	watch.reset();
	EXPECT_FALSE(watch.active.load());
	EXPECT_FALSE(watch.title_read.load());
	EXPECT_FALSE(watch.icon_read.load());
	EXPECT_TRUE(watch.file("ICON0.PNG", false));
}

TEST(XmbBdvd, DriveEventTraceIsScopedAndBounded)
{
	using namespace xmb_bdvd;
	EXPECT_TRUE(disc_worker("x3::_MediaDetect"));
	EXPECT_TRUE(disc_worker("x3::_EventHandlerService"));
	EXPECT_TRUE(disc_worker("x3::_EventHandler"));
	EXPECT_TRUE(disc_worker("x3::_xEventHandlerCallBack"));
	EXPECT_TRUE(disc_worker("x3::_PollingServcieBDVD"));
	EXPECT_FALSE(disc_worker("x3::_EventHandlerOther"));
	EXPECT_FALSE(disc_worker("ScePafJob"));
	disc_watch watch;
	for (u32 i = 0; i < 64; ++i)
	{
		EXPECT_EQ(watch.take(watch.polls), i < 32);
	}
	EXPECT_TRUE(watch.take(watch.events));
	EXPECT_TRUE(watch.take(watch.callbacks));
	watch.reset();
	EXPECT_EQ(watch.callbacks.load(), 0u);
	EXPECT_EQ(watch.events.load(), 0u);
	EXPECT_EQ(watch.polls.load(), 0u);
}
