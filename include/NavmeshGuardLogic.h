#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <format>
#include <limits>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>

namespace NavmeshGuard
{
	/**
	 * Resolves the absolute target address of a 5-byte x86-64 near rel32 branch/call.
	 */
	[[nodiscard]] constexpr std::uintptr_t ResolveRel32Target(std::uintptr_t a_instructionAddr, std::int32_t a_disp) noexcept
	{
		return static_cast<std::uintptr_t>(
			static_cast<std::int64_t>(a_instructionAddr + 5) + static_cast<std::int64_t>(a_disp));
	}

	/**
	 * Reads a little-endian int32 displacement from a byte span without assuming alignment.
	 */
	[[nodiscard]] inline std::int32_t ReadInt32LE(std::span<const std::byte> a_bytes, std::size_t a_offset) noexcept
	{
		std::int32_t value = 0;
		std::memcpy(&value, a_bytes.data() + a_offset, sizeof(value));
		return value;
	}

	/**
	 * Checks whether bytes at a_offset match `movzx r14d, word ptr [rax+0x22]` (AE)
	 * or `movzx r13d, word ptr [rax+0x22]` (SE).
	 */
	[[nodiscard]] constexpr bool MatchesAdjacentMeshCountLoad(std::span<const std::byte> a_code, std::size_t a_offset) noexcept
	{
		if (a_offset + 5 > a_code.size()) {
			return false;
		}
		const auto b = a_code.subspan(a_offset, 5);
		const bool isR14OrR13 = (b[3] == std::byte{ 0x70 } || b[3] == std::byte{ 0x68 });
		return b[0] == std::byte{ 0x44 } &&
		       b[1] == std::byte{ 0x0F } &&
		       b[2] == std::byte{ 0xB7 } &&
		       isR14OrR13 &&
		       b[4] == std::byte{ 0x22 };
	}

	enum class CallSiteMatchKind
	{
		kMismatch,
		kExactTarget,
		kChainedTarget,
		kChainedIndirectSlot
	};

	struct CallSiteInspection
	{
		CallSiteMatchKind kind{ CallSiteMatchKind::kMismatch };
		std::uintptr_t    target{ 0 };
	};

	/**
	 * Inspects a 5-byte window at a_siteAddr for a `call rel32` (0xE8) and classifies whether
	 * it targets a_expectedTarget directly or an existing chained hook target.
	 */
	[[nodiscard]] inline CallSiteInspection InspectCallTargetSite(
		std::span<const std::byte> a_siteBytes,
		std::uintptr_t             a_siteAddr,
		std::uintptr_t             a_expectedTarget) noexcept
	{
		if (a_siteBytes.size() < 5 || a_siteBytes[0] != std::byte{ 0xE8 }) {
			return {};
		}
		const auto           disp = ReadInt32LE(a_siteBytes, 1);
		const std::uintptr_t target = ResolveRel32Target(a_siteAddr, disp);
		return {
			target == a_expectedTarget ? CallSiteMatchKind::kExactTarget : CallSiteMatchKind::kChainedTarget,
			target
		};
	}

	/**
	 * Inspects a 10-byte BFS window at a_siteAddr, requiring an exact 5-byte `call rel32`
	 * followed intact by `movzx r14d/r13d, word ptr [rax+0x22]`.
	 */
	[[nodiscard]] inline CallSiteInspection InspectKnownBfsCallSite(
		std::span<const std::byte> a_siteBytes,
		std::uintptr_t             a_siteAddr,
		std::uintptr_t             a_expectedGetNavmeshInfo) noexcept
	{
		if (a_siteBytes.size() < 10 || !MatchesAdjacentMeshCountLoad(a_siteBytes, 5)) {
			return {};
		}
		return InspectCallTargetSite(a_siteBytes, a_siteAddr, a_expectedGetNavmeshInfo);
	}

	/**
	 * Checks that target stub bytes begin with plausible executable instructions rather than
	 * null memory (0x00 0x00) or int3 padding (0xCC).
	 */
	[[nodiscard]] constexpr bool IsPlausibleExecutableStub(std::span<const std::byte> a_stubBytes) noexcept
	{
		if (a_stubBytes.size() < 2) {
			return false;
		}
		if (a_stubBytes[0] == std::byte{ 0xCC }) {
			return false;
		}
		if (a_stubBytes[0] == std::byte{ 0x00 } && a_stubBytes[1] == std::byte{ 0x00 }) {
			return false;
		}
		return true;
	}

	/**
	 * Decodes common x86-64 hook-trampoline relay instructions (`FF 25 00 00 00 00 <abs64>`,
	 * `E9 <rel32>`, and `EB <rel8>`) into their next jump destination, or nullopt for normal code.
	 */
	[[nodiscard]] inline std::optional<std::uintptr_t> TryResolveDirectRelayTarget(
		std::span<const std::byte> a_stubBytes,
		std::uintptr_t             a_stubAddr) noexcept
	{
		if (a_stubBytes.size() >= 14 &&
		    a_stubBytes[0] == std::byte{ 0xFF } && a_stubBytes[1] == std::byte{ 0x25 } &&
		    a_stubBytes[2] == std::byte{ 0x00 } && a_stubBytes[3] == std::byte{ 0x00 } &&
		    a_stubBytes[4] == std::byte{ 0x00 } && a_stubBytes[5] == std::byte{ 0x00 }) {
			std::uintptr_t indirectTarget = 0;
			std::memcpy(&indirectTarget, a_stubBytes.data() + 6, sizeof(indirectTarget));
			return indirectTarget;
		}
		if (a_stubBytes.size() >= 5 && a_stubBytes[0] == std::byte{ 0xE9 }) {
			return ResolveRel32Target(a_stubAddr, ReadInt32LE(a_stubBytes, 1));
		}
		if (a_stubBytes.size() >= 2 && a_stubBytes[0] == std::byte{ 0xEB }) {
			const auto disp8 = static_cast<std::int8_t>(std::to_integer<std::uint8_t>(a_stubBytes[1]));
			return static_cast<std::uintptr_t>(
				static_cast<std::int64_t>(a_stubAddr + 2) + static_cast<std::int64_t>(disp8));
		}
		return std::nullopt;
	}

	/**
	 * Decodes an out-of-line 6-byte RIP-relative indirect jump (`FF 25 <non-zero disp32>`,
	 * `jmp qword ptr [rip + disp32]`) used by Detours/SafetyHook relays into the address of
	 * its pointer slot, or returns nullopt when the stub is an inline 14-byte relay or other opcode.
	 */
	[[nodiscard]] inline std::optional<std::uintptr_t> TryResolveRipIndirectSlot(
		std::span<const std::byte> a_stubBytes,
		std::uintptr_t             a_stubAddr) noexcept
	{
		if (a_stubBytes.size() >= 6 &&
		    a_stubBytes[0] == std::byte{ 0xFF } && a_stubBytes[1] == std::byte{ 0x25 }) {
			const auto disp32 = ReadInt32LE(a_stubBytes, 2);
			if (disp32 != 0) {
				return static_cast<std::uintptr_t>(
					static_cast<std::int64_t>(a_stubAddr + 6) + static_cast<std::int64_t>(disp32));
			}
		}
		return std::nullopt;
	}

	/**
	 * Verifies that a 5-byte window at a_siteAddr is `call rel32` targeting a_expectedTarget.
	 */
	[[nodiscard]] inline bool VerifyCallTargetSite(
		std::span<const std::byte> a_siteBytes,
		std::uintptr_t             a_siteAddr,
		std::uintptr_t             a_expectedTarget) noexcept
	{
		return InspectCallTargetSite(a_siteBytes, a_siteAddr, a_expectedTarget).kind == CallSiteMatchKind::kExactTarget;
	}

	/**
	 * Verifies that a 10-byte window at a_siteAddr is `call a_expectedGetNavmeshInfo`
	 * immediately followed by `movzx r14d/r13d, word ptr [rax+0x22]`.
	 */
	[[nodiscard]] inline bool VerifyKnownBfsCallSite(
		std::span<const std::byte> a_siteBytes,
		std::uintptr_t             a_siteAddr,
		std::uintptr_t             a_expectedGetNavmeshInfo) noexcept
	{
		return InspectKnownBfsCallSite(a_siteBytes, a_siteAddr, a_expectedGetNavmeshInfo).kind == CallSiteMatchKind::kExactTarget;
	}

