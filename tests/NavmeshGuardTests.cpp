#include "NavmeshGuardLogic.h"

#include <array>
#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

#define REQUIRE(cond)                                                                                   \
	do {                                                                                                \
		if (!(cond)) {                                                                                  \
			std::cerr << "FAILED check: " #cond << " at line " << __LINE__ << std::endl;               \
			return false;                                                                               \
		}                                                                                               \
	} while (false)

namespace
{
	void WriteInt32LE(std::vector<std::byte>& a_buf, std::size_t a_offset, std::int32_t a_value)
	{
		std::memcpy(a_buf.data() + a_offset, &a_value, sizeof(a_value));
	}

	std::int32_t CalcRel32(std::uintptr_t a_insnAddr, std::uintptr_t a_targetAddr)
	{
		return static_cast<std::int32_t>(
			static_cast<std::int64_t>(a_targetAddr) - static_cast<std::int64_t>(a_insnAddr + 5));
	}

	bool TestResolveRel32()
	{
		REQUIRE(NavmeshGuard::ResolveRel32Target(0x1404DC4EE, 0x00D029AD) == 0x1411DEEA0);
		REQUIRE(NavmeshGuard::ResolveRel32Target(0x141000000, -0x100) == 0x140FFFF05);
		return true;
	}

	bool TestKnownSiteAndPaddingClamp()
	{
		constexpr std::uintptr_t kBase = 0x1404DBEF0 + 0x400;
		constexpr std::uintptr_t kTarget = 0x1411DEEA0;

		std::vector<std::byte> site(10, std::byte{ 0x90 });
		site[0] = std::byte{ 0xE8 };
		WriteInt32LE(site, 1, CalcRel32(kBase, kTarget));
		site[5] = std::byte{ 0x44 };
		site[6] = std::byte{ 0x0F };
		site[7] = std::byte{ 0xB7 };
		site[8] = std::byte{ 0x70 };
		site[9] = std::byte{ 0x22 };

		REQUIRE(NavmeshGuard::VerifyKnownBfsCallSite(site, kBase, kTarget));
		site[8] = std::byte{ 0x68 };
		REQUIRE(NavmeshGuard::VerifyKnownBfsCallSite(site, kBase, kTarget));
		site[8] = std::byte{ 0x78 };
		REQUIRE(!NavmeshGuard::VerifyKnownBfsCallSite(site, kBase, kTarget));
		site[8] = std::byte{ 0x70 };
		REQUIRE(!NavmeshGuard::VerifyKnownBfsCallSite(site, kBase, kTarget + 4));
		REQUIRE(!NavmeshGuard::VerifyKnownBfsCallSite(std::span<const std::byte>(site).subspan(0, 9), kBase, kTarget));

		// Single 0xCC inside code must NOT stop scanning; consecutive CC CC padding MUST clamp
		// so a match inside a neighboring function is ignored.
		std::vector<std::byte> buf(64, std::byte{ 0x90 });
		buf[6] = std::byte{ 0xCC };
		buf[10] = std::byte{ 0xE8 };
		WriteInt32LE(buf, 11, CalcRel32(kBase + 10, kTarget));
		buf[15] = std::byte{ 0x44 };
		buf[16] = std::byte{ 0x0F };
		buf[17] = std::byte{ 0xB7 };
		buf[18] = std::byte{ 0x70 };
		buf[19] = std::byte{ 0x22 };
		buf[24] = std::byte{ 0xCC };
		buf[25] = std::byte{ 0xCC };
		// Duplicate pattern placed AFTER CC CC belongs to next function and must NOT cause ambiguity.
		buf[30] = std::byte{ 0xE8 };
		WriteInt32LE(buf, 31, CalcRel32(kBase + 30, kTarget));
		buf[35] = std::byte{ 0x44 };
		buf[36] = std::byte{ 0x0F };
		buf[37] = std::byte{ 0xB7 };
		buf[38] = std::byte{ 0x70 };
		buf[39] = std::byte{ 0x22 };

		REQUIRE(NavmeshGuard::ClampWindowBeforeInt3Padding(buf) == 24);
		const auto found = NavmeshGuard::FindUniqueBfsGetNavmeshInfoCall(buf, kBase, kTarget);
		REQUIRE(found.has_value() && *found == 10);

		// Verify generic call-target verification & bounded unique call scanner used by obstacle guards.
		std::vector<std::byte> callBuf(64, std::byte{ 0x90 });
		callBuf[8] = std::byte{ 0xE8 };
		WriteInt32LE(callBuf, 9, CalcRel32(kBase + 8, kTarget));
		callBuf[18] = std::byte{ 0xCC };
		callBuf[19] = std::byte{ 0xCC };
		callBuf[24] = std::byte{ 0xE8 };
		WriteInt32LE(callBuf, 25, CalcRel32(kBase + 24, kTarget));
		REQUIRE(NavmeshGuard::VerifyCallTargetSite(std::span{ callBuf }.subspan(8, 5), kBase + 8, kTarget));
		REQUIRE(!NavmeshGuard::VerifyCallTargetSite(std::span{ callBuf }.subspan(8, 5), kBase + 8, kTarget + 1));
		const auto uniqCall = NavmeshGuard::FindUniqueCallTargetSite(callBuf, kBase, kTarget);
		REQUIRE(uniqCall.has_value() && *uniqCall == 8);
		// Second match BEFORE CC CC must cause nullopt (ambiguous).
		callBuf[13] = std::byte{ 0xE8 };
		WriteInt32LE(callBuf, 14, CalcRel32(kBase + 13, kTarget));
		REQUIRE(!NavmeshGuard::FindUniqueCallTargetSite(callBuf, kBase, kTarget).has_value());

		// Flush end-of-window call without CC CC padding must still match (boundary i == safeSize - 5).
		std::vector<std::byte> exactCallBuf(5, std::byte{ 0x90 });
		exactCallBuf[0] = std::byte{ 0xE8 };
		WriteInt32LE(exactCallBuf, 1, CalcRel32(kBase, kTarget));
		const auto exactCall = NavmeshGuard::FindUniqueCallTargetSite(exactCallBuf, kBase, kTarget);
		REQUIRE(exactCall.has_value() && *exactCall == 0);
		return true;
	}

