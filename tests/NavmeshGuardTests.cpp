#include "NavmeshGuardLogic.h"
#include "Localization.h"
#include "VisualDebuggerLogic.h"

#include <array>
#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <thread>
#include <type_traits>
#include <unordered_set>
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

	bool TestAtomicQuarantineBloomFilter()
	{
		NavmeshGuard::AtomicQuarantineBloomFilter bloom{};
		REQUIRE(!bloom.MayContain(0));
		REQUIRE(!bloom.MayContain(0x0007FF1C));

		bloom.Insert(0);
		REQUIRE(!bloom.MayContain(0));

		const std::array<std::uint32_t, 5> quarantined{
			0x0007FF1Cu, 0x05001234u, 0xFE00A801u, 0x02045678u, 0x1A000999u
		};
		for (const auto id : quarantined) {
			bloom.Insert(id);
		}
		// Zero false negatives guaranteed for all inserted IDs.
		for (const auto id : quarantined) {
			REQUIRE(bloom.MayContain(id));
		}

		// Vast majority of unrelated IDs must fast-reject without locking.
		std::size_t falsePositives = 0;
		constexpr std::size_t kSampleSize = 2000;
		for (std::uint32_t i = 1; i <= kSampleSize; ++i) {
			const std::uint32_t probe = 0x30000000u + i;
			if (bloom.MayContain(probe)) {
				++falsePositives;
			}
		}
		REQUIRE(falsePositives < kSampleSize / 20);  // < 5% false positive ceiling for 5 entries

		// Rebuilding after removing an ID keeps remaining IDs intact and clears removed ones.
		std::unordered_set<std::uint32_t> remaining{ 0x05001234u, 0xFE00A801u };
		bloom.RebuildFrom(remaining);
		REQUIRE(bloom.MayContain(0x05001234u));
		REQUIRE(bloom.MayContain(0xFE00A801u));

		bloom.Clear();
		REQUIRE(!bloom.MayContain(0x05001234u));
		REQUIRE(!bloom.MayContain(0xFE00A801u));

		// Concurrent insert + lookup stress check.
		std::atomic<bool> ok{ true };
		bloom.Insert(0x00ABCDEFu);
		std::thread writer([&]() {
			for (std::uint32_t i = 1; i <= 32; ++i) {
				bloom.Insert(0x40000000u + i);
			}
		});
		std::thread reader([&]() {
			for (int iter = 0; iter < 5000; ++iter) {
				if (!bloom.MayContain(0x00ABCDEFu)) {
					ok.store(false, std::memory_order_relaxed);
					break;
				}
			}
		});
		writer.join();
		reader.join();
		REQUIRE(ok.load());
		for (std::uint32_t i = 1; i <= 32; ++i) {
			REQUIRE(bloom.MayContain(0x40000000u + i));
		}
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

		// Regression test: RecordDetection(0) right after ResetHudAlerts() must NOT resurrect
		// a stale FormID sitting in hudIds_[0] from the previous save/load session.
		NavmeshGuard::ReportedNavmeshTracker staleHudTracker;
		const auto prevSession = staleHudTracker.RecordDetection(0x0007FF1Cu);
		REQUIRE(prevSession.shouldNotifyHud);
		staleHudTracker.ResetHudAlerts();
		const auto zeroAfterReset = staleHudTracker.RecordDetection(0);
		REQUIRE(zeroAfterReset.shouldNotifyHud);
		const auto sameFormAfterZero = staleHudTracker.RecordDetection(0x0007FF1Cu);
		REQUIRE(sameFormAfterZero.shouldNotifyHud);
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
		REQUIRE(withPlugin == "NavmeshInfoCrashFix: Broken NavMesh 0x0007FF1C (JK's Sinderion's Field Laboratory.esp) - see SKSE log");

		const std::string overlongPlugin = NavmeshGuard::FormatHudNotification(
			0x0007FF1C,
			"Extremely Long Skyrim Special Edition Modification Plugin Example.esp");
		REQUIRE(overlongPlugin == "NavmeshInfoCrashFix: Broken NavMesh 0x0007FF1C (Extremely Long Skyrim Special Edition Modific...) - see SKSE log");

		const std::string withoutPlugin = NavmeshGuard::FormatHudNotification(0x0007FF1C, "");
		REQUIRE(withoutPlugin == "NavmeshInfoCrashFix: Broken NavMesh 0x0007FF1C - see SKSE log");

		const std::string zeroId = NavmeshGuard::FormatHudNotification(0, "Skyrim.esm");
		REQUIRE(zeroId == "NavmeshInfoCrashFix: Intercepted broken NavMesh - see SKSE log");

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
		REQUIRE(NavmeshGuard::SanitizeSingleLine("\x01\x02Lead\x03\x04Mid\x7F") == "Lead Mid");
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

	bool TestStartupScanIniParser()
	{
		const auto defaults = NavmeshGuard::ParseStartupScanIni("");
		REQUIRE(defaults.enabled);
		REQUIRE(defaults.notifyHud);

		const auto disabledBoth = NavmeshGuard::ParseStartupScanIni(
			"; header comment\r\n"
			"[OtherSection]\r\n"
			"bEnabled = true\r\n"
			"[startupscan]\r\n"
			"benabled = FALSE # disable scan\r\n"
			"BNOTIFYHUD = off ; disable hud\r\n");
		REQUIRE(!disabledBoth.enabled);
		REQUIRE(!disabledBoth.notifyHud);

		const auto mixedValidInvalid = NavmeshGuard::ParseStartupScanIni(
			"[StartupScan]\n"
			"bEnabled = 0\n"
			"bNotifyHud = not_a_bool\n");
		REQUIRE(!mixedValidInvalid.enabled);
		REQUIRE(mixedValidInvalid.notifyHud);

		const auto reenabled = NavmeshGuard::ParseStartupScanIni(
			"[StartupScan]\n"
			"bEnabled = yes\n"
			"bNotifyHud = 1\n");
		REQUIRE(reenabled.enabled);
		REQUIRE(reenabled.notifyHud);

		REQUIRE(defaults.repairBrokenPortals);

		// UTF-8 BOM emitted by Windows Notepad must not break [StartupScan] section matching.
		const auto bomIni = NavmeshGuard::ParseStartupScanIni(
			"\xEF\xBB\xBF[StartupScan]\r\n"
			"bEnabled = false\r\n"
			"bRepairBrokenPortals = 0\r\n"
			"bNotifyHud = false\r\n");
		REQUIRE(!bomIni.enabled);
		REQUIRE(!bomIni.repairBrokenPortals);
		REQUIRE(!bomIni.notifyHud);
		return true;
	}

	bool TestValidateNavmeshStructure()
	{
		using NavmeshGuard::NavmeshDefectKind;
		using NavmeshGuard::NavmeshGridHeader;
		using NavmeshGuard::NavmeshPoint3;
		using NavmeshGuard::NavmeshTriangleData;
		using NavmeshGuard::ValidateNavmeshSnapshot;

		const std::array<NavmeshPoint3, 4> validVerts{
			NavmeshPoint3{ 0.0f, 0.0f, 0.0f },
			NavmeshPoint3{ 100.0f, 0.0f, 0.0f },
			NavmeshPoint3{ 0.0f, 100.0f, 0.0f },
			NavmeshPoint3{ 100.0f, 100.0f, 0.0f },
		};
		const std::array<NavmeshTriangleData, 2> validTris{
			NavmeshTriangleData{ { 0, 1, 2 }, { 0xFFFF, 1, 0 }, 0b100u },  // edge 2 links to extraEdgeInfo[0]
			NavmeshTriangleData{ { 1, 3, 2 }, { 0xFFFF, 0xFFFF, 0 }, 0u },
		};
		const std::array<std::uint16_t, 1> doorTris{ 1 };
		const std::array<std::uint16_t, 2> cell0{ 0, 1 };
		const std::array<std::span<const std::uint16_t>, 1> gridCells{ cell0 };
		const NavmeshGridHeader validGrid{
			1,
			NavmeshPoint3{ 0.0f, 0.0f, 0.0f },
			NavmeshPoint3{ 100.0f, 100.0f, 0.0f },
			1
		};

		const auto ok = ValidateNavmeshSnapshot(validVerts, validTris, 1, doorTris, validGrid, gridCells);
		REQUIRE(ok.IsValid());
		REQUIRE(ok.defect == NavmeshDefectKind::kNone);

		const std::array<NavmeshPoint3, 2> twoVerts{ validVerts[0], validVerts[1] };
		REQUIRE(ValidateNavmeshSnapshot(twoVerts, validTris, 1, doorTris, validGrid, gridCells).defect ==
		        NavmeshDefectKind::kTooFewVertices);

		REQUIRE(ValidateNavmeshSnapshot(validVerts, {}, 1, {}, validGrid, {}).defect ==
		        NavmeshDefectKind::kEmptyTriangles);

		auto nanVerts = validVerts;
		nanVerts[2].z = std::numeric_limits<float>::quiet_NaN();
		REQUIRE(ValidateNavmeshSnapshot(nanVerts, validTris, 1, doorTris, validGrid, gridCells).defect ==
		        NavmeshDefectKind::kInvalidVertexCoordinate);

		auto extremeVerts = validVerts;
		extremeVerts[1].y = 2.0e14f;
		REQUIRE(ValidateNavmeshSnapshot(extremeVerts, validTris, 1, doorTris, validGrid, gridCells).defect ==
		        NavmeshDefectKind::kInvalidVertexCoordinate);

		auto badVtxTris = validTris;
		badVtxTris[0].vertices[2] = 9;
		const auto badVtxRes = ValidateNavmeshSnapshot(validVerts, badVtxTris, 1, doorTris, validGrid, gridCells);
		REQUIRE(badVtxRes.defect == NavmeshDefectKind::kOutOfBoundsVertexIndex);
		REQUIRE(badVtxRes.FormatReason().find("index=9") != std::string::npos);

		auto badLinkTris = validTris;
		badLinkTris[0].triangles[2] = 1;  // extraEdgeInfo count is 1
		REQUIRE(ValidateNavmeshSnapshot(validVerts, badLinkTris, 1, doorTris, validGrid, gridCells).defect ==
		        NavmeshDefectKind::kOutOfBoundsEdgeLink);

		auto badNeighborTris = validTris;
		badNeighborTris[1].triangles[0] = 2;  // triangles count is 2
		REQUIRE(ValidateNavmeshSnapshot(validVerts, badNeighborTris, 1, doorTris, validGrid, gridCells).defect ==
		        NavmeshDefectKind::kOutOfBoundsNeighborTriangle);

		const std::array<std::uint16_t, 1> badDoorTris{ 2 };
		REQUIRE(ValidateNavmeshSnapshot(validVerts, validTris, 1, badDoorTris, validGrid, gridCells).defect ==
		        NavmeshDefectKind::kOutOfBoundsDoorTriangle);

		const NavmeshGridHeader zeroGrid{ 0, {}, {}, 0 };
		REQUIRE(ValidateNavmeshSnapshot(validVerts, validTris, 1, doorTris, zeroGrid, {}).defect ==
		        NavmeshDefectKind::kMissingMeshGrid);

		const NavmeshGridHeader invertedBounds{
			1,
			NavmeshPoint3{ 200.0f, 0.0f, 0.0f },
			NavmeshPoint3{ 100.0f, 100.0f, 0.0f },
			1
		};
		REQUIRE(ValidateNavmeshSnapshot(validVerts, validTris, 1, doorTris, invertedBounds, gridCells).defect ==
		        NavmeshDefectKind::kInvalidGridBounds);

		const NavmeshGridHeader excessiveGrid{ 8192, validGrid.boundsMin, validGrid.boundsMax, 1 };
		const auto excessiveRes = ValidateNavmeshSnapshot(validVerts, validTris, 1, doorTris, excessiveGrid, gridCells);
		REQUIRE(excessiveRes.defect == NavmeshDefectKind::kExcessiveGridSize);
		REQUIRE(excessiveRes.FormatReason().find("gridSize=8192") != std::string::npos);

		const NavmeshGridHeader mismatchGrid{ 2, validGrid.boundsMin, validGrid.boundsMax, 1 };
		REQUIRE(ValidateNavmeshSnapshot(validVerts, validTris, 1, doorTris, mismatchGrid, gridCells).defect ==
		        NavmeshDefectKind::kMeshGridCellCountMismatch);

		const std::array<std::uint16_t, 2> badCell0{ 0, 5 };
		const std::array<std::span<const std::uint16_t>, 1> badGridCells{ badCell0 };
		const auto badGridTriRes =
			ValidateNavmeshSnapshot(validVerts, validTris, 1, doorTris, validGrid, badGridCells);
		REQUIRE(badGridTriRes.defect == NavmeshDefectKind::kOutOfBoundsGridTriangle);
		REQUIRE(badGridTriRes.FormatReason().find("tri=5") != std::string::npos);

		return true;
	}

	bool TestLeafFunctionEntryInspection()
	{
		static constexpr std::array<std::byte, 16> kExpectedPrologue{
			std::byte{ 0x8B }, std::byte{ 0x02 },
			std::byte{ 0x89 }, std::byte{ 0x01 },
			std::byte{ 0x8B }, std::byte{ 0x42 }, std::byte{ 0x04 },
			std::byte{ 0x89 }, std::byte{ 0x41 }, std::byte{ 0x04 },
			std::byte{ 0x8B }, std::byte{ 0x42 }, std::byte{ 0x08 },
			std::byte{ 0x89 }, std::byte{ 0x41 }, std::byte{ 0x08 },
		};
		constexpr std::uintptr_t kEntryAddr = 0x1411B68B0ULL;

		const auto exact = NavmeshGuard::InspectLeafFunctionEntry(kExpectedPrologue, kEntryAddr, kExpectedPrologue);
		REQUIRE(exact.kind == NavmeshGuard::CallSiteMatchKind::kExactTarget);
		REQUIRE(exact.target == kEntryAddr);

		std::array<std::byte, 16> relJmpBytes = kExpectedPrologue;
		relJmpBytes[0] = std::byte{ 0xE9 };
		const std::int32_t disp = 0x00024000;
		std::memcpy(relJmpBytes.data() + 1, &disp, sizeof(disp));
		const auto chainedRel = NavmeshGuard::InspectLeafFunctionEntry(relJmpBytes, kEntryAddr, kExpectedPrologue);
		REQUIRE(chainedRel.kind == NavmeshGuard::CallSiteMatchKind::kChainedTarget);
		REQUIRE(chainedRel.target == kEntryAddr + 5 + disp);

		std::array<std::byte, 16> absRelay{
			std::byte{ 0xFF }, std::byte{ 0x25 },
			std::byte{ 0x00 }, std::byte{ 0x00 }, std::byte{ 0x00 }, std::byte{ 0x00 },
		};
		const std::uintptr_t hookAddr = 0x7FFA12345678ULL;
		std::memcpy(absRelay.data() + 6, &hookAddr, sizeof(hookAddr));
		const auto chainedAbs = NavmeshGuard::InspectLeafFunctionEntry(absRelay, kEntryAddr, kExpectedPrologue);
		REQUIRE(chainedAbs.kind == NavmeshGuard::CallSiteMatchKind::kChainedTarget);
		REQUIRE(chainedAbs.target == hookAddr);

		// 6-byte RIP-relative indirect relay (Detours / SafetyHook): FF 25 <non-zero disp32>
		std::array<std::byte, 16> ripIndirectRelay{
			std::byte{ 0xFF }, std::byte{ 0x25 },
			std::byte{ 0x20 }, std::byte{ 0x10 }, std::byte{ 0x00 }, std::byte{ 0x00 },
		};
		const auto chainedIndirect = NavmeshGuard::InspectLeafFunctionEntry(ripIndirectRelay, kEntryAddr, kExpectedPrologue);
		REQUIRE(chainedIndirect.kind == NavmeshGuard::CallSiteMatchKind::kChainedIndirectSlot);
		REQUIRE(chainedIndirect.target == kEntryAddr + 6 + 0x1020);

		std::array<std::byte, 16> badBytes = kExpectedPrologue;
		badBytes[0] = std::byte{ 0xCC };
		REQUIRE(NavmeshGuard::InspectLeafFunctionEntry(badBytes, kEntryAddr, kExpectedPrologue).kind ==
		        NavmeshGuard::CallSiteMatchKind::kMismatch);
		return true;
	}

	bool TestExtendedHudFormatting()
	{
		REQUIRE(
			NavmeshGuard::FormatHudNotificationWithReason(0, "Test.esp", "anything") ==
			"NavmeshInfoCrashFix: Intercepted broken NavMesh - see SKSE log");
		REQUIRE(
			NavmeshGuard::FormatHudNotificationWithReason(0x0007FF1C, "BrokenMod.esp", "missing meshGrid") ==
			"NavmeshInfoCrashFix: Broken NavMesh 0x0007FF1C (BrokenMod.esp, missing meshGrid) - see SKSE log");
		const auto longReason = NavmeshGuard::FormatHudNotificationWithReason(
			0x0007FF1C,
			"BrokenMod.esp",
			"very long structural failure reason exceeding the maximum hud suffix width");
		REQUIRE(longReason.find("...") != std::string::npos);

		// Ensure UTF-8 multibyte boundaries are preserved when truncating reasons too:
		// 32 ASCII bytes followed by 2-byte UTF-8 'ä' (\xC3\xA4) + "tail" (38 bytes > kHudReasonMaxLen 36).
		// Cut at 33 lands on continuation byte \xA4 and must back up cleanly to byte 32 before "...".
		const std::string utf8Reason = "01234567890123456789012345678901\xC3\xA4" "tail";
		const auto utf8Toast = NavmeshGuard::FormatHudNotificationWithReason(0x0007FF1C, "Mod.esp", utf8Reason);
		REQUIRE(
			utf8Toast ==
			"NavmeshInfoCrashFix: Broken NavMesh 0x0007FF1C (Mod.esp, 01234567890123456789012345678901...) - see SKSE log");

		REQUIRE(NavmeshGuard::FormatStartupScanHudSummary(0).empty());
		REQUIRE(
			NavmeshGuard::FormatStartupScanHudSummary(1) ==
			"NavmeshInfoCrashFix: Startup scan safeguarded 1 broken NavMesh - see SKSE log");
		REQUIRE(
			NavmeshGuard::FormatStartupScanHudSummary(4) ==
			"NavmeshInfoCrashFix: Startup scan safeguarded 4 broken NavMeshes - see SKSE log");
		return true;
	}
	bool TestLockFreeQuarantineLookup()
	{
		NavmeshGuard::LockFreeQuarantineLookup lookup{};
		REQUIRE(!lookup.HasEntries());
		REQUIRE(lookup.TryContains(0) == std::optional<bool>{ false });
		REQUIRE(lookup.TryContains(0x0007FF1C) == std::optional<bool>{ false });

		std::unordered_set<std::uint32_t> ids{ 0x05001234u, 0x0007FF1Cu, 0xFE00A801u, 0x02045678u };
		lookup.SyncFrom(ids);
		REQUIRE(lookup.HasEntries());
		for (const auto id : ids) {
			REQUIRE(lookup.TryContains(id) == std::optional<bool>{ true });
		}
		// Unrelated IDs must resolve deterministically to false (never nullopt) when <= 64 entries.
		for (std::uint32_t i = 1; i <= 500; ++i) {
			REQUIRE(lookup.TryContains(0x60000000u + i) == std::optional<bool>{ false });
		}

		// Removing an entry updates both Bloom and sorted inline table cleanly.
		ids.erase(0x0007FF1Cu);
		lookup.SyncFrom(ids);
		REQUIRE(lookup.TryContains(0x0007FF1Cu) == std::optional<bool>{ false });
		REQUIRE(lookup.TryContains(0x05001234u) == std::optional<bool>{ true });

		// Overflow (>64 IDs): inline IDs return true; bloom-hit non-inline IDs signal nullopt for mutex fallback.
		std::unordered_set<std::uint32_t> largeSet;
		for (std::uint32_t i = 1; i <= 80; ++i) {
			largeSet.insert(0x70000000u + i);
		}
		lookup.SyncFrom(largeSet);
		std::size_t trueCount = 0;
		std::size_t fallbackCount = 0;
		for (const auto id : largeSet) {
			const auto res = lookup.TryContains(id);
			REQUIRE(res != std::optional<bool>{ false });  // Zero false negatives!
			if (res == std::optional<bool>{ true }) {
				++trueCount;
			} else {
				++fallbackCount;
			}
		}
		REQUIRE(trueCount == NavmeshGuard::LockFreeQuarantineLookup::kInlineCapacity);
		REQUIRE(fallbackCount == 80 - NavmeshGuard::LockFreeQuarantineLookup::kInlineCapacity);

		// Concurrent SyncFrom + TryContains stress test.
		std::atomic<bool> ok{ true };
		std::unordered_set<std::uint32_t> base{ 0x00ABCDEFu };
		lookup.SyncFrom(base);
		std::thread writer([&]() {
			std::unordered_set<std::uint32_t> cur = base;
			for (std::uint32_t i = 1; i <= 40; ++i) {
				cur.insert(0x80000000u + i);
				lookup.SyncFrom(cur);
			}
		});
		std::thread reader([&]() {
			for (int iter = 0; iter < 10000; ++iter) {
				const auto r = lookup.TryContains(0x00ABCDEFu);
				if (r == std::optional<bool>{ false }) {
					ok.store(false, std::memory_order_relaxed);
					break;
				}
			}
		});
		writer.join();
		reader.join();
		REQUIRE(ok.load());

		lookup.Clear();
		REQUIRE(!lookup.HasEntries());
		REQUIRE(lookup.TryContains(0x00ABCDEFu) == std::optional<bool>{ false });
		return true;
	}
	bool TestFastHeaderCoverClosedDoorsAndPortalSanitization()
	{
		using NavmeshGuard::NavmeshDefectKind;
		using NavmeshGuard::NavmeshEdgePortalEntry;
		using NavmeshGuard::NavmeshGridHeader;
		using NavmeshGuard::NavmeshHeaderDefect;
		using NavmeshGuard::NavmeshPoint3;
		using NavmeshGuard::NavmeshTriangleData;
		using NavmeshGuard::RepairedPortalEdge;

		// 1. O(1) header sanity check
		REQUIRE(NavmeshGuard::ValidateNavmeshHeaderFast(4, true, 2, true, 1, true) == NavmeshHeaderDefect::kNone);
		REQUIRE(NavmeshGuard::ValidateNavmeshHeaderFast(2, true, 2, true, 1, true) == NavmeshHeaderDefect::kTooFewVertices);
		REQUIRE(NavmeshGuard::ValidateNavmeshHeaderFast(4, false, 2, true, 1, true) == NavmeshHeaderDefect::kNullVertexBuffer);
		REQUIRE(NavmeshGuard::ValidateNavmeshHeaderFast(4, true, 0, true, 1, true) == NavmeshHeaderDefect::kEmptyTriangles);
		REQUIRE(NavmeshGuard::ValidateNavmeshHeaderFast(4, true, 2, false, 1, true) == NavmeshHeaderDefect::kNullTriangleBuffer);
		REQUIRE(NavmeshGuard::ValidateNavmeshHeaderFast(4, true, 2, true, 0, true) == NavmeshHeaderDefect::kMissingMeshGrid);
		REQUIRE(NavmeshGuard::ValidateNavmeshHeaderFast(4, true, 2, true, 1, false) == NavmeshHeaderDefect::kNullMeshGridData);
		REQUIRE(NavmeshGuard::NavmeshHeaderDefectLabel(NavmeshHeaderDefect::kMissingMeshGrid) == "missing meshGrid");

		// 2. Extended structural validation (closedDoors + coverTriangles)
		const std::array<NavmeshPoint3, 4> verts{
			NavmeshPoint3{ 0.0f, 0.0f, 0.0f },
			NavmeshPoint3{ 100.0f, 0.0f, 0.0f },
			NavmeshPoint3{ 0.0f, 100.0f, 0.0f },
			NavmeshPoint3{ 100.0f, 100.0f, 0.0f },
		};
		std::array<NavmeshTriangleData, 2> tris{
			NavmeshTriangleData{ { 0, 1, 2 }, { 0, 1, 2 }, 0b111u },  // edges 0,1,2 linked to extraEdgeInfo[0..2]
			NavmeshTriangleData{ { 1, 3, 2 }, { 0xFFFF, 0xFFFF, 0 }, 0u },
		};
		const std::array<std::uint16_t, 1> doorTris{ 1 };
		const std::array<std::uint16_t, 1> goodClosed{ 0 };
		const std::array<std::uint16_t, 1> badClosed{ 2 };
		const std::array<std::uint16_t, 1> goodCover{ 1 };
		const std::array<std::uint16_t, 1> badCover{ 7 };
		const std::array<std::uint16_t, 2> cell0{ 0, 1 };
		const NavmeshGridHeader            grid{ 1, { 0.0f, 0.0f, 0.0f }, { 100.0f, 100.0f, 0.0f }, 1 };

		auto runFull = [&](std::span<const std::uint16_t> a_closed, std::span<const std::uint16_t> a_cover) {
			return NavmeshGuard::ValidateNavmeshStructureFull(
				verts.size(),
				[&](std::size_t i) noexcept { return verts[i]; },
				tris.size(),
				[&](std::size_t i) noexcept { return tris[i]; },
				3,
				doorTris.size(),
				[&](std::size_t i) noexcept { return doorTris[i]; },
				a_closed.size(),
				[&](std::size_t i) noexcept { return a_closed[i]; },
				a_cover.size(),
				[&](std::size_t i) noexcept { return a_cover[i]; },
				grid,
				[&](std::size_t, auto&& visit) noexcept {
					for (auto tri : cell0) {
						visit(tri);
					}
				});
		};

		REQUIRE(runFull(goodClosed, goodCover).IsValid());
		const auto closedFail = runFull(badClosed, goodCover);
		REQUIRE(closedFail.defect == NavmeshDefectKind::kOutOfBoundsClosedDoorTriangle);
		REQUIRE(closedFail.FormatReason().find("closedDoor=0") != std::string::npos);

		const auto coverFail = runFull(goodClosed, badCover);
		REQUIRE(coverFail.defect == NavmeshDefectKind::kOutOfBoundsCoverTriangle);
		REQUIRE(coverFail.FormatReason().find("tri=7") != std::string::npos);

		// 3. Surgical cross-mesh portal sanitization
		// extra[0]: healthy kPortal to 0x1000 tri 3
		// extra[1]: broken kPortal to 0x2000 tri 999 (OOB)
		// extra[2]: kLedgeUp (type=1, non-portal) — must NEVER be touched
		const std::array<NavmeshEdgePortalEntry, 3> extra{
			NavmeshEdgePortalEntry{ 0u, 0x00001000u, 3u },
			NavmeshEdgePortalEntry{ 0u, 0x00002000u, 999u },
			NavmeshEdgePortalEntry{ 1u, 0x00000000u, 999u },
		};
		std::vector<RepairedPortalEdge> repaired;
		const std::size_t               count = NavmeshGuard::SanitizeNavmeshPortalEdges(
			tris.size(),
			[&](std::size_t i) noexcept { return tris[i]; },
			extra.size(),
			[&](std::size_t i) noexcept { return extra[i]; },
			[](std::uint32_t targetId, std::uint16_t targetTri) noexcept -> std::string_view {
				if (targetId == 0x00002000u && targetTri >= 10u) {
					return "out-of-bounds target portal triangle";
				}
				return {};
			},
			[&](std::size_t triIdx, std::uint8_t edge) noexcept {
				tris[triIdx].triangleFlags = static_cast<std::uint16_t>(
					tris[triIdx].triangleFlags & ~static_cast<std::uint16_t>(1u << edge));
				tris[triIdx].triangles[edge] = NavmeshGuard::kNoNeighborTriangle;
			},
			[&](const RepairedPortalEdge& r, std::string_view) {
				repaired.push_back(r);
			});

		REQUIRE(count == 1);
		REQUIRE(repaired.size() == 1);
		REQUIRE(repaired[0].triangleIndex == 0 && repaired[0].edgeIndex == 1 && repaired[0].targetMeshId == 0x00002000u);
		// Edge 0 (healthy portal) and Edge 2 (kLedgeUp) must remain intact; Edge 1 cleared to 0xFFFF.
		REQUIRE(tris[0].triangles[0] == 0);
		REQUIRE(tris[0].triangles[1] == NavmeshGuard::kNoNeighborTriangle);
		REQUIRE(tris[0].triangles[2] == 2);
		REQUIRE(tris[0].triangleFlags == 0b101u);

		// 4. Header + structural uint16 triangle limit & grid section length checks
		REQUIRE(NavmeshGuard::ValidateNavmeshHeaderFast(4, true, 0x10000u, true, 1, true) == NavmeshHeaderDefect::kTooManyTriangles);
		REQUIRE(NavmeshGuard::NavmeshHeaderDefectLabel(NavmeshHeaderDefect::kTooManyTriangles) == "triangle count exceeds uint16 limit");
		const auto tooManyRes = NavmeshGuard::ValidateNavmeshStructure(
			verts.size(),
			[&](std::size_t i) noexcept { return verts[i]; },
			0x10000u,
			[&](std::size_t) noexcept { return tris[0]; },
			0,
			0,
			[](std::size_t) noexcept { return std::uint16_t{ 0 }; },
			grid,
			[](std::size_t, auto&&) noexcept {});
		REQUIRE(tooManyRes.defect == NavmeshDefectKind::kTooManyTriangles);
		REQUIRE(tooManyRes.FormatReason().find("max=65535") != std::string::npos);

		NavmeshGridHeader negSectionGrid = grid;
		negSectionGrid.columnSectionLen = -1.0f;
		REQUIRE(
			NavmeshGuard::ValidateNavmeshSnapshot(verts, tris, 3, doorTris, negSectionGrid, std::array<std::span<const std::uint16_t>, 1>{ cell0 }).defect ==
			NavmeshDefectKind::kInvalidGridSectionLength);

		NavmeshGridHeader nanSectionGrid = grid;
		nanSectionGrid.rowSectionLen = std::numeric_limits<float>::quiet_NaN();
		REQUIRE(
			NavmeshGuard::ValidateNavmeshSnapshot(verts, tris, 3, doorTris, nanSectionGrid, std::array<std::span<const std::uint16_t>, 1>{ cell0 }).defect ==
			NavmeshDefectKind::kInvalidGridSectionLength);

		// 5. SanitizeNavmeshPortalEdges must allow throwing callbacks to propagate to caller try/catch
		std::array<NavmeshTriangleData, 1> throwTri{
			NavmeshTriangleData{ { 0, 1, 2 }, { 1, 0xFFFF, 0xFFFF }, 0b001u }
		};
		bool caughtCallbackThrow = false;
		try {
			(void)NavmeshGuard::SanitizeNavmeshPortalEdges(
				throwTri.size(),
				[&](std::size_t i) noexcept { return throwTri[i]; },
				extra.size(),
				[&](std::size_t i) noexcept { return extra[i]; },
				[](std::uint32_t, std::uint16_t) noexcept -> std::string_view { return "broken"; },
				[](std::size_t, std::uint8_t) noexcept {},
				[](const RepairedPortalEdge&, std::string_view) { throw 42; });
		} catch (int v) {
			caughtCallbackThrow = (v == 42);
		}
		REQUIRE(caughtCallbackThrow);

		// 6. Combined HUD summary formatting
		REQUIRE(
			NavmeshGuard::FormatStartupScanHudSummary(0, 1) ==
			"NavmeshInfoCrashFix: Startup scan repaired 1 broken NavMesh portal link - see SKSE log");
		REQUIRE(
			NavmeshGuard::FormatStartupScanHudSummary(2, 3) ==
			"NavmeshInfoCrashFix: Startup scan safeguarded 2 broken NavMeshes and 3 portal links - see SKSE log");
		return true;
	}

	bool TestLocalizationAutoDetectAndAllLanguages()
	{
		using namespace NavmeshInfoCrashFix::Localization;

		// Auto-detect all Skyrim languages
		REQUIRE(ResolveLanguage("auto", "ENGLISH") == Language::kEnglish);
		REQUIRE(ResolveLanguage("auto", "GERMAN") == Language::kGerman);
		REQUIRE(ResolveLanguage("auto", "FRENCH") == Language::kFrench);
		REQUIRE(ResolveLanguage("auto", "SPANISH") == Language::kSpanish);
		REQUIRE(ResolveLanguage("auto", "ITALIAN") == Language::kItalian);
		REQUIRE(ResolveLanguage("auto", "RUSSIAN") == Language::kRussian);
		REQUIRE(ResolveLanguage("auto", "POLISH") == Language::kPolish);
		REQUIRE(ResolveLanguage("auto", "JAPANESE") == Language::kJapanese);
		REQUIRE(ResolveLanguage("auto", "CHINESE") == Language::kChineseSimplified);
		REQUIRE(ResolveLanguage("auto", "tchinese") == Language::kChineseTraditional);

		// Unknown or empty Skyrim language falls back cleanly to English
		REQUIRE(ResolveLanguage("auto", "") == Language::kEnglish);
		REQUIRE(ResolveLanguage("auto", "KLINGON") == Language::kEnglish);

		// Explicit INI override wins over Skyrim language; unknown override falls back to English
		REQUIRE(ResolveLanguage("German", "ENGLISH") == Language::kGerman);
		REQUIRE(ResolveLanguage("Polish", "GERMAN") == Language::kPolish);
		REQUIRE(ResolveLanguage("UnknownLang", "GERMAN") == Language::kEnglish);

		// Every language table must have non-empty core UI strings
		for (const auto lang : {
				 Language::kEnglish,
				 Language::kGerman,
				 Language::kFrench,
				 Language::kSpanish,
				 Language::kItalian,
				 Language::kRussian,
				 Language::kPolish,
				 Language::kJapanese,
				 Language::kChineseSimplified,
				 Language::kChineseTraditional }) {
			const auto& s = GetStrings(lang);
			REQUIRE(s.bannerSingle && s.bannerSingle[0] != '\0');
			REQUIRE(s.chkShowBanner && s.chkShowBanner[0] != '\0');
			REQUIRE(s.popupTitle && s.popupTitle[0] != '\0');
			REQUIRE(s.btnYesTeleport && s.btnYesTeleport[0] != '\0');
			REQUIRE(s.btnCancel && s.btnCancel[0] != '\0');
			REQUIRE(s.btnTeleport && s.btnTeleport[0] != '\0');
			REQUIRE(s.labelBrokenPortal && s.labelBrokenPortal[0] != '\0');
		}
		return true;
	}

	bool TestVisualDebuggerIniAndHotkeyParsing()
	{
		using namespace NavmeshInfoCrashFix::VisualLogic;

		const auto def = ParseVisualDebuggerIni("");
		REQUIRE(def.enabled);
		REQUIRE(def.promptOnFinding);
		REQUIRE(!def.promptOnRepairedPortals);
		REQUIRE(def.showStatusBanner);
		REQUIRE(def.show3DMarkers);
		REQUIRE(def.show3DLabels);
		REQUIRE(def.toggleKeyVk == 0x77u);
		REQUIRE(def.toggleKeyName == "F8");
		REQUIRE(def.languageSetting == "auto");

		const auto custom = ParseVisualDebuggerIni(
			"\xEF\xBB\xBF[VisualDebugger]\r\n"
			"bEnabled = false ; disable overlay\r\n"
			"bPromptOnFinding = off\r\n"
			"bPromptOnRepairedPortals = true\r\n"
			"bShowStatusBanner = false\r\n"
			"bShow3DMarkers = 1\r\n"
			"bShow3DLabels = no\r\n"
			"sToggleKey = Insert # custom key\r\n"
			"sLanguage = German\r\n");
		REQUIRE(!custom.enabled);
		REQUIRE(!custom.promptOnFinding);
		REQUIRE(custom.promptOnRepairedPortals);
		REQUIRE(!custom.showStatusBanner);
		REQUIRE(custom.show3DMarkers);
		REQUIRE(!custom.show3DLabels);
		REQUIRE(custom.toggleKeyVk == 0x2Du);
		REQUIRE(custom.toggleKeyName == "Insert");
		REQUIRE(custom.languageSetting == "German");

		const auto hexKey = ParseToggleKeyVk("0x78");
		REQUIRE(hexKey.has_value() && hexKey->vk == 0x78u);
		const auto letterKey = ParseToggleKeyVk("k");
		REQUIRE(letterKey.has_value() && letterKey->vk == static_cast<std::uint32_t>('K') && letterKey->displayName == "K");
		REQUIRE(!ParseToggleKeyVk("BogusKey").has_value());
		return true;
	}

	bool TestSafeTeleportPoseMath()
	{
		using namespace NavmeshInfoCrashFix::VisualLogic;

		// Portal edge on edge 0 ((0,0,0) -> (100,0,0)), opposite vertex at (50,100,0)
		GeometrySnapshot portal{};
		portal.hasTriangle = true;
		portal.tri[0] = { 0.0f, 0.0f, 0.0f };
		portal.tri[1] = { 100.0f, 0.0f, 0.0f };
		portal.tri[2] = { 50.0f, 100.0f, 0.0f };
		portal.highlightEdge = 0;

		const auto tp = ComputeSafeTeleportPose(portal, false, 0, 0);
		REQUIRE(tp.valid);
		// Must stand inside the healthy triangle (x=50, y=72, z=24) facing south (-Y -> yaw ~ pi)
		REQUIRE(std::fabs(tp.position.x - 50.0f) < 1e-3f);
		REQUIRE(std::fabs(tp.position.y - 72.0f) < 1e-3f);
		REQUIRE(tp.position.z > 10.0f);
		REQUIRE(std::fabs(std::fabs(tp.yawRad) - 3.14159265f) < 0.05f);

		// Exterior fallback when geometry had pure NaN vertices
		GeometrySnapshot empty{};
		const auto extTp = ComputeSafeTeleportPose(empty, true, 4, -2);
		REQUIRE(extTp.valid);
		REQUIRE(std::fabs(extTp.position.x - (4.0f * 4096.0f + 2048.0f)) < 1e-2f);
		REQUIRE(std::fabs(extTp.position.y - (-2.0f * 4096.0f + 2048.0f)) < 1e-2f);
		return true;
	}

	bool TestClipped3DSegmentProjection()
	{
		using namespace NavmeshInfoCrashFix::VisualLogic;

		// Simple perspective-like matrix: clip = (x, y, z, z)
		const float m[4][4] = {
			{ 1.0f, 0.0f, 0.0f, 0.0f },
			{ 0.0f, 1.0f, 0.0f, 0.0f },
			{ 0.0f, 0.0f, 1.0f, 0.0f },
			{ 0.0f, 0.0f, 1.0f, 0.0f }
		};

		// Point directly at center (0, 0, 10) -> screen center (960, 540)
		Vec2f center{};
		REQUIRE(ProjectWorldPointToScreen(m, 0.0f, 1.0f, 0.0f, 1.0f, 1920.0f, 1080.0f, { 0.0f, 0.0f, 10.0f }, center));
		REQUIRE(std::fabs(center.x - 960.0f) < 1e-2f);
		REQUIRE(std::fabs(center.y - 540.0f) < 1e-2f);

		// Point behind camera -> rejected
		Vec2f behind{};
		REQUIRE(!ProjectWorldPointToScreen(m, 0.0f, 1.0f, 0.0f, 1.0f, 1920.0f, 1080.0f, { 0.0f, 0.0f, -5.0f }, behind));

		// Segment crossing near plane -> cleanly clipped instead of rejected or inverted
		Vec2f s0{}, s1{};
		REQUIRE(ProjectClippedSegment3D(m, 0.0f, 1.0f, 0.0f, 1.0f, 1920.0f, 1080.0f, { 0.0f, 0.0f, -10.0f }, { 0.0f, 0.0f, 10.0f }, s0, s1));
		REQUIRE(std::fabs(s0.x - 960.0f) < 1e-2f && std::fabs(s1.x - 960.0f) < 1e-2f);

		// Segment fully behind camera -> rejected
		REQUIRE(!ProjectClippedSegment3D(m, 0.0f, 1.0f, 0.0f, 1.0f, 1920.0f, 1080.0f, { 0.0f, 0.0f, -10.0f }, { 1.0f, 0.0f, -2.0f }, s0, s1));

		const auto edges = BuildAabbEdges({ 0.0f, 0.0f, 0.0f }, { 10.0f, 10.0f, 10.0f });
		REQUIRE(edges.size() == 12u);
		return true;
	}

	bool TestTeleportArrivalSearchAndPreferredTriangle()
	{
		using namespace NavmeshInfoCrashFix::VisualLogic;
		using NavmeshGuard::NavmeshDefectKind;
		using NavmeshGuard::NavmeshValidationResult;

		// 1. PreferredTriangleIndex() only returns triangle-indexed defects
		NavmeshValidationResult edgeDefect{ NavmeshDefectKind::kOutOfBoundsEdgeLink, 14, 9, 2 };
		REQUIRE(edgeDefect.PreferredTriangleIndex() == std::optional<std::size_t>{ 14u });
		NavmeshValidationResult vtxDefect{ NavmeshDefectKind::kInvalidVertexCoordinate, 4, 0, 0 };
		REQUIRE(!vtxDefect.PreferredTriangleIndex().has_value());
		NavmeshValidationResult okDefect{};
		REQUIRE(!okDefect.PreferredTriangleIndex().has_value());

		// 2. Same-worldspace distant exterior teleport must NOT trigger premature arrival before CenterOnCell moves player
		REQUIRE(!HasArrivedAtPendingTeleport(
			true, 0x00009000u, 0x0000003Cu, { 120000.0f, -80000.0f, 100.0f },
			true, 0x00009777u, 0x0000003Cu, { 20000.0f, -8000.0f, 100.0f },
			false, 16));
		// Even after 500ms, still far away -> not arrived
		REQUIRE(!HasArrivedAtPendingTeleport(
			true, 0x00009000u, 0x0000003Cu, { 120000.0f, -80000.0f, 100.0f },
			true, 0x00009777u, 0x0000003Cu, { 20000.0f, -8000.0f, 100.0f },
			true, 500));
		// Once LoadingMenu finished and player is within 6144 units of destination in same worldspace -> arrived
		REQUIRE(HasArrivedAtPendingTeleport(
			true, 0x00009000u, 0x0000003Cu, { 120000.0f, -80000.0f, 100.0f },
			true, 0x00009001u, 0x0000003Cu, { 119000.0f, -79500.0f, 100.0f },
			true, 300));
		// Exact cell FormID match -> always arrived (interior or exterior)
		REQUIRE(HasArrivedAtPendingTeleport(
			false, 0x5C000834u, 0u, { 0.0f, 0.0f, 0.0f },
			false, 0x5C000834u, 0u, { 500.0f, 500.0f, 0.0f },
			false, 16));

		// 3. Search filter helper & all 10 languages have non-empty searchHint
		REQUIRE(ContainsIgnoreCaseAscii("JK's Whiterun's Outskirts.esp", "whiterun"));
		REQUIRE(ContainsIgnoreCaseAscii("0x000EA08A", "ea08a"));
		REQUIRE(!ContainsIgnoreCaseAscii("JKs Skyrim.esp", "riften"));
		for (const auto lang : {
				 NavmeshInfoCrashFix::Localization::Language::kEnglish,
				 NavmeshInfoCrashFix::Localization::Language::kGerman,
				 NavmeshInfoCrashFix::Localization::Language::kFrench,
				 NavmeshInfoCrashFix::Localization::Language::kSpanish,
				 NavmeshInfoCrashFix::Localization::Language::kItalian,
				 NavmeshInfoCrashFix::Localization::Language::kRussian,
				 NavmeshInfoCrashFix::Localization::Language::kPolish,
				 NavmeshInfoCrashFix::Localization::Language::kJapanese,
				 NavmeshInfoCrashFix::Localization::Language::kChineseSimplified,
				 NavmeshInfoCrashFix::Localization::Language::kChineseTraditional }) {
			const auto& st = NavmeshInfoCrashFix::Localization::GetStrings(lang);
			REQUIRE(st.searchHint && st.searchHint[0] != '\0');
		}
		return true;
	}

	bool TestUiScalingAndLabelClamping()
	{
		using namespace NavmeshInfoCrashFix::VisualLogic;

		REQUIRE(std::fabs(ComputeFontSizeForHeight(1080) - 19.0f) < 1e-3f);
		REQUIRE(ComputeFontSizeForHeight(1440) >= 24.0f && ComputeFontSizeForHeight(1440) <= 26.0f);
		REQUIRE(ComputeFontSizeForHeight(2160) == 34.0f);
		REQUIRE(ComputeFontSizeForHeight(720) == 16.0f);
		REQUIRE(ComputeFontSizeForHeight(0) == 19.0f);

		// Label near top-left border clamps inside screen padding [8, ...]
		const auto topCorner = ComputeClampedLabelBoxOrigin({ 10.0f, 20.0f }, 220.0f, 90.0f, 1920.0f, 1080.0f);
		REQUIRE(topCorner.has_value());
		REQUIRE(topCorner->x >= 8.0f && topCorner->y >= 8.0f);

		// Label far off-screen is rejected cleanly
		REQUIRE(!ComputeClampedLabelBoxOrigin({ -400.0f, 500.0f }, 220.0f, 90.0f, 1920.0f, 1080.0f).has_value());
		REQUIRE(!ComputeClampedLabelBoxOrigin({ 500.0f, -10.0f }, 220.0f, 90.0f, 1920.0f, 1080.0f).has_value());

		// Broken navmesh (non-portal) without bounds stands safely over centroid looking slightly downward
		GeometrySnapshot brokenTri{};
		brokenTri.hasTriangle = true;
		brokenTri.tri[0] = { 0.0f, 0.0f, 10.0f };
		brokenTri.tri[1] = { 90.0f, 0.0f, 10.0f };
		brokenTri.tri[2] = { 0.0f, 90.0f, 10.0f };
		brokenTri.highlightEdge = 0xFFu;
		const auto btp = ComputeSafeTeleportPose(brokenTri, false, 0, 0);
		REQUIRE(btp.valid);
		REQUIRE(std::fabs(btp.position.x - 30.0f) < 1e-2f);
		REQUIRE(std::fabs(btp.position.y - 30.0f) < 1e-2f);
		REQUIRE(btp.pitchRad > 0.45f);
		return true;
	}

	bool TestPrintableToggleKeyGuard()
	{
		using namespace NavmeshInfoCrashFix::VisualLogic;

		REQUIRE(!IsPrintableToggleVk(0x77u));  // F8
		REQUIRE(!IsPrintableToggleVk(0x70u));  // F1
		REQUIRE(!IsPrintableToggleVk(0x7Bu));  // F12
		REQUIRE(!IsPrintableToggleVk(0x2Du));  // Insert
		REQUIRE(!IsPrintableToggleVk(0x24u));  // Home

		REQUIRE(IsPrintableToggleVk(static_cast<std::uint32_t>('K')));
		REQUIRE(IsPrintableToggleVk(static_cast<std::uint32_t>('A')));
		REQUIRE(IsPrintableToggleVk(static_cast<std::uint32_t>('5')));
		REQUIRE(IsPrintableToggleVk(0x60u));  // Num0
		REQUIRE(IsPrintableToggleVk(0xC0u));  // Tilde
		return true;
	}

	bool TestNearPlaneTriangleClipping()
	{
		using namespace NavmeshInfoCrashFix::VisualLogic;

		// Simple perspective-like matrix: clip = (x, y, z, z)
		const float m[4][4] = {
			{ 1.0f, 0.0f, 0.0f, 0.0f },
			{ 0.0f, 1.0f, 0.0f, 0.0f },
			{ 0.0f, 0.0f, 1.0f, 0.0f },
			{ 0.0f, 0.0f, 1.0f, 0.0f }
		};

		// 1. All 3 vertices in front -> 3 projected points
		const auto full = ProjectClippedTriangle3D(
			m, 0.0f, 1.0f, 0.0f, 1.0f, 1920.0f, 1080.0f,
			{ -1.0f, 0.0f, 10.0f }, { 1.0f, 0.0f, 10.0f }, { 0.0f, 1.0f, 10.0f });
		REQUIRE(full.count == 3u);

		// 2. One vertex behind camera -> Sutherland-Hodgman produces a 4-vertex quad
		const auto oneBehind = ProjectClippedTriangle3D(
			m, 0.0f, 1.0f, 0.0f, 1.0f, 1920.0f, 1080.0f,
			{ 0.0f, 0.0f, -5.0f }, { -2.0f, 0.0f, 10.0f }, { 2.0f, 0.0f, 10.0f });
		REQUIRE(oneBehind.count == 4u);

		// 3. Two vertices behind camera -> clipped down to 3-vertex triangle
		const auto twoBehind = ProjectClippedTriangle3D(
			m, 0.0f, 1.0f, 0.0f, 1.0f, 1920.0f, 1080.0f,
			{ -2.0f, 0.0f, -5.0f }, { 2.0f, 0.0f, -5.0f }, { 0.0f, 1.0f, 10.0f });
		REQUIRE(twoBehind.count == 3u);

		// 4. All 3 vertices behind camera -> 0 points
		const auto allBehind = ProjectClippedTriangle3D(
			m, 0.0f, 1.0f, 0.0f, 1.0f, 1920.0f, 1080.0f,
			{ -1.0f, 0.0f, -5.0f }, { 1.0f, 0.0f, -5.0f }, { 0.0f, 1.0f, -2.0f });
		REQUIRE(allBehind.count == 0u);
		return true;
	}

	bool TestInwardBoundsTeleportAndReturnLocalization()
	{
		using namespace NavmeshInfoCrashFix::VisualLogic;

		// Broken triangle near corner of a room AABB: must step INWARD toward AABB center (never into a wall!)
		GeometrySnapshot corner{};
		corner.hasTriangle = true;
		corner.tri[0] = { 0.0f, 0.0f, 0.0f };
		corner.tri[1] = { 30.0f, 0.0f, 0.0f };
		corner.tri[2] = { 0.0f, 30.0f, 0.0f };
		corner.highlightEdge = 0xFFu;
		corner.hasBounds = true;
		corner.boundsMin = { 0.0f, 0.0f, 0.0f };
		corner.boundsMax = { 400.0f, 400.0f, 50.0f };

		const auto tp = ComputeSafeTeleportPose(corner, false, 0, 0);
		REQUIRE(tp.valid);
		// Centroid is (10, 10, 0), AABB center is (200, 200, 25) -> must step inward (+X, +Y) inside bounds!
		REQUIRE(tp.position.x > 50.0f && tp.position.x < 100.0f);
		REQUIRE(tp.position.y > 50.0f && tp.position.y < 100.0f);
		// Must face back toward centroid (-X, -Y -> yaw ~ -3pi/4)
		REQUIRE(tp.yawRad < -2.0f && tp.yawRad > -2.6f);

		// Verify all 10 languages have non-empty Return button and HUD strings
		for (const auto lang : {
				 NavmeshInfoCrashFix::Localization::Language::kEnglish,
				 NavmeshInfoCrashFix::Localization::Language::kGerman,
				 NavmeshInfoCrashFix::Localization::Language::kFrench,
				 NavmeshInfoCrashFix::Localization::Language::kSpanish,
				 NavmeshInfoCrashFix::Localization::Language::kItalian,
				 NavmeshInfoCrashFix::Localization::Language::kRussian,
				 NavmeshInfoCrashFix::Localization::Language::kPolish,
				 NavmeshInfoCrashFix::Localization::Language::kJapanese,
				 NavmeshInfoCrashFix::Localization::Language::kChineseSimplified,
				 NavmeshInfoCrashFix::Localization::Language::kChineseTraditional }) {
			const auto& st = NavmeshInfoCrashFix::Localization::GetStrings(lang);
			REQUIRE(st.btnReturn && st.btnReturn[0] != '\0');
			REQUIRE(st.hudReturning && st.hudReturning[0] != '\0');
		}
		return true;
	}

	bool TestLoadedGridClientScalingAndSysKeyTrigger()
	{
		using namespace NavmeshInfoCrashFix::VisualLogic;

		// 1. Exterior uGridsToLoad=5 Chebyshev check (<= 6144u on both axes)
		REQUIRE(IsWithinLoadedExteriorGrid({ 0.0f, 0.0f, 0.0f }, { 6000.0f, -6000.0f, 100.0f }));
		REQUIRE(!IsWithinLoadedExteriorGrid({ 0.0f, 0.0f, 0.0f }, { 7000.0f, 0.0f, 0.0f }));
		REQUIRE(!IsWithinLoadedExteriorGrid({ 0.0f, 0.0f, 0.0f }, { 0.0f, -6500.0f, 0.0f }));

		// 2. Win32 client-to-backbuffer scaling (1280x720 window -> 1920x1080 backbuffer = 1.5x)
		const auto scaled = ScaleClientPointToBackbuffer({ 640.0f, 360.0f }, 1280.0f, 720.0f, 1920u, 1080u);
		REQUIRE(std::fabs(scaled.x - 960.0f) < 1e-2f);
		REQUIRE(std::fabs(scaled.y - 540.0f) < 1e-2f);

		// 3. WM_KEYDOWN & non-Alt WM_SYSKEYDOWN (e.g. F10) trigger cleanly; Alt+key & repeats rejected
		constexpr std::uint32_t kWmKeyDown = 0x0100u;
		constexpr std::uint32_t kWmSysKeyDown = 0x0104u;
		constexpr std::int64_t  kAltBit = std::int64_t{ 1 } << 29;
		constexpr std::int64_t  kRepeatBit = std::int64_t{ 1 } << 30;

		REQUIRE(IsFreshNonAltKeyDown(kWmKeyDown, 0, kWmKeyDown, kWmSysKeyDown));
		REQUIRE(!IsFreshNonAltKeyDown(kWmKeyDown, kRepeatBit, kWmKeyDown, kWmSysKeyDown));
		REQUIRE(IsFreshNonAltKeyDown(kWmSysKeyDown, 0, kWmKeyDown, kWmSysKeyDown));                // F10 without Alt
		REQUIRE(!IsFreshNonAltKeyDown(kWmSysKeyDown, kAltBit, kWmKeyDown, kWmSysKeyDown));         // Alt+F4 / Alt+F10
		REQUIRE(!IsFreshNonAltKeyDown(kWmSysKeyDown, kRepeatBit, kWmKeyDown, kWmSysKeyDown));      // F10 repeat
		return true;
	}

	bool TestWindingGuardBandCameraAndLabelStacking()
	{
		using namespace NavmeshInfoCrashFix::VisualLogic;

		const float m[4][4] = {
			{ 1.0f, 0.0f, 0.0f, 0.0f },
			{ 0.0f, 1.0f, 0.0f, 0.0f },
			{ 0.0f, 0.0f, 1.0f, 0.0f },
			{ 0.0f, 0.0f, 1.0f, 0.0f }
		};

		// 1. Camera matrix & port validation
		REQUIRE(IsValidCameraMatrixAndPort(m, 0.0f, 1.0f, 0.0f, 1.0f));
		REQUIRE(!IsValidCameraMatrixAndPort(m, 1.0f, 0.0f, 0.0f, 1.0f));  // inverted horizontal port
		const float zeroM[4][4]{};
		REQUIRE(!IsValidCameraMatrixAndPort(zeroM, 0.0f, 1.0f, 0.0f, 1.0f));
		float nanM[4][4]{};
		nanM[3][2] = std::numeric_limits<float>::quiet_NaN();
		REQUIRE(!IsValidCameraMatrixAndPort(nanM, 0.0f, 1.0f, 0.0f, 1.0f));

		// 2. Both CW and CCW world triangles MUST project to strictly clockwise (positive Y-down signed area)
		auto signedArea2 = [](const ClippedScreenPoly& p) {
			float a = 0.0f;
			for (std::size_t i = 0; i < p.count; ++i) {
				const auto& u = p.pts[i];
				const auto& v = p.pts[(i + 1) % p.count];
				a += u.x * v.y - v.x * u.y;
			}
			return a;
		};
		const auto polyA = ProjectClippedTriangle3D(
			m, 0.0f, 1.0f, 0.0f, 1.0f, 1920.0f, 1080.0f,
			{ -2.0f, -1.0f, 10.0f }, { 2.0f, -1.0f, 10.0f }, { 0.0f, 2.0f, 10.0f });
		const auto polyB = ProjectClippedTriangle3D(
			m, 0.0f, 1.0f, 0.0f, 1.0f, 1920.0f, 1080.0f,
			{ -2.0f, -1.0f, 10.0f }, { 0.0f, 2.0f, 10.0f }, { 2.0f, -1.0f, 10.0f });
		REQUIRE(polyA.count == 3u && signedArea2(polyA) > 0.0f);
		REQUIRE(polyB.count == 3u && signedArea2(polyB) > 0.0f);

		// 3. Liang-Barsky guard-band clipping bounds extreme near-camera segments
		Vec2f s0{}, s1{};
		REQUIRE(ProjectClippedSegment3D(
			m, 0.0f, 1.0f, 0.0f, 1.0f, 1920.0f, 1080.0f,
			{ -500.0f, 0.0f, 1.0f }, { 0.0f, 0.0f, 10.0f }, s0, s1));
		REQUIRE(s0.x >= -1920.1f && s0.x <= 3840.1f);
		REQUIRE(s1.x >= -1920.1f && s1.x <= 3840.1f);

		// 4. Overlapping 3D labels stack cleanly with zero collision
		std::array<ScreenRect, 3> placed{};
		const Vec2f               sameOrigin{ 800.0f, 500.0f };
		for (std::size_t i = 0; i < 3; ++i) {
			placed[i] = ResolveOverlappingLabelBox(sameOrigin, 260.0f, 90.0f, 1920.0f, 1080.0f, placed.data(), i);
			REQUIRE(placed[i].minY >= 8.0f && placed[i].maxY <= 1072.0f);
			for (std::size_t j = 0; j < i; ++j) {
				REQUIRE(!RectsOverlap(placed[i], placed[j], 1.0f));
			}
		}
		return true;
	}

	bool TestForegroundCursorVisibilityAndScale()
	{
		using namespace NavmeshInfoCrashFix::VisualLogic;

		const ScreenRect listRect{ 300.0f, 200.0f, 1400.0f, 800.0f };
		REQUIRE(IsPointInsideRect({ 500.0f, 400.0f }, listRect, 2.0f));
		REQUIRE(IsPointInsideRect({ 299.0f, 200.0f }, listRect, 2.0f));
		REQUIRE(!IsPointInsideRect({ 100.0f, 400.0f }, listRect, 2.0f));

		// Interactive + over ImGui list with Skyrim Scaleform CursorMenu active (OS cursor hidden):
		// must draw foreground cursor on top so pointer never disappears behind list.
		REQUIRE(ShouldDrawForegroundCursor(true, true, true, false, { 500.0f, 400.0f }, 1920.0f, 1080.0f));
		// Interactive + outside list while Skyrim CursorMenu IS open: let Skyrim's native pointer draw alone.
		REQUIRE(!ShouldDrawForegroundCursor(true, false, true, false, { 50.0f, 50.0f }, 1920.0f, 1080.0f));
		// Interactive + outside list when CursorMenu is closed: draw fallback foreground pointer everywhere.
		REQUIRE(ShouldDrawForegroundCursor(true, false, false, false, { 50.0f, 50.0f }, 1920.0f, 1080.0f));
		// Hardware OS cursor visible (e.g. SSE Display Tweaks OSCursor): never duplicate.
		REQUIRE(!ShouldDrawForegroundCursor(true, true, true, true, { 500.0f, 400.0f }, 1920.0f, 1080.0f));
		// Not interactive or invalid/NaN coords: never draw.
		REQUIRE(!ShouldDrawForegroundCursor(false, true, false, false, { 500.0f, 400.0f }, 1920.0f, 1080.0f));
		REQUIRE(!ShouldDrawForegroundCursor(true, true, false, false, { std::numeric_limits<float>::quiet_NaN(), 400.0f }, 1920.0f, 1080.0f));

		REQUIRE(ComputeForegroundCursorScale(19.0f) >= 1.15f);
		REQUIRE(ComputeForegroundCursorScale(32.0f) > ComputeForegroundCursorScale(19.0f));
		REQUIRE(ComputeForegroundCursorScale(64.0f) <= 2.5f);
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
	    !TestAtomicQuarantineBloomFilter() ||
	    !TestLockFreeQuarantineLookup() ||
	    !TestReportedNavmeshTracker() ||
	    !TestFormattingHelpers() ||
	    !TestThreadLocalReportCache() ||
	    !TestStartupScanIniParser() ||
	    !TestValidateNavmeshStructure() ||
	    !TestLeafFunctionEntryInspection() ||
	    !TestExtendedHudFormatting() ||
	    !TestFastHeaderCoverClosedDoorsAndPortalSanitization()) {
		return EXIT_FAILURE;
	}
	if (!TestLocalizationAutoDetectAndAllLanguages() ||
	    !TestVisualDebuggerIniAndHotkeyParsing() ||
	    !TestSafeTeleportPoseMath() ||
	    !TestClipped3DSegmentProjection() ||
	    !TestTeleportArrivalSearchAndPreferredTriangle() ||
	    !TestUiScalingAndLabelClamping() ||
	    !TestPrintableToggleKeyGuard() ||
	    !TestNearPlaneTriangleClipping() ||
	    !TestInwardBoundsTeleportAndReturnLocalization() ||
	    !TestLoadedGridClientScalingAndSysKeyTrigger() ||
	    !TestWindingGuardBandCameraAndLabelStacking() ||
	    !TestForegroundCursorVisibilityAndScale()) {
		return EXIT_FAILURE;
	}
	std::cout << "NavmeshGuardTests PASS (27/27 test groups passed)" << std::endl;
	return EXIT_SUCCESS;
}
