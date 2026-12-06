#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <format>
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
		kChainedTarget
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
						++hudCount_;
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
				if (cleaned.empty() || cleaned.back() != ' ') {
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
	 * Shortens a plugin filename to fit cleanly inside Skyrim's top-left HUD notification area
	 * while respecting UTF-8 codepoint boundaries and stripping control characters.
	 */
	[[nodiscard]] inline std::string FormatPluginForHud(std::string_view a_pluginName, std::size_t a_maxLen = 32)
	{
		if (a_maxLen == 0) {
			return {};
		}

		std::string cleaned = SanitizeSingleLine(a_pluginName);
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
	 * Builds a concise in-game HUD warning identifying the broken navmesh FormID and plugin.
	 */
	[[nodiscard]] inline std::string FormatHudNotification(std::uint32_t a_formId, std::string_view a_winningPlugin)
	{
		constexpr std::size_t kHudPluginMaxLen = 48;

		if (a_formId == 0) {
			return "NavmeshInfoCrashFix: Defektes NavMesh abgefangen - siehe SKSE-Log";
		}

		const std::string pluginLabel = FormatPluginForHud(a_winningPlugin, kHudPluginMaxLen);
		if (!pluginLabel.empty()) {
			return std::format(
				"NavmeshInfoCrashFix: Defektes NavMesh 0x{:08X} ({}) - siehe SKSE-Log",
				a_formId,
				pluginLabel);
		}

		return std::format(
			"NavmeshInfoCrashFix: Defektes NavMesh 0x{:08X} - siehe SKSE-Log",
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
}