	bool TestMatchBfsSite()
	{
		constexpr std::uintptr_t kBase = 0x1404DBEF0 + 0x400;
		constexpr std::uintptr_t kTarget = 0x1411DEEA0;
		constexpr std::uintptr_t kWrongTarget = 0x140123456;

		std::vector<std::byte> buf(64, std::byte{ 0x90 });
		buf[4] = std::byte{ 0xE8 };
		WriteInt32LE(buf, 5, CalcRel32(kBase + 4, kTarget));
		buf[9] = std::byte{ 0x48 };
		buf[10] = std::byte{ 0x85 };
		buf[11] = std::byte{ 0xC0 };

		buf[20] = std::byte{ 0xE8 };
		WriteInt32LE(buf, 21, CalcRel32(kBase + 20, kTarget));
		buf[25] = std::byte{ 0x44 };
		buf[26] = std::byte{ 0x0F };
		buf[27] = std::byte{ 0xB7 };
		buf[28] = std::byte{ 0x70 };
		buf[29] = std::byte{ 0x22 };

		buf[36] = std::byte{ 0xE8 };
		WriteInt32LE(buf, 37, CalcRel32(kBase + 36, kTarget));
		buf[41] = std::byte{ 0x48 };
		buf[42] = std::byte{ 0x8B };
		buf[43] = std::byte{ 0x48 };
		buf[44] = std::byte{ 0x18 };

		const auto foundAe = NavmeshGuard::FindUniqueBfsGetNavmeshInfoCall(buf, kBase, kTarget);
		REQUIRE(foundAe.has_value() && *foundAe == 20);

		buf[28] = std::byte{ 0x68 };
		const auto foundSe = NavmeshGuard::FindUniqueBfsGetNavmeshInfoCall(buf, kBase, kTarget);
		REQUIRE(foundSe.has_value() && *foundSe == 20);

		REQUIRE(!NavmeshGuard::FindUniqueBfsGetNavmeshInfoCall(buf, kBase, kWrongTarget).has_value());

		buf[46] = std::byte{ 0xE8 };
		WriteInt32LE(buf, 47, CalcRel32(kBase + 46, kTarget));
		buf[51] = std::byte{ 0x44 };
		buf[52] = std::byte{ 0x0F };
		buf[53] = std::byte{ 0xB7 };
		buf[54] = std::byte{ 0x68 };
		buf[55] = std::byte{ 0x22 };
		REQUIRE(!NavmeshGuard::FindUniqueBfsGetNavmeshInfoCall(buf, kBase, kTarget).has_value());

		// Unlisted build fallback chained-BFS scanner must match unique E8+movzx regardless of target address.
		std::vector<std::byte> chainedBfs(64, std::byte{ 0x90 });
		chainedBfs[16] = std::byte{ 0xE8 };
		WriteInt32LE(chainedBfs, 17, CalcRel32(kBase + 16, kWrongTarget));
		chainedBfs[21] = std::byte{ 0x44 };
		chainedBfs[22] = std::byte{ 0x0F };
		chainedBfs[23] = std::byte{ 0xB7 };
		chainedBfs[24] = std::byte{ 0x70 };
		chainedBfs[25] = std::byte{ 0x22 };
		const auto chainedFound = NavmeshGuard::FindUniqueBfsChainedCall(chainedBfs, kBase);
		REQUIRE(chainedFound.has_value() && chainedFound->offset == 16 && chainedFound->target == kWrongTarget);
		// Second E8+movzx match before CC CC must reject ambiguity.
		chainedBfs[30] = std::byte{ 0xE8 };
		WriteInt32LE(chainedBfs, 31, CalcRel32(kBase + 30, kTarget));
		chainedBfs[35] = std::byte{ 0x44 };
		chainedBfs[36] = std::byte{ 0x0F };
		chainedBfs[37] = std::byte{ 0xB7 };
		chainedBfs[38] = std::byte{ 0x68 };
		chainedBfs[39] = std::byte{ 0x22 };
		REQUIRE(!NavmeshGuard::FindUniqueBfsChainedCall(chainedBfs, kBase).has_value());
		return true;
	}