	/**
	 * Clamps a scan span before inter-function `int3` padding (two or more consecutive 0xCC
	 * bytes) so fallback scans never cross into adjacent functions.
	 */
	[[nodiscard]] constexpr std::size_t ClampWindowBeforeInt3Padding(std::span<const std::byte> a_code) noexcept
	{
		if (a_code.size() < 2) {
			return a_code.size();
		}
		for (std::size_t i = 0; i + 1 < a_code.size(); ++i) {
			if (a_code[i] == std::byte{ 0xCC } && a_code[i + 1] == std::byte{ 0xCC }) {
				return i;
			}
		}
		return a_code.size();
	}

	namespace detail
	{
		template <std::size_t WindowSize, class Pred>
		[[nodiscard]] inline std::optional<std::size_t> FindUniqueWindowMatch(
			std::span<const std::byte> a_code,
			Pred&&                     a_match) noexcept
		{
			const std::size_t safeSize = ClampWindowBeforeInt3Padding(a_code);
			if (safeSize < WindowSize) {
				return std::nullopt;
			}

			std::optional<std::size_t> match;
			const std::size_t          limit = safeSize - WindowSize;
			for (std::size_t i = 0; i <= limit; ++i) {
				if (!a_match(i, a_code.subspan(i, WindowSize))) {
					continue;
				}
				if (match.has_value()) {
					return std::nullopt;
				}
				match = i;
			}
			return match;
		}
	}

	struct ChainedScanMatch
	{
		std::size_t    offset{ 0 };
		std::uintptr_t target{ 0 };
	};

	/**
	 * Finds the unique `call a_expectedTarget` instruction inside a bounded window clamped
	 * before inter-function `int3` padding. Returns nullopt if 0 or >1 sites match.
	 */
	[[nodiscard]] inline std::optional<std::size_t> FindUniqueCallTargetSite(
		std::span<const std::byte> a_code,
		std::uintptr_t             a_baseAddr,
		std::uintptr_t             a_expectedTarget) noexcept
	{
		return detail::FindUniqueWindowMatch<5>(
			a_code,
			[a_baseAddr, a_expectedTarget](std::size_t a_i, std::span<const std::byte> a_slice) noexcept {
				return VerifyCallTargetSite(a_slice, a_baseAddr + a_i, a_expectedTarget);
			});
	}

	/**
	 * Finds the unique BFS-loop `call GetNavmeshInfo` site immediately followed by
	 * `movzx r14d/r13d, word ptr [rax+0x22]`. Returns nullopt if 0 or >1 sites match.
	 */
	[[nodiscard]] inline std::optional<std::size_t> FindUniqueBfsGetNavmeshInfoCall(
		std::span<const std::byte> a_code,
		std::uintptr_t             a_baseAddr,
		std::uintptr_t             a_expectedGetNavmeshInfo) noexcept
	{
		return detail::FindUniqueWindowMatch<10>(
			a_code,
			[a_baseAddr, a_expectedGetNavmeshInfo](std::size_t a_i, std::span<const std::byte> a_slice) noexcept {
				return VerifyKnownBfsCallSite(a_slice, a_baseAddr + a_i, a_expectedGetNavmeshInfo);
			});
	}

	/**
	 * Fallback BFS-site finder for unlisted Skyrim builds when an earlier plugin already
	 * chained `call rel32` before `movzx r14d/r13d, word ptr [rax+0x22]`. Requires uniqueness.
	 */
	[[nodiscard]] inline std::optional<ChainedScanMatch> FindUniqueBfsChainedCall(
		std::span<const std::byte> a_code,
		std::uintptr_t             a_baseAddr) noexcept
	{
		const auto idx = detail::FindUniqueWindowMatch<10>(
			a_code,
			[a_baseAddr](std::size_t a_i, std::span<const std::byte> a_slice) noexcept {
				return InspectKnownBfsCallSite(a_slice, a_baseAddr + a_i, 0).kind != CallSiteMatchKind::kMismatch;
			});
		if (!idx.has_value()) {
			return std::nullopt;
		}
		const auto insp = InspectCallTargetSite(a_code.subspan(*idx, 5), a_baseAddr + *idx, 0);
		return ChainedScanMatch{ *idx, insp.target };
	}

	/**
	 * Inspects the 17-byte navmesh collection wrapper thunk prologue + tail `jmp rel32`,
	 * returning exact match, chained hook target, or mismatch if prologue/opcode is unexpected.
	 */
	[[nodiscard]] inline CallSiteInspection InspectWrapperTailJumpSite(
		std::span<const std::byte> a_code,
		std::uintptr_t             a_thunkBase,
		std::uintptr_t             a_expectedCollectFunc) noexcept
	{
		static constexpr std::array<std::byte, 12> kExpectedPrologue{
			std::byte{ 0x4D }, std::byte{ 0x8B }, std::byte{ 0xC1 },  // mov r8, r9
			std::byte{ 0x0F }, std::byte{ 0x28 }, std::byte{ 0xCA },  // movaps xmm1, xmm2
			std::byte{ 0x45 }, std::byte{ 0x33 }, std::byte{ 0xC9 },  // xor r9d, r9d
			std::byte{ 0x48 }, std::byte{ 0x8B }, std::byte{ 0xCA },  // mov rcx, rdx
		};
		if (a_code.size() < 17) {
			return {};
		}
		for (std::size_t i = 0; i < kExpectedPrologue.size(); ++i) {
			if (a_code[i] != kExpectedPrologue[i]) {
				return {};
			}
		}
		if (a_code[12] != std::byte{ 0xE9 }) {
			return {};
		}
		const auto           disp = ReadInt32LE(a_code, 13);
		const std::uintptr_t target = ResolveRel32Target(a_thunkBase + 12, disp);
		return {
			target == a_expectedCollectFunc ? CallSiteMatchKind::kExactTarget : CallSiteMatchKind::kChainedTarget,
			target
		};
	}

	/**
	 * Verifies the 17-byte navmesh collection wrapper thunk prologue + tail `jmp rel32`:
	 *   mov r8, r9; movaps xmm1, xmm2; xor r9d, r9d; mov rcx, rdx; jmp a_expectedCollectFunc
	 */
	[[nodiscard]] inline bool VerifyWrapperTailJumpSite(
		std::span<const std::byte> a_code,
		std::uintptr_t             a_thunkBase,
		std::uintptr_t             a_expectedCollectFunc) noexcept
	{
		return InspectWrapperTailJumpSite(a_code, a_thunkBase, a_expectedCollectFunc).kind == CallSiteMatchKind::kExactTarget;
	}

	/**
	 * Removes invalid entries in-place while preserving relative order via pop_back(),
	 * avoiding allocator growth or heap reallocations on foreign array allocators.
	 */
	template <class Array, class Pred>
	std::uint32_t CompactValidEntries(Array& a_array, Pred&& a_keep)
	{
		const std::uint32_t originalSize = static_cast<std::uint32_t>(a_array.size());
		if (originalSize == 0) {
			return 0;
		}

		std::uint32_t writeIdx = 0;
		for (std::uint32_t readIdx = 0; readIdx < originalSize; ++readIdx) {
			auto& item = a_array[readIdx];
			if (!a_keep(item)) [[unlikely]] {
				continue;
			}
			if (writeIdx != readIdx) [[unlikely]] {
				a_array[writeIdx] = std::move(item);
			}
			++writeIdx;
		}

		if (writeIdx < originalSize) [[unlikely]] {
			while (static_cast<std::uint32_t>(a_array.size()) > writeIdx) {
				a_array.pop_back();
			}
		}

		return originalSize - writeIdx;
	}

	/**
	 * Lock-free 512-bit partitioned Bloom filter fitting in a single 64-byte cache line
	 * (1 atomic 64-bit load per lookup, 1 atomic fetch_or per insert).
	 */
	class AtomicQuarantineBloomFilter
	{
	public:
		static constexpr std::size_t kWordCount = 8;

		static_assert(std::atomic<std::uint64_t>::is_always_lock_free);

		[[nodiscard]] static constexpr std::uint32_t MixFormId(std::uint32_t a_id) noexcept
		{
			a_id ^= a_id >> 16;
			a_id *= 0x7FEB352Du;
			a_id ^= a_id >> 15;
			a_id *= 0x846CA68Bu;
			a_id ^= a_id >> 16;
			return a_id;
		}

		struct BucketMask
		{
			std::size_t   wordIndex{ 0 };
			std::uint64_t mask{ 0 };
		};

		[[nodiscard]] static constexpr BucketMask ComputeMask(std::uint32_t a_formId) noexcept
		{
			const std::uint32_t h = MixFormId(a_formId);
			const std::size_t   word = static_cast<std::size_t>((h >> 16) & 0x7u);
			const std::uint64_t bitA = std::uint64_t{ 1 } << (h & 63u);
			const std::uint64_t bitB = std::uint64_t{ 1 } << ((h >> 8) & 63u);
			return { word, bitA | bitB };
		}