	bool TestWrapperVerification()
	{
		constexpr std::uintptr_t kThunk = 0x1404DA720;
		constexpr std::uintptr_t kCollect = 0x1404DBEF0;

		std::vector<std::byte> thunk{
			std::byte{ 0x4D }, std::byte{ 0x8B }, std::byte{ 0xC1 },
			std::byte{ 0x0F }, std::byte{ 0x28 }, std::byte{ 0xCA },
			std::byte{ 0x45 }, std::byte{ 0x33 }, std::byte{ 0xC9 },
			std::byte{ 0x48 }, std::byte{ 0x8B }, std::byte{ 0xCA },
			std::byte{ 0xE9 }, std::byte{ 0x00 }, std::byte{ 0x00 }, std::byte{ 0x00 }, std::byte{ 0x00 }
		};
		WriteInt32LE(thunk, 13, CalcRel32(kThunk + 12, kCollect));
		REQUIRE(NavmeshGuard::VerifyWrapperTailJumpSite(thunk, kThunk, kCollect));
		REQUIRE(!NavmeshGuard::VerifyWrapperTailJumpSite(thunk, kThunk, kCollect + 0x10));

		// Verify hook-chaining inspection across BFS, obstacle call, wrapper tail-jump, and stub checks.
		constexpr std::uintptr_t kOtherHook = 0x142000100;
		WriteInt32LE(thunk, 13, CalcRel32(kThunk + 12, kOtherHook));
		const auto wrapChained = NavmeshGuard::InspectWrapperTailJumpSite(thunk, kThunk, kCollect);
		REQUIRE(wrapChained.kind == NavmeshGuard::CallSiteMatchKind::kChainedTarget);
		REQUIRE(wrapChained.target == kOtherHook);

		thunk[0] = std::byte{ 0x90 };
		REQUIRE(!NavmeshGuard::VerifyWrapperTailJumpSite(thunk, kThunk, kCollect));
		REQUIRE(NavmeshGuard::InspectWrapperTailJumpSite(thunk, kThunk, kCollect).kind == NavmeshGuard::CallSiteMatchKind::kMismatch);

		std::vector<std::byte> bfsSite(10, std::byte{ 0x90 });
		bfsSite[0] = std::byte{ 0xE8 };
		WriteInt32LE(bfsSite, 1, CalcRel32(kThunk, kOtherHook));
		bfsSite[5] = std::byte{ 0x44 };
		bfsSite[6] = std::byte{ 0x0F };
		bfsSite[7] = std::byte{ 0xB7 };
		bfsSite[8] = std::byte{ 0x70 };
		bfsSite[9] = std::byte{ 0x22 };
		const auto bfsChained = NavmeshGuard::InspectKnownBfsCallSite(bfsSite, kThunk, kCollect);
		REQUIRE(bfsChained.kind == NavmeshGuard::CallSiteMatchKind::kChainedTarget);
		REQUIRE(bfsChained.target == kOtherHook);
		// Corrupted adjacent instruction (e.g. a 6-byte FF 15 overwrite) must still fail chaining cleanly.
		bfsSite[5] = std::byte{ 0x90 };
		REQUIRE(NavmeshGuard::InspectKnownBfsCallSite(bfsSite, kThunk, kCollect).kind == NavmeshGuard::CallSiteMatchKind::kMismatch);

		const std::array<std::byte, 2> validRelayStub{ std::byte{ 0xFF }, std::byte{ 0x25 } };
		const std::array<std::byte, 2> int3Stub{ std::byte{ 0xCC }, std::byte{ 0xCC } };
		const std::array<std::byte, 2> zeroStub{ std::byte{ 0x00 }, std::byte{ 0x00 } };
		REQUIRE(NavmeshGuard::IsPlausibleExecutableStub(validRelayStub));
		REQUIRE(!NavmeshGuard::IsPlausibleExecutableStub(int3Stub));
		REQUIRE(!NavmeshGuard::IsPlausibleExecutableStub(zeroStub));

		// Relay decoder unit tests: 14-byte FF 25 [rip+0] + abs64, 5-byte E9 rel32, 2-byte EB rel8, normal prologue.
		std::array<std::byte, 14> skseRelay{
			std::byte{ 0xFF }, std::byte{ 0x25 },
			std::byte{ 0x00 }, std::byte{ 0x00 }, std::byte{ 0x00 }, std::byte{ 0x00 }
		};
		const std::uintptr_t absDest = 0x7FF812345678ULL;
		std::memcpy(skseRelay.data() + 6, &absDest, sizeof(absDest));
		const auto decAbs = NavmeshGuard::TryResolveDirectRelayTarget(skseRelay, 0x140000100);
		REQUIRE(decAbs.has_value() && *decAbs == absDest);

		std::vector<std::byte> relJmp{ std::byte{ 0xE9 }, std::byte{ 0 }, std::byte{ 0 }, std::byte{ 0 }, std::byte{ 0 } };
		WriteInt32LE(relJmp, 1, CalcRel32(0x140000200, kOtherHook));
		const auto decRel = NavmeshGuard::TryResolveDirectRelayTarget(relJmp, 0x140000200);
		REQUIRE(decRel.has_value() && *decRel == kOtherHook);

		const std::array<std::byte, 2> shortJmp{ std::byte{ 0xEB }, std::byte{ 0xFE } };
		const auto                     decShort = NavmeshGuard::TryResolveDirectRelayTarget(shortJmp, 0x140000300);
		REQUIRE(decShort.has_value() && *decShort == 0x140000300);

		const std::array<std::byte, 4> normalPrologue{ std::byte{ 0x48 }, std::byte{ 0x89 }, std::byte{ 0x5C }, std::byte{ 0x24 } };
		REQUIRE(!NavmeshGuard::TryResolveDirectRelayTarget(normalPrologue, 0x140000400).has_value());

		// Out-of-line 6-byte RIP-relative indirect relay: FF 25 <disp32>
		const std::array<std::byte, 6> ripSlotPos{
			std::byte{ 0xFF }, std::byte{ 0x25 },
			std::byte{ 0x20 }, std::byte{ 0x10 }, std::byte{ 0x00 }, std::byte{ 0x00 }
		};
		const auto slotPos = NavmeshGuard::TryResolveRipIndirectSlot(ripSlotPos, 0x140000500);
		REQUIRE(slotPos.has_value() && *slotPos == 0x140001526);
		REQUIRE(!NavmeshGuard::TryResolveDirectRelayTarget(ripSlotPos, 0x140000500).has_value());

		const std::array<std::byte, 6> ripSlotNeg{
			std::byte{ 0xFF }, std::byte{ 0x25 },
			std::byte{ 0xFA }, std::byte{ 0xFF }, std::byte{ 0xFF }, std::byte{ 0xFF }
		};
		const auto slotNeg = NavmeshGuard::TryResolveRipIndirectSlot(ripSlotNeg, 0x140000500);
		REQUIRE(slotNeg.has_value() && *slotNeg == 0x140000500);

		const std::array<std::byte, 14> inlineRelayZeroDisp{
			std::byte{ 0xFF }, std::byte{ 0x25 },
			std::byte{ 0x00 }, std::byte{ 0x00 }, std::byte{ 0x00 }, std::byte{ 0x00 },
			std::byte{ 0x11 }, std::byte{ 0x22 }, std::byte{ 0x33 }, std::byte{ 0x44 },
			std::byte{ 0x01 }, std::byte{ 0x00 }, std::byte{ 0x00 }, std::byte{ 0x00 }
		};
		REQUIRE(!NavmeshGuard::TryResolveRipIndirectSlot(inlineRelayZeroDisp, 0x140000500).has_value());
		REQUIRE(!NavmeshGuard::TryResolveRipIndirectSlot(normalPrologue, 0x140000500).has_value());
		return true;
	}

	struct MockRefHandle
	{
		int* counter{ nullptr };
		bool valid{ false };

		MockRefHandle() = default;
		MockRefHandle(int* a_counter, bool a_valid) : counter(a_counter), valid(a_valid)
		{
			if (counter) {
				++(*counter);
			}
		}
		MockRefHandle(const MockRefHandle& a_rhs) : counter(a_rhs.counter), valid(a_rhs.valid)
		{
			if (counter) {
				++(*counter);
			}
		}
		MockRefHandle(MockRefHandle&& a_rhs) noexcept :
			counter(std::exchange(a_rhs.counter, nullptr)),
			valid(std::exchange(a_rhs.valid, false))
		{}
		MockRefHandle& operator=(MockRefHandle&& a_rhs) noexcept
		{
			if (this != &a_rhs) {
				if (counter) {
					--(*counter);
				}
				counter = std::exchange(a_rhs.counter, nullptr);
				valid = std::exchange(a_rhs.valid, false);
			}
			return *this;
		}
		~MockRefHandle()
		{
			if (counter) {
				--(*counter);
			}
		}
	};

	bool TestCompactValidEntries()
	{
		std::vector<int> empty;
		REQUIRE(NavmeshGuard::CompactValidEntries(empty, [](int v) { return v != 0; }) == 0);
		REQUIRE(empty.empty());

		int liveRefs = 0;
		{
			std::vector<MockRefHandle> handles;
			handles.emplace_back(&liveRefs, true);
			handles.emplace_back(&liveRefs, false);
			handles.emplace_back(&liveRefs, true);
			handles.emplace_back(&liveRefs, false);
			handles.emplace_back(&liveRefs, false);
			handles.emplace_back(&liveRefs, true);
			REQUIRE(liveRefs == 6);

			const auto removed = NavmeshGuard::CompactValidEntries(handles, [](const MockRefHandle& h) { return h.valid; });
			REQUIRE(removed == 3);
			REQUIRE(handles.size() == 3);
			REQUIRE(liveRefs == 3);
			for (const auto& h : handles) {
				REQUIRE(h.valid);
			}
		}
		REQUIRE(liveRefs == 0);

		std::vector<int> allBad{ 0, 0, 0 };
		REQUIRE(NavmeshGuard::CompactValidEntries(allBad, [](int v) { return v != 0; }) == 3);
		REQUIRE(allBad.empty());

		std::vector<int> allGood{ 5, 6 };
		REQUIRE(NavmeshGuard::CompactValidEntries(allGood, [](int v) { return v != 0; }) == 0);
		REQUIRE((allGood == std::vector<int>{ 5, 6 }));
		return true;
	}