		void Insert(std::uint32_t a_formId) noexcept
		{
			if (a_formId == 0) {
				return;
			}
			const auto bm = ComputeMask(a_formId);
			words_[bm.wordIndex].fetch_or(bm.mask, std::memory_order_release);
		}

		[[nodiscard]] bool MayContain(std::uint32_t a_formId) const noexcept
		{
			if (a_formId == 0) {
				return false;
			}
			const auto bm = ComputeMask(a_formId);
			return (words_[bm.wordIndex].load(std::memory_order_acquire) & bm.mask) == bm.mask;
		}

		template <class Range>
		void RebuildFrom(const Range& a_formIds) noexcept
		{
			std::array<std::uint64_t, kWordCount> next{};
			for (const std::uint32_t formId : a_formIds) {
				if (formId == 0) {
					continue;
				}
				const auto bm = ComputeMask(formId);
				next[bm.wordIndex] |= bm.mask;
			}
			for (std::size_t i = 0; i < kWordCount; ++i) {
				words_[i].store(next[i], std::memory_order_release);
			}
		}

		void Clear() noexcept
		{
			for (auto& w : words_) {
				w.store(0, std::memory_order_release);
			}
		}

	private:
		alignas(64) std::array<std::atomic<std::uint64_t>, kWordCount> words_{};
	};

	/**
	 * Standard-C++23 data-race-free lock-free lookup table combining a 512-bit Bloom fast-reject
	 * with a seqlock-verified sorted inline atomic ID table (capacity 64).
	 * Eliminates mutex contention on the hot path for BOTH valid and quarantined NavMeshes.
	 * External mutex serialization is required for writers calling SyncFrom() / Clear().
	 */
	class LockFreeQuarantineLookup
	{
	public:
		static constexpr std::size_t kInlineCapacity = 64;

		static_assert(std::atomic<std::uint64_t>::is_always_lock_free);
		static_assert(std::atomic<std::uint32_t>::is_always_lock_free);
		static_assert(std::atomic<bool>::is_always_lock_free);

		/**
		 * Rebuilds the lock-free snapshot from an externally synchronized set of quarantined FormIDs.
		 */
		template <class Range>
		void SyncFrom(const Range& a_formIds) noexcept
		{
			std::array<std::uint32_t, kInlineCapacity> sorted{};
			std::size_t                                count = 0;
			bool                                       overflow = false;

			for (const std::uint32_t formId : a_formIds) {
				if (formId == 0) {
					continue;
				}
				if (count < kInlineCapacity) {
					sorted[count++] = formId;
				} else {
					overflow = true;
				}
			}
			std::sort(sorted.begin(), sorted.begin() + static_cast<std::ptrdiff_t>(count));

			// Update Bloom filter before publishing the new seqlock snapshot so readers
			// seeing a newly added ID never miss it in the Bloom fast-reject.
			bloom_.RebuildFrom(a_formIds);

			const std::uint64_t seq = seq_.load(std::memory_order_relaxed);
			seq_.store(seq + 1, std::memory_order_relaxed);
			std::atomic_thread_fence(std::memory_order_release);

			count_.store(static_cast<std::uint32_t>(count), std::memory_order_relaxed);
			overflowed_.store(overflow, std::memory_order_relaxed);
			for (std::size_t i = 0; i < count; ++i) {
				ids_[i].store(sorted[i], std::memory_order_relaxed);
			}

			seq_.store(seq + 2, std::memory_order_release);
			nonEmpty_.store(count > 0 || overflow, std::memory_order_release);
		}

		void Clear() noexcept
		{
			const std::uint64_t seq = seq_.load(std::memory_order_relaxed);
			seq_.store(seq + 1, std::memory_order_relaxed);
			std::atomic_thread_fence(std::memory_order_release);

			count_.store(0, std::memory_order_relaxed);
			overflowed_.store(false, std::memory_order_relaxed);

			seq_.store(seq + 2, std::memory_order_release);
			bloom_.Clear();
			nonEmpty_.store(false, std::memory_order_release);
		}

		[[nodiscard]] bool HasEntries() const noexcept
		{
			return nonEmpty_.load(std::memory_order_acquire);
		}

		/**
		 * Attempts a completely lock-free exact lookup.
		 * Returns true (definitely quarantined), false (definitely not quarantined),
		 * or std::nullopt if >64 IDs overflowed or a concurrent write requires mutex fallback.
		 */
		[[nodiscard]] std::optional<bool> TryContains(std::uint32_t a_formId) const noexcept
		{
			if (a_formId == 0 || !nonEmpty_.load(std::memory_order_acquire)) [[likely]] {
				return false;
			}
			if (!bloom_.MayContain(a_formId)) [[likely]] {
				return false;
			}

			for (int attempt = 0; attempt < 2; ++attempt) {
				const std::uint64_t s1 = seq_.load(std::memory_order_acquire);
				if ((s1 & 1u) != 0) {
					return std::nullopt;
				}

				const std::uint32_t rawCount = count_.load(std::memory_order_relaxed);
				const std::size_t   count = (std::min)(static_cast<std::size_t>(rawCount), kInlineCapacity);
				const bool          overflow = overflowed_.load(std::memory_order_relaxed);

				bool        found = false;
				std::size_t lo = 0;
				std::size_t hi = count;
				while (lo < hi) {
					const std::size_t   mid = lo + ((hi - lo) >> 1);
					const std::uint32_t val = ids_[mid].load(std::memory_order_relaxed);
					if (val < a_formId) {
						lo = mid + 1;
					} else if (val > a_formId) {
						hi = mid;
					} else {
						found = true;
						break;
					}
				}

				std::atomic_thread_fence(std::memory_order_acquire);
				const std::uint64_t s2 = seq_.load(std::memory_order_relaxed);
				if (s1 == s2) {
					if (found) {
						return true;
					}
					return overflow ? std::nullopt : std::optional<bool>{ false };
				}
			}

			return std::nullopt;
		}

	private:
		alignas(64) std::atomic<bool>                          nonEmpty_{ false };
		alignas(64) AtomicQuarantineBloomFilter                bloom_{};
		alignas(64) std::atomic<std::uint64_t>                 seq_{ 0 };
		std::atomic<std::uint32_t>                             count_{ 0 };
		std::atomic<bool>                                      overflowed_{ false };
		std::array<std::atomic<std::uint32_t>, kInlineCapacity> ids_{};
	};

	struct BrokenNavmeshReportDecision
	{
		bool shouldLog{ false };
		bool shouldNotifyHud{ false };
		bool logLimitReachedNow{ false };
	};

	namespace detail
	{
		[[nodiscard]] constexpr bool ContainsId(std::span<const std::uint32_t> a_ids, std::uint32_t a_id) noexcept
		{
			for (const auto existing : a_ids) {
				if (existing == a_id) {
					return true;
				}
			}
			return false;
		}
	}

	/**
	 * Bounded deduplication tracker keeping SKSE logs deduplicated across the entire process
	 * while allowing per-load HUD notifications without flooding on repeat BFS ticks.
	 */
	class ReportedNavmeshTracker
	{
	public:
		static constexpr std::size_t kMaxLoggedIds = 64;
		static constexpr std::size_t kMaxHudNotifications = 16;

		[[nodiscard]] BrokenNavmeshReportDecision RecordDetection(std::uint32_t a_formId) noexcept
		{
			BrokenNavmeshReportDecision decision{};

			if (a_formId == 0) {
				if (!seenZeroLog_) {
					seenZeroLog_ = true;
					decision.shouldLog = true;
				}
				if (!seenZeroHud_) {
					seenZeroHud_ = true;
					if (hudCount_ < kMaxHudNotifications) {
						hudIds_[hudCount_++] = 0;
						decision.shouldNotifyHud = true;
					}
				}
				return decision;
			}

			if (!detail::ContainsId(std::span{ loggedIds_.data(), loggedCount_ }, a_formId)) {
				if (loggedCount_ < kMaxLoggedIds) {
					loggedIds_[loggedCount_] = a_formId;
					loggedResolved_[loggedCount_] = false;
					++loggedCount_;
					decision.shouldLog = true;
				} else if (!logOverflowed_) {
					logOverflowed_ = true;
					decision.shouldLog = true;
					decision.logLimitReachedNow = true;
				}
			}

			if (!detail::ContainsId(std::span{ hudIds_.data(), hudCount_ }, a_formId)) {
				if (hudCount_ < kMaxHudNotifications) {
					hudIds_[hudCount_++] = a_formId;
					decision.shouldNotifyHud = true;
				}
			}

			return decision;
		}