	bool TestReportedNavmeshTracker()
	{
		NavmeshGuard::ReportedNavmeshTracker tracker;
		REQUIRE(tracker.LoggedCount() == 0);
		REQUIRE(tracker.HudCount() == 0);

		// First sighting of a broken FormID triggers both logging and HUD alert.
		const auto first = tracker.RecordDetection(0x0007FF1C);
		REQUIRE(first.shouldLog);
		REQUIRE(first.shouldNotifyHud);
		REQUIRE(!first.logLimitReachedNow);
		REQUIRE(tracker.LoggedCount() == 1);
		REQUIRE(tracker.HudCount() == 1);

		// Repeated hits on the same FormID are deduplicated completely.
		const auto repeat = tracker.RecordDetection(0x0007FF1C);
		REQUIRE(!repeat.shouldLog);
		REQUIRE(!repeat.shouldNotifyHud);
		REQUIRE(!repeat.logLimitReachedNow);
		REQUIRE(tracker.LoggedCount() == 1);
		REQUIRE(tracker.HudCount() == 1);

		// Zero/unresolved FormID gets its own one-time report without taking a named slot in loggedIds_.
		const auto zeroFirst = tracker.RecordDetection(0);
		REQUIRE(zeroFirst.shouldLog);
		REQUIRE(zeroFirst.shouldNotifyHud);
		REQUIRE(tracker.LoggedCount() == 1);
		REQUIRE(tracker.HudCount() == 2);

		const auto zeroRepeat = tracker.RecordDetection(0);
		REQUIRE(!zeroRepeat.shouldLog);
		REQUIRE(!zeroRepeat.shouldNotifyHud);

		// Remaining HUD slots fill up to kMaxHudNotifications (16 total including zeroFirst).
		std::uint32_t nextId = 0x10000100;
		for (std::size_t i = 2; i < NavmeshGuard::ReportedNavmeshTracker::kMaxHudNotifications; ++i) {
			const auto d = tracker.RecordDetection(nextId++);
			REQUIRE(d.shouldLog);
			REQUIRE(d.shouldNotifyHud);
			REQUIRE(!d.logLimitReachedNow);
		}
		REQUIRE(tracker.HudCount() == NavmeshGuard::ReportedNavmeshTracker::kMaxHudNotifications);

		// Once HUD cap is reached, unique broken FormIDs are still logged up to kMaxLoggedIds.
		while (tracker.LoggedCount() < NavmeshGuard::ReportedNavmeshTracker::kMaxLoggedIds) {
			const auto d = tracker.RecordDetection(nextId++);
			REQUIRE(d.shouldLog);
			REQUIRE(!d.shouldNotifyHud);
			REQUIRE(!d.logLimitReachedNow);
		}
		REQUIRE(tracker.LoggedCount() == NavmeshGuard::ReportedNavmeshTracker::kMaxLoggedIds);

		// First ID past log capacity emits the single overflow notice; further IDs don't log.
		const auto overflow = tracker.RecordDetection(0x20000001);
		REQUIRE(overflow.shouldLog);
		REQUIRE(!overflow.shouldNotifyHud);
		REQUIRE(overflow.logLimitReachedNow);
		REQUIRE(tracker.IsSaturated());

		const auto afterOverflow = tracker.RecordDetection(0x20000002);
		REQUIRE(!afterOverflow.shouldLog);
		REQUIRE(!afterOverflow.shouldNotifyHud);
		REQUIRE(!afterOverflow.logLimitReachedNow);

		// Save/load reset clears HUD tracking while preserving session log deduplication!
		tracker.ResetHudAlerts();
		REQUIRE(!tracker.IsSaturated());
		REQUIRE(tracker.HudCount() == 0);
		REQUIRE(tracker.LoggedCount() == NavmeshGuard::ReportedNavmeshTracker::kMaxLoggedIds);

		const auto afterLoadExisting = tracker.RecordDetection(0x0007FF1C);
		REQUIRE(!afterLoadExisting.shouldLog);
		REQUIRE(afterLoadExisting.shouldNotifyHud);
		REQUIRE(!afterLoadExisting.logLimitReachedNow);

		const auto afterLoadZero = tracker.RecordDetection(0);
		REQUIRE(!afterLoadZero.shouldLog);
		REQUIRE(afterLoadZero.shouldNotifyHud);

		// Previously unlogged ID after overflow STILL gets HUD alert in new load (even though log is saturated).
		const auto afterLoadOverflow = tracker.RecordDetection(0x20000003);
		REQUIRE(!afterLoadOverflow.shouldLog);
		REQUIRE(afterLoadOverflow.shouldNotifyHud);
		REQUIRE(!afterLoadOverflow.logLimitReachedNow);

		// Resolved log slots survive load-transition purge while unresolved slots roll back atomically.
		NavmeshGuard::ReportedNavmeshTracker raceTracker;
		const auto resolvedDet = raceTracker.RecordDetection(0x00010001);
		const auto pendingDet = raceTracker.RecordDetection(0x00010002);
		REQUIRE(resolvedDet.shouldLog && resolvedDet.shouldNotifyHud);
		REQUIRE(pendingDet.shouldLog && pendingDet.shouldNotifyHud);
		raceTracker.MarkLogResolved(0x00010001);
		raceTracker.PurgeUnresolvedLogs();
		raceTracker.ResetHudAlerts();
		REQUIRE(raceTracker.LoggedCount() == 1);

		const auto resolvedRetry = raceTracker.RecordDetection(0x00010001);
		REQUIRE(!resolvedRetry.shouldLog);
		REQUIRE(resolvedRetry.shouldNotifyHud);

		const auto pendingRetry = raceTracker.RecordDetection(0x00010002);
		REQUIRE(pendingRetry.shouldLog);
		REQUIRE(pendingRetry.shouldNotifyHud);

		// Purging unresolved slots when at capacity resets logOverflowed_ cleanly below kMaxLoggedIds.
		NavmeshGuard::ReportedNavmeshTracker capTracker;
		for (std::uint32_t i = 0; i < NavmeshGuard::ReportedNavmeshTracker::kMaxLoggedIds; ++i) {
			const auto d = capTracker.RecordDetection(0x30000001 + i);
			REQUIRE(d.shouldLog);
		}
		const auto capOverflow = capTracker.RecordDetection(0x30009999);
		REQUIRE(capOverflow.logLimitReachedNow);
		capTracker.MarkLogResolved(0x30000001);
		capTracker.PurgeUnresolvedLogs();
		REQUIRE(capTracker.LoggedCount() == 1);
		const auto afterPurge = capTracker.RecordDetection(0x30000002);
		REQUIRE(afterPurge.shouldLog);
		REQUIRE(!afterPurge.logLimitReachedNow);
		return true;
	}