		void ResetHudAlerts() noexcept
		{
			hudIds_.fill(0);
			hudCount_ = 0;
			seenZeroHud_ = false;
		}

		/**
		 * Marks main-thread plugin/cell resolution as completed for a_formId so subsequent
		 * load transitions do not re-emit its initial warning log.
		 */
		void MarkLogResolved(std::uint32_t a_formId) noexcept
		{
			if (a_formId == 0) {
				return;
			}
			for (std::size_t i = 0; i < loggedCount_; ++i) {
				if (loggedIds_[i] == a_formId) {
					loggedResolved_[i] = true;
					return;
				}
			}
		}

		/**
		 * Purges any FormID log slots whose main-thread plugin/cell detail lookup had not
		 * completed before a save/load transition, eliminating cross-generation races.
		 */
		void PurgeUnresolvedLogs() noexcept
		{
			std::size_t writeIdx = 0;
			for (std::size_t i = 0; i < loggedCount_; ++i) {
				if (!loggedResolved_[i]) {
					continue;
				}
				if (writeIdx != i) {
					loggedIds_[writeIdx] = loggedIds_[i];
					loggedResolved_[writeIdx] = true;
				}
				++writeIdx;
			}
			for (std::size_t i = writeIdx; i < loggedCount_; ++i) {
				loggedIds_[i] = 0;
				loggedResolved_[i] = false;
			}
			loggedCount_ = writeIdx;
			if (loggedCount_ < kMaxLoggedIds) {
				logOverflowed_ = false;
			}
		}

		[[nodiscard]] std::size_t LoggedCount() const noexcept { return loggedCount_; }
		[[nodiscard]] std::size_t HudCount() const noexcept { return hudCount_; }
		[[nodiscard]] bool        IsSaturated() const noexcept { return logOverflowed_ && hudCount_ >= kMaxHudNotifications; }

	private:
		std::array<std::uint32_t, kMaxLoggedIds>        loggedIds_{};
		std::array<bool, kMaxLoggedIds>                 loggedResolved_{};
		std::array<std::uint32_t, kMaxHudNotifications> hudIds_{};
		std::size_t                                     loggedCount_{ 0 };
		std::size_t                                     hudCount_{ 0 };
		bool                                            seenZeroLog_{ false };
		bool                                            seenZeroHud_{ false };
		bool                                            logOverflowed_{ false };
	};

	/**
	 * Normalizes a UTF-8 string into a single printable line (stops at NUL, collapses
	 * control characters into single spaces, and trims leading/trailing whitespace).
	 */
	[[nodiscard]] inline std::string SanitizeSingleLine(std::string_view a_text)
	{
		if (const std::size_t nulPos = a_text.find('\0'); nulPos != std::string_view::npos) {
			a_text = a_text.substr(0, nulPos);
		}

		constexpr std::string_view kTrimChars = " \t\r\n";
		const std::size_t          first = a_text.find_first_not_of(kTrimChars);
		if (first == std::string_view::npos) {
			return {};
		}
		a_text.remove_prefix(first);

		const std::size_t last = a_text.find_last_not_of(kTrimChars);
		a_text = a_text.substr(0, last + 1);

		std::string cleaned;
		cleaned.reserve(a_text.size());
		for (const char ch : a_text) {
			const unsigned char uch = static_cast<unsigned char>(ch);
			if (uch < 0x20 || uch == 0x7F) {
				if (!cleaned.empty() && cleaned.back() != ' ') {
					cleaned.push_back(' ');
				}
				continue;
			}
			cleaned.push_back(ch);
		}
		while (!cleaned.empty() && cleaned.back() == ' ') {
			cleaned.pop_back();
		}
		return cleaned;
	}

	/**
	 * Sanitizes a field value for quoted single-line SKSE log attributes (`key="value"`).
	 */
	[[nodiscard]] inline std::string SanitizeLogField(std::string_view a_text)
	{
		std::string cleaned = SanitizeSingleLine(a_text);
		for (char& ch : cleaned) {
			if (ch == '"') {
				ch = '\'';
			}
		}
		return cleaned;
	}

	/**
	 * Shortens a UTF-8 label to fit cleanly inside Skyrim's top-left HUD notification area
	 * while respecting UTF-8 codepoint boundaries, stripping control characters, and trimming
	 * trailing spaces before the ellipsis.
	 */
	[[nodiscard]] inline std::string TruncateForHud(std::string_view a_text, std::size_t a_maxLen)
	{
		if (a_maxLen == 0) {
			return {};
		}

		std::string cleaned = SanitizeSingleLine(a_text);
		if (cleaned.empty()) {
			return {};
		}
		if (cleaned.size() <= a_maxLen) {
			return cleaned;
		}
		if (a_maxLen <= 3) {
			return std::string(a_maxLen, '.');
		}

		std::size_t cut = a_maxLen - 3;
		while (cut > 0 && (static_cast<unsigned char>(cleaned[cut]) & 0xC0) == 0x80) {
			--cut;
		}
		cleaned.resize(cut);
		while (!cleaned.empty() && cleaned.back() == ' ') {
			cleaned.pop_back();
		}
		cleaned.append("...");
		return cleaned;
	}

	/**
	 * Shortens a plugin filename to fit cleanly inside Skyrim's top-left HUD notification area.
	 */
	[[nodiscard]] inline std::string FormatPluginForHud(std::string_view a_pluginName, std::size_t a_maxLen = 32)
	{
		return TruncateForHud(a_pluginName, a_maxLen);
	}

	/**
	 * Builds a concise in-game HUD warning identifying the broken navmesh FormID and plugin.
	 */
	[[nodiscard]] inline std::string FormatHudNotification(std::uint32_t a_formId, std::string_view a_winningPlugin)
	{
		constexpr std::size_t kHudPluginMaxLen = 48;

		if (a_formId == 0) {
			return "NavmeshInfoCrashFix: Intercepted broken NavMesh - see SKSE log";
		}

		const std::string pluginLabel = FormatPluginForHud(a_winningPlugin, kHudPluginMaxLen);
		if (!pluginLabel.empty()) {
			return std::format(
				"NavmeshInfoCrashFix: Broken NavMesh 0x{:08X} ({}) - see SKSE log",
				a_formId,
				pluginLabel);
		}

		return std::format(
			"NavmeshInfoCrashFix: Broken NavMesh 0x{:08X} - see SKSE log",
			a_formId);
	}

	/// Formats cell interior/worldspace + exterior grid metadata for structured SKSE logs.
	[[nodiscard]] inline std::string FormatExteriorLocation(
		bool             a_isExterior,
		bool             a_hasCoords,
		std::int32_t     a_cellX,
		std::int32_t     a_cellY,
		std::string_view a_worldEditorId,
		std::uint32_t    a_worldFormId)
	{
		if (!a_isExterior) {
			return ", interior";
		}

		std::string worldLabel = SanitizeLogField(a_worldEditorId);
		if (worldLabel.empty()) {
			worldLabel = (a_worldFormId != 0) ? std::format("0x{:08X}", a_worldFormId) : "<unknown>";
		}

		if (a_hasCoords) {
			return std::format(", worldspace=\"{}\", coords=({}, {})", worldLabel, a_cellX, a_cellY);
		}

		return std::format(", worldspace=\"{}\"", worldLabel);
	}

	/**
	 * Trivially-destructible per-thread generation-tagged deduplication cache so multi-threaded
	 * AI/pathing workers skip mutex locks and cross-core atomic writes on repeated encounters.
	 */
	struct ThreadLocalReportCache
	{
		static constexpr std::size_t kCapacity = ReportedNavmeshTracker::kMaxLoggedIds;

		std::uint64_t                        generation{ 0 };
		std::array<std::uint32_t, kCapacity> ids{};
		std::uint8_t                         count{ 0 };
		std::uint8_t                         nextSlot{ 0 };
		bool                                 seenZero{ false };

		[[nodiscard]] constexpr bool Contains(std::uint64_t a_generation, std::uint32_t a_formId) const noexcept
		{
			if (generation != a_generation) {
				return false;
			}
			if (a_formId == 0) {
				return seenZero;
			}
			for (std::uint8_t i = 0; i < count; ++i) {
				if (ids[i] == a_formId) {
					return true;
				}
			}
			return false;
		}

		constexpr void Record(std::uint64_t a_generation, std::uint32_t a_formId) noexcept
		{
			if (generation != a_generation) {
				generation = a_generation;
				count = 0;
				nextSlot = 0;
				seenZero = false;
			}
			if (a_formId == 0) {
				seenZero = true;
				return;
			}
			for (std::uint8_t i = 0; i < count; ++i) {
				if (ids[i] == a_formId) {
					return;
				}
			}
			if (count < kCapacity) {
				ids[count++] = a_formId;
			} else {
				ids[nextSlot] = a_formId;
				nextSlot = static_cast<std::uint8_t>((nextSlot + 1) % kCapacity);
			}
		}
	};

	struct StartupScanSettings
	{
		bool enabled{ true };
		bool notifyHud{ true };
		bool repairBrokenPortals{ true };
	};

	namespace ini_detail
	{
		[[nodiscard]] constexpr std::string_view TrimWhitespace(std::string_view a_sv) noexcept
		{
			while (!a_sv.empty() && (a_sv.front() == ' ' || a_sv.front() == '\t' || a_sv.front() == '\r' || a_sv.front() == '\n')) {
				a_sv.remove_prefix(1);
			}
			while (!a_sv.empty() && (a_sv.back() == ' ' || a_sv.back() == '\t' || a_sv.back() == '\r' || a_sv.back() == '\n')) {
				a_sv.remove_suffix(1);
			}
			return a_sv;
		}

		[[nodiscard]] constexpr char ToLowerAscii(char a_ch) noexcept
		{
			return (a_ch >= 'A' && a_ch <= 'Z') ? static_cast<char>(a_ch - 'A' + 'a') : a_ch;
		}

		[[nodiscard]] constexpr bool EqualsIgnoreCaseAscii(std::string_view a_lhs, std::string_view a_rhs) noexcept
		{
			if (a_lhs.size() != a_rhs.size()) {
				return false;
			}
			for (std::size_t i = 0; i < a_lhs.size(); ++i) {
				if (ToLowerAscii(a_lhs[i]) != ToLowerAscii(a_rhs[i])) {
					return false;
				}
			}
			return true;
		}

		[[nodiscard]] constexpr std::string_view StripIniComment(std::string_view a_line) noexcept
		{
			const std::size_t semiPos = a_line.find(';');
			const std::size_t hashPos = a_line.find('#');
			const std::size_t cutPos = (std::min)(semiPos, hashPos);
			return TrimWhitespace(cutPos == std::string_view::npos ? a_line : a_line.substr(0, cutPos));
		}
	}

	/**
	 * Parses common INI boolean literals (`1/0`, `true/false`, `yes/no`, `on/off`, `enabled/disabled`).
	 */
	[[nodiscard]] constexpr std::optional<bool> ParseIniBool(std::string_view a_value) noexcept
	{
		const std::string_view trimmed = ini_detail::TrimWhitespace(a_value);
		if (ini_detail::EqualsIgnoreCaseAscii(trimmed, "1") ||
		    ini_detail::EqualsIgnoreCaseAscii(trimmed, "true") ||
		    ini_detail::EqualsIgnoreCaseAscii(trimmed, "yes") ||
		    ini_detail::EqualsIgnoreCaseAscii(trimmed, "on") ||
		    ini_detail::EqualsIgnoreCaseAscii(trimmed, "enabled")) {
			return true;
		}
		if (ini_detail::EqualsIgnoreCaseAscii(trimmed, "0") ||
		    ini_detail::EqualsIgnoreCaseAscii(trimmed, "false") ||
		    ini_detail::EqualsIgnoreCaseAscii(trimmed, "no") ||
		    ini_detail::EqualsIgnoreCaseAscii(trimmed, "off") ||
		    ini_detail::EqualsIgnoreCaseAscii(trimmed, "disabled")) {
			return false;
		}
		return std::nullopt;
	}

	/**
	 * Parses `[StartupScan]` settings from INI text, preserving defaults (`true`) on missing or invalid values.
	 */
	[[nodiscard]] constexpr StartupScanSettings ParseStartupScanIni(std::string_view a_iniText) noexcept
	{
		if (a_iniText.size() >= 3 &&
		    static_cast<unsigned char>(a_iniText[0]) == 0xEF &&
		    static_cast<unsigned char>(a_iniText[1]) == 0xBB &&
		    static_cast<unsigned char>(a_iniText[2]) == 0xBF) {
			a_iniText.remove_prefix(3);
		}

		StartupScanSettings settings{};
		std::string_view    currentSection;
		std::size_t         pos = 0;

		while (pos <= a_iniText.size()) {
			const std::size_t      lineEnd = a_iniText.find('\n', pos);
			const std::string_view rawLine = (lineEnd == std::string_view::npos) ?
			                                     a_iniText.substr(pos) :
			                                     a_iniText.substr(pos, lineEnd - pos);
			pos = (lineEnd == std::string_view::npos) ? (a_iniText.size() + 1) : (lineEnd + 1);

			const std::string_view line = ini_detail::StripIniComment(rawLine);
			if (line.empty()) {
				continue;
			}
			if (line.front() == '[' && line.back() == ']' && line.size() >= 2) {
				currentSection = ini_detail::TrimWhitespace(line.substr(1, line.size() - 2));
				continue;
			}
			if (!ini_detail::EqualsIgnoreCaseAscii(currentSection, "StartupScan")) {
				continue;
			}
			const std::size_t eqPos = line.find('=');
			if (eqPos == std::string_view::npos) {
				continue;
			}
			const std::string_view key = ini_detail::TrimWhitespace(line.substr(0, eqPos));
			const std::string_view val = ini_detail::TrimWhitespace(line.substr(eqPos + 1));
			if (const auto parsed = ParseIniBool(val)) {
				if (ini_detail::EqualsIgnoreCaseAscii(key, "bEnabled")) {
					settings.enabled = *parsed;
				} else if (ini_detail::EqualsIgnoreCaseAscii(key, "bNotifyHud")) {
					settings.notifyHud = *parsed;
				} else if (ini_detail::EqualsIgnoreCaseAscii(key, "bRepairBrokenPortals")) {
					settings.repairBrokenPortals = *parsed;
				}
			}
		}
		return settings;
	}

	inline constexpr float         kMaxNavmeshCoordinateMagnitude = 1.0e14f;
	inline constexpr std::uint16_t kNoNeighborTriangle = 0xFFFFu;
	inline constexpr std::uint32_t kMaxSaneGridSize = 4096u;

	enum class NavmeshHeaderDefect : std::uint8_t
	{
		kNone = 0,
		kTooFewVertices,
		kNullVertexBuffer,
		kEmptyTriangles,
		kTooManyTriangles,
		kNullTriangleBuffer,
		kMissingMeshGrid,
		kNullMeshGridData
	};

	/**
	 * O(1) runtime header check for hot-path hooks (BFS / Collection / Obstacle), catching
	 * unvalidated or post-load corrupted navmeshes even when StartupScan is disabled.
	 */
	[[nodiscard]] constexpr NavmeshHeaderDefect ValidateNavmeshHeaderFast(
		std::size_t   a_vertexCount,
		bool          a_hasVertexData,
		std::size_t   a_triangleCount,
		bool          a_hasTriangleData,
		std::uint32_t a_gridSize,
		bool          a_hasGridData) noexcept
	{
		if (a_vertexCount < 3) {
			return NavmeshHeaderDefect::kTooFewVertices;
		}
		if (!a_hasVertexData) {
			return NavmeshHeaderDefect::kNullVertexBuffer;
		}
		if (a_triangleCount == 0) {
			return NavmeshHeaderDefect::kEmptyTriangles;
		}
		if (a_triangleCount > kNoNeighborTriangle) {
			return NavmeshHeaderDefect::kTooManyTriangles;
		}
		if (!a_hasTriangleData) {
			return NavmeshHeaderDefect::kNullTriangleBuffer;
		}
		if (a_gridSize == 0) {
			return NavmeshHeaderDefect::kMissingMeshGrid;
		}
		if (!a_hasGridData) {
			return NavmeshHeaderDefect::kNullMeshGridData;
		}
		return NavmeshHeaderDefect::kNone;
	}