	bool TestFormattingHelpers()
	{
		using namespace std::string_view_literals;

		REQUIRE(NavmeshGuard::FormatPluginForHud("Skyrim.esm") == "Skyrim.esm");
		REQUIRE(NavmeshGuard::FormatPluginForHud(" \r\n\tTest.esp\0\n"sv) == "Test.esp");
		REQUIRE(NavmeshGuard::FormatPluginForHud("Mod\nName\tTest.esp") == "Mod Name Test.esp");
		REQUIRE(NavmeshGuard::FormatPluginForHud("   \t\r\n ") == "");

		// UTF-8 multi-byte codepoint boundary check: 'ä'/'ü' (\xC3\xA4 / \xC3\xBC) must never be split mid-sequence.
		const std::string utf8Name = "AB\xC3\xBC\xC3\xA4" "CDE.esp";
		const std::string utf8Cut = NavmeshGuard::FormatPluginForHud(utf8Name, 6);
		REQUIRE(utf8Cut == "AB...");
		const std::string utf8Keep = NavmeshGuard::FormatPluginForHud(utf8Name, 7);
		REQUIRE(utf8Keep == "AB\xC3\xBC...");

		const std::string longPlugin = NavmeshGuard::FormatPluginForHud("JK's Sinderion's Field Laboratory.esp", 32);
		REQUIRE(longPlugin.size() == 32);
		REQUIRE(longPlugin == "JK's Sinderion's Field Labora...");

		// Trailing spaces immediately before cut index must be stripped rather than emitted as " ...".
		REQUIRE(NavmeshGuard::FormatPluginForHud("My Cool Plugin.esp", 11) == "My Cool...");

		const std::string withPlugin = NavmeshGuard::FormatHudNotification(0x0007FF1C, "JK's Sinderion's Field Laboratory.esp");
		REQUIRE(withPlugin == "NavmeshInfoCrashFix: Defektes NavMesh 0x0007FF1C (JK's Sinderion's Field Laboratory.esp) - siehe SKSE-Log");

		const std::string overlongPlugin = NavmeshGuard::FormatHudNotification(
			0x0007FF1C,
			"Extremely Long Skyrim Special Edition Modification Plugin Example.esp");
		REQUIRE(overlongPlugin == "NavmeshInfoCrashFix: Defektes NavMesh 0x0007FF1C (Extremely Long Skyrim Special Edition Modific...) - siehe SKSE-Log");

		const std::string withoutPlugin = NavmeshGuard::FormatHudNotification(0x0007FF1C, "");
		REQUIRE(withoutPlugin == "NavmeshInfoCrashFix: Defektes NavMesh 0x0007FF1C - siehe SKSE-Log");

		const std::string zeroId = NavmeshGuard::FormatHudNotification(0, "Skyrim.esm");
		REQUIRE(zeroId == "NavmeshInfoCrashFix: Defektes NavMesh abgefangen - siehe SKSE-Log");

		REQUIRE(NavmeshGuard::FormatExteriorLocation(false, false, 0, 0, "", 0) == ", interior");
		REQUIRE(NavmeshGuard::FormatExteriorLocation(false, true, 10, -20, "Tamriel", 0x3C) == ", interior");
		REQUIRE(
			NavmeshGuard::FormatExteriorLocation(true, true, 4, -12, "Tamriel", 0x3C) ==
			", worldspace=\"Tamriel\", coords=(4, -12)");
		REQUIRE(
			NavmeshGuard::FormatExteriorLocation(true, true, 0, 0, "", 0x0000003C) ==
			", worldspace=\"0x0000003C\", coords=(0, 0)");
		REQUIRE(
			NavmeshGuard::FormatExteriorLocation(true, false, 7, 8, "SolstheimWorld", 0x04000800) ==
			", worldspace=\"SolstheimWorld\"");
		REQUIRE(
			NavmeshGuard::FormatExteriorLocation(true, false, 0, 0, "", 0) ==
			", worldspace=\"<unknown>\"");
		REQUIRE(NavmeshGuard::SanitizeSingleLine(" \r\n\tCell\n\"Name\"\t \0junk"sv) == "Cell \"Name\"");
		REQUIRE(NavmeshGuard::SanitizeLogField(" \r\n\tCell\n\"Name\"\t \0junk"sv) == "Cell 'Name'");
		REQUIRE(
			NavmeshGuard::FormatExteriorLocation(true, true, -3, 19, "Bad\"World\nName", 0x3C) ==
			", worldspace=\"Bad'World Name\", coords=(-3, 19)");
		REQUIRE(
			NavmeshGuard::FormatExteriorLocation(true, false, 0, 0, " \t\n ", 0x04000800) ==
			", worldspace=\"0x04000800\"");
		return true;
	}