	[[nodiscard]] constexpr std::string_view NavmeshHeaderDefectLabel(NavmeshHeaderDefect a_defect) noexcept
	{
		switch (a_defect) {
		case NavmeshHeaderDefect::kNone:
			return "valid";
		case NavmeshHeaderDefect::kTooFewVertices:
			return "fewer than 3 vertices";
		case NavmeshHeaderDefect::kNullVertexBuffer:
			return "null vertex buffer";
		case NavmeshHeaderDefect::kEmptyTriangles:
			return "empty triangle list";
		case NavmeshHeaderDefect::kTooManyTriangles:
			return "triangle count exceeds uint16 limit";
		case NavmeshHeaderDefect::kNullTriangleBuffer:
			return "null triangle buffer";
		case NavmeshHeaderDefect::kMissingMeshGrid:
			return "missing meshGrid";
		case NavmeshHeaderDefect::kNullMeshGridData:
			return "null meshGrid data buffer";
		}
		return "corrupt navmesh header";
	}

	enum class NavmeshDefectKind : std::uint8_t
	{
		kNone = 0,
		kTooFewVertices,
		kEmptyTriangles,
		kTooManyTriangles,
		kInvalidVertexCoordinate,
		kOutOfBoundsVertexIndex,
		kOutOfBoundsEdgeLink,
		kOutOfBoundsNeighborTriangle,
		kOutOfBoundsDoorTriangle,
		kOutOfBoundsClosedDoorTriangle,
		kOutOfBoundsCoverTriangle,
		kMissingMeshGrid,
		kInvalidGridBounds,
		kInvalidGridSectionLength,
		kExcessiveGridSize,
		kMeshGridCellCountMismatch,
		kOutOfBoundsGridTriangle
	};

	struct NavmeshPoint3
	{
		float x{ 0.0f };
		float y{ 0.0f };
		float z{ 0.0f };
	};

	struct NavmeshTriangleData
	{
		std::uint16_t vertices[3]{ 0, 0, 0 };
		std::uint16_t triangles[3]{ kNoNeighborTriangle, kNoNeighborTriangle, kNoNeighborTriangle };
		std::uint16_t triangleFlags{ 0 };
	};

	struct NavmeshGridHeader
	{
		std::uint32_t gridSize{ 0 };
		NavmeshPoint3 boundsMin{};
		NavmeshPoint3 boundsMax{};
		std::size_t   gridCellCount{ 0 };
		float         columnSectionLen{ 0.0f };
		float         rowSectionLen{ 0.0f };
	};

	struct NavmeshValidationResult
	{
		NavmeshDefectKind defect{ NavmeshDefectKind::kNone };
		std::uint32_t     detailIndex{ 0 };
		std::uint32_t     badValue{ 0 };
		std::uint32_t     limit{ 0 };

		[[nodiscard]] constexpr bool IsValid() const noexcept
		{
			return defect == NavmeshDefectKind::kNone;
		}

		/**
		 * Returns the offending source triangle index when `detailIndex` identifies a triangle
		 * inside the navmesh (OOB vertex index, OOB edge link, or OOB neighbor triangle).
		 */
		[[nodiscard]] constexpr std::optional<std::size_t> PreferredTriangleIndex() const noexcept
		{
			switch (defect) {
			case NavmeshDefectKind::kOutOfBoundsVertexIndex:
			case NavmeshDefectKind::kOutOfBoundsEdgeLink:
			case NavmeshDefectKind::kOutOfBoundsNeighborTriangle:
				return static_cast<std::size_t>(detailIndex);
			default:
				return std::nullopt;
			}
		}

		[[nodiscard]] constexpr std::string_view DefectLabel() const noexcept
		{
			switch (defect) {
			case NavmeshDefectKind::kNone:
				return "valid";
			case NavmeshDefectKind::kTooFewVertices:
				return "fewer than 3 vertices";
			case NavmeshDefectKind::kEmptyTriangles:
				return "empty triangle list";
			case NavmeshDefectKind::kTooManyTriangles:
				return "triangle count exceeds uint16 limit";
			case NavmeshDefectKind::kInvalidVertexCoordinate:
				return "non-finite or extreme vertex coordinate";
			case NavmeshDefectKind::kOutOfBoundsVertexIndex:
				return "out-of-bounds triangle vertex index";
			case NavmeshDefectKind::kOutOfBoundsEdgeLink:
				return "out-of-bounds linked edge info index";
			case NavmeshDefectKind::kOutOfBoundsNeighborTriangle:
				return "out-of-bounds neighbor triangle index";
			case NavmeshDefectKind::kOutOfBoundsDoorTriangle:
				return "out-of-bounds door portal triangle index";
			case NavmeshDefectKind::kOutOfBoundsClosedDoorTriangle:
				return "out-of-bounds closed door triangle index";
			case NavmeshDefectKind::kOutOfBoundsCoverTriangle:
				return "out-of-bounds cover triangle index";
			case NavmeshDefectKind::kMissingMeshGrid:
				return "missing meshGrid for non-empty triangles";
			case NavmeshDefectKind::kInvalidGridBounds:
				return "invalid meshGrid bounds";
			case NavmeshDefectKind::kInvalidGridSectionLength:
				return "invalid meshGrid section length";
			case NavmeshDefectKind::kExcessiveGridSize:
				return "excessive meshGrid dimension";
			case NavmeshDefectKind::kMeshGridCellCountMismatch:
				return "meshGrid cell count mismatch";
			case NavmeshDefectKind::kOutOfBoundsGridTriangle:
				return "out-of-bounds meshGrid triangle index";
			}
			return "unknown defect";
		}

		[[nodiscard]] inline std::string FormatReason() const
		{
			const std::string_view label = DefectLabel();
			switch (defect) {
			case NavmeshDefectKind::kNone:
				return "valid";
			case NavmeshDefectKind::kTooFewVertices:
				return std::format("{} (vertices={})", label, badValue);
			case NavmeshDefectKind::kEmptyTriangles:
				return std::string(label);
			case NavmeshDefectKind::kTooManyTriangles:
				return std::format("{} (triangles={}, max={})", label, badValue, limit);
			case NavmeshDefectKind::kInvalidVertexCoordinate:
				return std::format("{} (vertex={})", label, detailIndex);
			case NavmeshDefectKind::kOutOfBoundsVertexIndex:
			case NavmeshDefectKind::kOutOfBoundsEdgeLink:
			case NavmeshDefectKind::kOutOfBoundsNeighborTriangle:
				return std::format("{} (tri={}, index={}, limit={})", label, detailIndex, badValue, limit);
			case NavmeshDefectKind::kOutOfBoundsDoorTriangle:
				return std::format("{} (portal={}, tri={}, triangles={})", label, detailIndex, badValue, limit);
			case NavmeshDefectKind::kOutOfBoundsClosedDoorTriangle:
				return std::format("{} (closedDoor={}, tri={}, triangles={})", label, detailIndex, badValue, limit);
			case NavmeshDefectKind::kOutOfBoundsCoverTriangle:
				return std::format("{} (cover={}, tri={}, triangles={})", label, detailIndex, badValue, limit);
			case NavmeshDefectKind::kMissingMeshGrid:
				return std::format("{} (triangles={})", label, limit);
			case NavmeshDefectKind::kInvalidGridBounds:
			case NavmeshDefectKind::kInvalidGridSectionLength:
				return std::string(label);
			case NavmeshDefectKind::kExcessiveGridSize:
				return std::format("{} (gridSize={}, max={})", label, badValue, limit);
			case NavmeshDefectKind::kMeshGridCellCountMismatch:
				return std::format("{} (cells={}, expected={})", label, badValue, limit);
			case NavmeshDefectKind::kOutOfBoundsGridTriangle:
				return std::format("{} (cell={}, tri={}, triangles={})", label, detailIndex, badValue, limit);
			}
			return std::string(label);
		}
	};

	[[nodiscard]] inline bool IsValidNavmeshPoint(const NavmeshPoint3& a_point) noexcept
	{
		return std::isfinite(a_point.x) && std::isfinite(a_point.y) && std::isfinite(a_point.z) &&
		       std::fabs(a_point.x) <= kMaxNavmeshCoordinateMagnitude &&
		       std::fabs(a_point.y) <= kMaxNavmeshCoordinateMagnitude &&
		       std::fabs(a_point.z) <= kMaxNavmeshCoordinateMagnitude;
	}

	[[nodiscard]] inline bool IsValidGridSectionLength(float a_length) noexcept
	{
		return std::isfinite(a_length) && a_length >= 0.0f && a_length <= kMaxNavmeshCoordinateMagnitude;
	}