	bool TestThreadLocalReportCache()
	{
		static_assert(std::is_trivially_destructible_v<NavmeshGuard::ThreadLocalReportCache>);

		NavmeshGuard::ThreadLocalReportCache cache{};
		REQUIRE(!cache.Contains(1, 0x0007FF1C));
		REQUIRE(!cache.Contains(1, 0));

		cache.Record(1, 0);
		REQUIRE(cache.Contains(1, 0));
		REQUIRE(!cache.Contains(2, 0));

		// Fill full 64-entry capacity on generation 1 and confirm zero false positives or evictions.
		for (std::uint32_t i = 1; i <= NavmeshGuard::ThreadLocalReportCache::kCapacity; ++i) {
			cache.Record(1, 0x1000 + i);
		}
		for (std::uint32_t i = 1; i <= NavmeshGuard::ThreadLocalReportCache::kCapacity; ++i) {
			REQUIRE(cache.Contains(1, 0x1000 + i));
		}
		REQUIRE(cache.Contains(1, 0));

		// Ring replacement evicts oldest ID when > kCapacity distinct broken navmeshes occur.
		cache.Record(1, 0x2000);
		REQUIRE(cache.Contains(1, 0x2000));
		REQUIRE(!cache.Contains(1, 0x1001));
		REQUIRE(cache.Contains(1, 0x1002));

		// Recording for a newer generation invalidates old entries + seenZero atomically for that thread.
		cache.Record(2, 0x3000);
		REQUIRE(cache.Contains(2, 0x3000));
		REQUIRE(!cache.Contains(2, 0x2000));
		REQUIRE(!cache.Contains(2, 0));
		REQUIRE(!cache.Contains(1, 0x2000));

		// Verify concurrent thread_local isolation across real worker threads.
		std::atomic<bool> workersOk{ true };
		std::thread       t1([&]() {
			thread_local NavmeshGuard::ThreadLocalReportCache tl{};
			tl.Record(5, 0xAA01);
			if (!tl.Contains(5, 0xAA01) || tl.Contains(5, 0xAA02)) {
				workersOk.store(false);
			}
		});
		std::thread t2([&]() {
			thread_local NavmeshGuard::ThreadLocalReportCache tl{};
			tl.Record(5, 0xAA02);
			if (!tl.Contains(5, 0xAA02) || tl.Contains(5, 0xAA01)) {
				workersOk.store(false);
			}
		});
		t1.join();
		t2.join();
		REQUIRE(workersOk.load());
		return true;
	}
}

int main()
{
	if (!TestResolveRel32() ||
	    !TestKnownSiteAndPaddingClamp() ||
	    !TestMatchBfsSite() ||
	    !TestWrapperVerification() ||
	    !TestCompactValidEntries() ||
	    !TestReportedNavmeshTracker() ||
	    !TestFormattingHelpers() ||
	    !TestThreadLocalReportCache()) {
		return EXIT_FAILURE;
	}
	std::cout << "NavmeshGuardTests PASS (8/8 test groups passed)" << std::endl;
	return EXIT_SUCCESS;
}