	/**
	 * Validates static and structural BSNavmesh invariants established with zero false positives across all
	 * official Skyrim ESM navmeshes (`vertices`, `triangles`, `extraEdgeInfo`, `doorPortals`, and `meshGrid`).
	 */
	template <class GetVertexFn, class GetTriangleFn, class GetDoorTriFn, class ForEachGridCellTriFn>
	[[nodiscard]] inline NavmeshValidationResult ValidateNavmeshStructure(
		std::size_t              a_vertexCount,
		GetVertexFn&&            a_getVertex,
		std::size_t              a_triangleCount,
		GetTriangleFn&&          a_getTriangle,
		std::size_t              a_extraEdgeInfoCount,
		std::size_t              a_doorPortalCount,
		GetDoorTriFn&&           a_getDoorTri,
		const NavmeshGridHeader& a_grid,
		ForEachGridCellTriFn&&   a_forEachGridCellTri) noexcept
	{
		if (a_vertexCount < 3) {
			return { NavmeshDefectKind::kTooFewVertices, 0, static_cast<std::uint32_t>(a_vertexCount), 3 };
		}
		if (a_triangleCount == 0) {
			return { NavmeshDefectKind::kEmptyTriangles, 0, 0, 1 };
		}
		if (a_triangleCount > kNoNeighborTriangle) {
			const auto clampedCount = static_cast<std::uint32_t>(
				(std::min)(a_triangleCount, static_cast<std::size_t>((std::numeric_limits<std::uint32_t>::max)())));
			return { NavmeshDefectKind::kTooManyTriangles, 0, clampedCount, kNoNeighborTriangle };
		}

		for (std::size_t vi = 0; vi < a_vertexCount; ++vi) {
			if (!IsValidNavmeshPoint(a_getVertex(vi))) {
				return { NavmeshDefectKind::kInvalidVertexCoordinate, static_cast<std::uint32_t>(vi), 0, 0 };
			}
		}

		const auto triLimit = static_cast<std::uint32_t>(a_triangleCount);
		const auto vtxLimit = static_cast<std::uint32_t>(a_vertexCount);
		const auto edgeLimit = static_cast<std::uint32_t>(a_extraEdgeInfoCount);

		for (std::size_t ti = 0; ti < a_triangleCount; ++ti) {
			const NavmeshTriangleData tri = a_getTriangle(ti);
			for (std::size_t k = 0; k < 3; ++k) {
				if (tri.vertices[k] >= a_vertexCount) {
					return { NavmeshDefectKind::kOutOfBoundsVertexIndex, static_cast<std::uint32_t>(ti), tri.vertices[k], vtxLimit };
				}
			}
			for (std::size_t e = 0; e < 3; ++e) {
				const std::uint16_t neighbor = tri.triangles[e];
				const bool          isLink = (tri.triangleFlags & static_cast<std::uint16_t>(1u << e)) != 0;
				if (isLink) {
					if (neighbor >= a_extraEdgeInfoCount) {
						return { NavmeshDefectKind::kOutOfBoundsEdgeLink, static_cast<std::uint32_t>(ti), neighbor, edgeLimit };
					}
				} else if (neighbor != kNoNeighborTriangle && neighbor >= a_triangleCount) {
					return { NavmeshDefectKind::kOutOfBoundsNeighborTriangle, static_cast<std::uint32_t>(ti), neighbor, triLimit };
				}
			}
		}

		for (std::size_t di = 0; di < a_doorPortalCount; ++di) {
			const std::uint16_t doorTri = a_getDoorTri(di);
			if (doorTri >= a_triangleCount) {
				return { NavmeshDefectKind::kOutOfBoundsDoorTriangle, static_cast<std::uint32_t>(di), doorTri, triLimit };
			}
		}

		if (a_grid.gridSize == 0) {
			return { NavmeshDefectKind::kMissingMeshGrid, 0, 0, triLimit };
		}
		if (!IsValidNavmeshPoint(a_grid.boundsMin) ||
		    !IsValidNavmeshPoint(a_grid.boundsMax) ||
		    a_grid.boundsMin.x > a_grid.boundsMax.x ||
		    a_grid.boundsMin.y > a_grid.boundsMax.y ||
		    a_grid.boundsMin.z > a_grid.boundsMax.z) {
			return { NavmeshDefectKind::kInvalidGridBounds, 0, 0, 0 };
		}
		if (!IsValidGridSectionLength(a_grid.columnSectionLen) ||
		    !IsValidGridSectionLength(a_grid.rowSectionLen)) {
			return { NavmeshDefectKind::kInvalidGridSectionLength, 0, 0, 0 };
		}
		if (a_grid.gridSize > kMaxSaneGridSize) {
			return { NavmeshDefectKind::kExcessiveGridSize, 0, a_grid.gridSize, kMaxSaneGridSize };
		}
		const std::size_t expectedCells =
			static_cast<std::size_t>(a_grid.gridSize) * static_cast<std::size_t>(a_grid.gridSize);
		if (a_grid.gridCellCount != expectedCells) {
			return {
				NavmeshDefectKind::kMeshGridCellCountMismatch,
				0,
				static_cast<std::uint32_t>(a_grid.gridCellCount),
				static_cast<std::uint32_t>(expectedCells)
			};
		}

		for (std::size_t ci = 0; ci < expectedCells; ++ci) {
			std::uint32_t badTri = 0;
			bool          ok = true;
			a_forEachGridCellTri(ci, [&](std::uint16_t a_triIdx) noexcept {
				if (ok && a_triIdx >= a_triangleCount) {
					ok = false;
					badTri = a_triIdx;
				}
			});
			if (!ok) {
				return { NavmeshDefectKind::kOutOfBoundsGridTriangle, static_cast<std::uint32_t>(ci), badTri, triLimit };
			}
		}

		return {};
	}

	/**
	 * Extended structural validator that also verifies `closedDoors` and `coverTriangles` triangle indices.
	 */
	template <
		class GetVertexFn,
		class GetTriangleFn,
		class GetDoorTriFn,
		class GetClosedDoorTriFn,
		class GetCoverTriFn,
		class ForEachGridCellTriFn>
	[[nodiscard]] inline NavmeshValidationResult ValidateNavmeshStructureFull(
		std::size_t              a_vertexCount,
		GetVertexFn&&            a_getVertex,
		std::size_t              a_triangleCount,
		GetTriangleFn&&          a_getTriangle,
		std::size_t              a_extraEdgeInfoCount,
		std::size_t              a_doorPortalCount,
		GetDoorTriFn&&           a_getDoorTri,
		std::size_t              a_closedDoorCount,
		GetClosedDoorTriFn&&     a_getClosedDoorTri,
		std::size_t              a_coverTriangleCount,
		GetCoverTriFn&&          a_getCoverTri,
		const NavmeshGridHeader& a_grid,
		ForEachGridCellTriFn&&   a_forEachGridCellTri) noexcept
	{
		const auto baseRes = ValidateNavmeshStructure(
			a_vertexCount,
			std::forward<GetVertexFn>(a_getVertex),
			a_triangleCount,
			std::forward<GetTriangleFn>(a_getTriangle),
			a_extraEdgeInfoCount,
			a_doorPortalCount,
			std::forward<GetDoorTriFn>(a_getDoorTri),
			a_grid,
			std::forward<ForEachGridCellTriFn>(a_forEachGridCellTri));
		if (!baseRes.IsValid()) {
			return baseRes;
		}

		const auto triLimit = static_cast<std::uint32_t>(a_triangleCount);
		for (std::size_t i = 0; i < a_closedDoorCount; ++i) {
			const std::uint16_t triIdx = a_getClosedDoorTri(i);
			if (triIdx >= a_triangleCount) {
				return { NavmeshDefectKind::kOutOfBoundsClosedDoorTriangle, static_cast<std::uint32_t>(i), triIdx, triLimit };
			}
		}

		for (std::size_t i = 0; i < a_coverTriangleCount; ++i) {
			const std::uint16_t triIdx = a_getCoverTri(i);
			if (triIdx >= a_triangleCount) {
				return { NavmeshDefectKind::kOutOfBoundsCoverTriangle, static_cast<std::uint32_t>(i), triIdx, triLimit };
			}
		}

		return {};
	}

	struct NavmeshEdgePortalEntry
	{
		std::uint32_t type{ 0 };
		std::uint32_t otherMeshId{ 0 };
		std::uint16_t targetTriangle{ 0 };

		[[nodiscard]] constexpr bool IsCrossMeshPortal() const noexcept
		{
			// EDGE_EXTRA_INFO_TYPE::kPortal (0) or kEnableDisablePortal (3)
			return type == 0u || type == 3u;
		}
	};

	struct RepairedPortalEdge
	{
		std::uint32_t triangleIndex{ 0 };
		std::uint8_t  edgeIndex{ 0 };
		std::uint16_t extraInfoIndex{ 0 };
		std::uint32_t targetMeshId{ 0 };
		std::uint16_t targetTriangle{ 0 };
	};

	/**
	 * Surgically disconnects triangle edges whose cross-mesh portal link is classified as broken
	 * (e.g. out-of-bounds target triangle or deleted/quarantined target NavMesh), preserving the
	 * rest of the source NavMesh intact instead of quarantining the whole cell.
	 */
	template <class GetTriangleFn, class GetExtraEdgeFn, class ClassifyPortalFn, class ClearEdgeLinkFn, class OnRepairedFn>
	[[nodiscard]] inline std::size_t SanitizeNavmeshPortalEdges(
		std::size_t        a_triangleCount,
		GetTriangleFn&&    a_getTriangle,
		std::size_t        a_extraEdgeInfoCount,
		GetExtraEdgeFn&&   a_getExtraEdge,
		ClassifyPortalFn&& a_classifyPortal,
		ClearEdgeLinkFn&&  a_clearEdgeLink,
		OnRepairedFn&&     a_onRepaired)
	{
		std::size_t repairedCount = 0;
		for (std::size_t ti = 0; ti < a_triangleCount; ++ti) {
			const NavmeshTriangleData tri = a_getTriangle(ti);
			for (std::uint8_t e = 0; e < 3; ++e) {
				if ((tri.triangleFlags & static_cast<std::uint16_t>(1u << e)) == 0) {
					continue;
				}
				const std::uint16_t extraIdx = tri.triangles[e];
				if (extraIdx >= a_extraEdgeInfoCount) {
					continue;
				}
				const NavmeshEdgePortalEntry entry = a_getExtraEdge(extraIdx);
				if (!entry.IsCrossMeshPortal()) {
					continue;
				}
				const std::string_view reason = a_classifyPortal(entry.otherMeshId, entry.targetTriangle);
				if (reason.empty()) {
					continue;
				}
				a_clearEdgeLink(ti, e);
				a_onRepaired(
					RepairedPortalEdge{
						static_cast<std::uint32_t>(ti),
						e,
						extraIdx,
						entry.otherMeshId,
						entry.targetTriangle
					},
					reason);
				++repairedCount;
			}
		}
		return repairedCount;
	}

	/**
	 * Convenience span-based snapshot wrapper around ValidateNavmeshStructure for offline testing.
	 */
	[[nodiscard]] inline NavmeshValidationResult ValidateNavmeshSnapshot(
		std::span<const NavmeshPoint3>                  a_vertices,
		std::span<const NavmeshTriangleData>            a_triangles,
		std::size_t                                     a_extraEdgeInfoCount,
		std::span<const std::uint16_t>                  a_doorPortalTriangles,
		const NavmeshGridHeader&                        a_grid,
		std::span<const std::span<const std::uint16_t>> a_gridCells) noexcept
	{
		return ValidateNavmeshStructure(
			a_vertices.size(),
			[a_vertices](std::size_t a_i) noexcept { return a_vertices[a_i]; },
			a_triangles.size(),
			[a_triangles](std::size_t a_i) noexcept { return a_triangles[a_i]; },
			a_extraEdgeInfoCount,
			a_doorPortalTriangles.size(),
			[a_doorPortalTriangles](std::size_t a_i) noexcept { return a_doorPortalTriangles[a_i]; },
			a_grid,
			[a_gridCells](std::size_t a_cellIndex, auto&& a_visit) noexcept {
				if (a_cellIndex >= a_gridCells.size()) {
					return;
				}
				for (const std::uint16_t triIdx : a_gridCells[a_cellIndex]) {
					a_visit(triIdx);
				}
			});
	}

	/**
	 * Inspects a leaf function entry (such as BSPathingLocation constructors) for an exact expected prologue
	 * or an already-installed 5-byte `E9 rel32`, 14-byte `FF 25 00 00 00 00` direct relay, or
	 * 6-byte `FF 25 <non-zero disp32>` RIP-relative indirect relay (Detours/SafetyHook).
	 * Intentionally rejects 2-byte `EB rel8` hotpatch jumps because overwriting bytes +2..+4 with a
	 * 5-byte `E9` would corrupt the return point of a 2-byte hotpatch trampoline.
	 */
	[[nodiscard]] inline CallSiteInspection InspectLeafFunctionEntry(
		std::span<const std::byte> a_code,
		std::uintptr_t             a_entryAddr,
		std::span<const std::byte> a_expectedPrologue) noexcept
	{
		if (a_code.size() >= a_expectedPrologue.size() &&
		    std::equal(a_expectedPrologue.begin(), a_expectedPrologue.end(), a_code.begin())) {
			return { CallSiteMatchKind::kExactTarget, a_entryAddr };
		}
		if (a_code.size() >= 5 && a_code[0] == std::byte{ 0xE9 }) {
			return {
				CallSiteMatchKind::kChainedTarget,
				ResolveRel32Target(a_entryAddr, ReadInt32LE(a_code, 1))
			};
		}
		if (a_code.size() >= 14 &&
		    a_code[0] == std::byte{ 0xFF } && a_code[1] == std::byte{ 0x25 } &&
		    a_code[2] == std::byte{ 0x00 } && a_code[3] == std::byte{ 0x00 } &&
		    a_code[4] == std::byte{ 0x00 } && a_code[5] == std::byte{ 0x00 }) {
			if (const auto target = TryResolveDirectRelayTarget(a_code, a_entryAddr)) {
				return { CallSiteMatchKind::kChainedTarget, *target };
			}
		}
		if (const auto slotAddr = TryResolveRipIndirectSlot(a_code, a_entryAddr)) {
			return { CallSiteMatchKind::kChainedIndirectSlot, *slotAddr };
		}
		return {};
	}

	/**
	 * Formats a user-facing HUD toast with winning plugin and optional concise defect reason.
	 */
	[[nodiscard]] inline std::string FormatHudNotificationWithReason(
		std::uint32_t    a_formId,
		std::string_view a_winningPlugin,
		std::string_view a_reason)
	{
		constexpr std::size_t kHudPluginMaxLen = 40;
		constexpr std::size_t kHudReasonMaxLen = 36;

		if (a_formId == 0) {
			return "NavmeshInfoCrashFix: Intercepted broken NavMesh - see SKSE log";
		}

		const std::string pluginLabel = FormatPluginForHud(a_winningPlugin, kHudPluginMaxLen);
		const std::string reasonLabel = TruncateForHud(a_reason, kHudReasonMaxLen);

		if (!pluginLabel.empty() && !reasonLabel.empty()) {
			return std::format(
				"NavmeshInfoCrashFix: Broken NavMesh 0x{:08X} ({}, {}) - see SKSE log",
				a_formId,
				pluginLabel,
				reasonLabel);
		}
		if (!pluginLabel.empty()) {
			return FormatHudNotification(a_formId, a_winningPlugin);
		}
		if (!reasonLabel.empty()) {
			return std::format(
				"NavmeshInfoCrashFix: Broken NavMesh 0x{:08X} ({}) - see SKSE log",
				a_formId,
				reasonLabel);
		}
		return FormatHudNotification(a_formId, a_winningPlugin);
	}

	/// Formats a concise HUD summary alert for the optional kDataLoaded proactive startup scan.
	[[nodiscard]] inline std::string FormatStartupScanHudSummary(
		std::size_t a_brokenCount,
		std::size_t a_repairedPortals = 0)
	{
		if (a_brokenCount == 0 && a_repairedPortals == 0) {
			return {};
		}
		if (a_brokenCount > 0 && a_repairedPortals > 0) {
			return std::format(
				"NavmeshInfoCrashFix: Startup scan safeguarded {} broken {} and {} portal {} - see SKSE log",
				a_brokenCount,
				a_brokenCount == 1 ? "NavMesh" : "NavMeshes",
				a_repairedPortals,
				a_repairedPortals == 1 ? "link" : "links");
		}
		if (a_brokenCount > 0) {
			if (a_brokenCount == 1) {
				return "NavmeshInfoCrashFix: Startup scan safeguarded 1 broken NavMesh - see SKSE log";
			}
			return std::format(
				"NavmeshInfoCrashFix: Startup scan safeguarded {} broken NavMeshes - see SKSE log",
				a_brokenCount);
		}
		if (a_repairedPortals == 1) {
			return "NavmeshInfoCrashFix: Startup scan repaired 1 broken NavMesh portal link - see SKSE log";
		}
		return std::format(
			"NavmeshInfoCrashFix: Startup scan repaired {} broken NavMesh portal links - see SKSE log",
			a_repairedPortals);
	}
}
