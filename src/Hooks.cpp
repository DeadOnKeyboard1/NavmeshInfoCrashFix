#include "Hooks.h"

#include "NavmeshGuardLogic.h"

#include <REX/W32/KERNEL32.h>

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

namespace NavmeshInfoCrashFix::Hooks
{
	namespace
	{
		struct ObstacleNavMeshRef
		{
			RE::NavMesh* ptr{ nullptr };

			ObstacleNavMeshRef() noexcept = default;
			ObstacleNavMeshRef(const ObstacleNavMeshRef&) = delete;
			ObstacleNavMeshRef& operator=(const ObstacleNavMeshRef&) = delete;

			ObstacleNavMeshRef(ObstacleNavMeshRef&& a_rhs) noexcept :
				ptr(std::exchange(a_rhs.ptr, nullptr))
			{}

			ObstacleNavMeshRef& operator=(ObstacleNavMeshRef&& a_rhs) noexcept
			{
				if (this != std::addressof(a_rhs)) {
					Release();
					ptr = std::exchange(a_rhs.ptr, nullptr);
				}
				return *this;
			}

			~ObstacleNavMeshRef()
			{
				Release();
			}

			void Release() noexcept
			{
				if (ptr) {
					RE::NavMesh* dead = std::exchange(ptr, nullptr);
					if (dead->DecRef() == 0) {
						// Disambiguate BaseFormComponent vs BSIntrusiveRefCounted operator delete:
						// virtual ~TESForm() runs full ~NavMesh() scalar deleting destructor on Skyrim's heap.
						delete static_cast<RE::TESForm*>(dead);
					}
				}
			}
		};

		// Verify critical cross-runtime binary layout invariants relied upon by hooks and reporting.
		static_assert(sizeof(RE::BSNavmeshInfo) == 0x48);
		static_assert(offsetof(RE::BSNavmeshInfo, adjacentMeshCount) == 0x22);
		static_assert(sizeof(RE::BSNavmesh) == 0x118);
		static_assert(offsetof(RE::BSNavmesh, unk110) == 0x110);
		static_assert(sizeof(RE::NavMesh) == 0x140);
		static_assert(sizeof(RE::TESForm) == 0x20);
		static_assert(sizeof(RE::TESChildCell) == 0x08);
		static_assert(std::is_base_of_v<RE::BSNavmesh, RE::NavMesh>);
		static_assert(sizeof(ObstacleNavMeshRef) == sizeof(void*));
		static_assert(alignof(ObstacleNavMeshRef) == alignof(void*));
		static_assert(sizeof(RE::BSScrapArray<ObstacleNavMeshRef>) == 0x20);
		static_assert(sizeof(RE::BSTArray<RE::BSTSmartPointer<RE::BSNavmesh>>) == 0x18);
		static_assert(offsetof(RE::TESForm, formID) == 0x14);
		static_assert(offsetof(RE::TESFile, fileName) == 0x58);
		static_assert(offsetof(RE::EXTERIOR_DATA, cellX) == 0x00);
		static_assert(offsetof(RE::EXTERIOR_DATA, cellY) == 0x04);
		static_assert(offsetof(RE::TESObjectCELL::RUNTIME_DATA, worldSpace) == 0xC0);
		static_assert(offsetof(RE::UI, menuMap) == 0x128);
		static_assert(offsetof(RE::UI, numPausesGame) == 0x160);

		// Read-only zeroed fallback returned to the BFS loop when a navmesh has null navmeshInfo.
		// adjacentMeshCount (+0x22) == 0 causes the engine's own loop guard to skip cleanly.
		alignas(RE::BSNavmeshInfo) constinit std::array<std::byte, sizeof(RE::BSNavmeshInfo)> kEmptyNavmeshInfoStorage{};

		using GetNavmeshInfoFn = RE::BSNavmeshInfo*(RE::BSNavmesh*);
		using CollectScrapFn = bool(const RE::NiPoint3*, float, RE::BSScrapArray<RE::BSTSmartPointer<RE::BSNavmesh>>*, bool);
		using CollectArrayFn = bool(const RE::NiPoint3*, float, RE::BSTArray<RE::BSTSmartPointer<RE::BSNavmesh>>*, bool);
		using CollectObstacleFn = bool(const void*, RE::BSScrapArray<ObstacleNavMeshRef>*);

		std::atomic<GetNavmeshInfoFn*>                 g_getNavmeshInfo{ nullptr };
		std::atomic<GetNavmeshInfoFn*>                 g_scrapBfsOrig{ nullptr };
		std::atomic<GetNavmeshInfoFn*>                 g_arrayBfsOrig{ nullptr };
		std::atomic<CollectScrapFn*>                   g_collectScrapOrig{ nullptr };
		std::atomic<CollectArrayFn*>                   g_collectArrayOrig{ nullptr };
		std::array<std::atomic<CollectObstacleFn*>, 4> g_collectObstacleOrigs{};

		// Isolate read-mostly hot flags onto dedicated cache lines to eliminate false sharing across worker threads.
		alignas(64) std::atomic<std::uint64_t> g_sessionGeneration{ 1 };
		alignas(64) std::atomic<bool>          g_hasPendingHud{ false };
		alignas(64) std::atomic<bool>          g_uiSinkRegistered{ false };
		alignas(64) std::atomic<bool>          g_reportingSaturated{ false };
		std::atomic<bool>                      g_hooksInstalled{ false };

		static_assert(std::is_trivially_destructible_v<NavmeshGuard::ThreadLocalReportCache>);
		static_assert(std::atomic<std::uint64_t>::is_always_lock_free);
		static_assert(std::atomic<bool>::is_always_lock_free);
		static_assert(std::atomic<void*>::is_always_lock_free);

		struct SharedState
		{
			std::mutex                           reportMutex;
			NavmeshGuard::ReportedNavmeshTracker reportedTracker;

			std::mutex               hudMutex;
			std::vector<std::string> pendingHudMessages;
		};

		// Intentionally leaked on exit so BSWin32TaskletManager worker threads never touch
		// destroyed mutexes or vectors during CRT static teardown.
		[[nodiscard]] inline SharedState& State() noexcept
		{
			static auto* instance = new SharedState{};
			return *instance;
		}

		[[nodiscard]] inline RE::BSNavmeshInfo* EmptyNavmeshInfo() noexcept
		{
			return reinterpret_cast<RE::BSNavmeshInfo*>(kEmptyNavmeshInfoStorage.data());
		}

		[[nodiscard]] inline RE::BSNavmeshInfo* QueryNavmeshInfoRaw(RE::BSNavmesh* a_navmesh) noexcept
		{
			if (!a_navmesh) [[unlikely]] {
				return nullptr;
			}
			if (const auto fn = g_getNavmeshInfo.load(std::memory_order_relaxed)) [[likely]] {
				return fn(a_navmesh);
			}
			return nullptr;
		}

		[[nodiscard]] inline bool CanShowHudNow(RE::UI* a_ui) noexcept
		{
			return a_ui &&
			       g_uiSinkRegistered.load(std::memory_order_acquire) &&
			       !a_ui->GameIsPaused() &&
			       !a_ui->IsMenuOpen(RE::MainMenu::MENU_NAME) &&
			       !a_ui->IsMenuOpen(RE::LoadingMenu::MENU_NAME) &&
			       a_ui->GetMenu(RE::HUDMenu::MENU_NAME) != nullptr;
		}

		void DispatchHudMessagesToEngine(const std::vector<std::string>& a_messages)
		{
			for (const auto& msg : a_messages) {
				if (!msg.empty()) {
					RE::SendHUDMessage::ShowHUDMessage(msg.c_str(), nullptr, false);
				}
			}
		}

		void ResetReportingForLoadTransition() noexcept
		{
			try {
				auto&            state = State();
				std::scoped_lock lock{ state.reportMutex, state.hudMutex };
				g_sessionGeneration.fetch_add(1, std::memory_order_acq_rel);
				state.reportedTracker.PurgeUnresolvedLogs();
				state.reportedTracker.ResetHudAlerts();
				state.pendingHudMessages.clear();
				g_reportingSaturated.store(false, std::memory_order_release);
				g_hasPendingHud.store(false, std::memory_order_release);
			} catch (...) {
			}
		}

		void FlushPendingHudNotifications(std::uint64_t a_expectedGeneration)
		{
			if (a_expectedGeneration != g_sessionGeneration.load(std::memory_order_acquire)) {
				return;
			}

			auto* ui = RE::UI::GetSingleton();
			if (!CanShowHudNow(ui)) {
				return;
			}

			auto&                    state = State();
			std::vector<std::string> toShow;
			{
				std::scoped_lock lock{ state.hudMutex };
				if (a_expectedGeneration != g_sessionGeneration.load(std::memory_order_acquire) ||
				    state.pendingHudMessages.empty()) {
					g_hasPendingHud.store(!state.pendingHudMessages.empty(), std::memory_order_release);
					return;
				}
				toShow.swap(state.pendingHudMessages);
				g_hasPendingHud.store(false, std::memory_order_release);
			}

			DispatchHudMessagesToEngine(toShow);
		}

		void EnqueueOrShowHudNotification(std::string a_message, std::uint64_t a_generation)
		{
			if (a_message.empty() || a_generation != g_sessionGeneration.load(std::memory_order_acquire)) {
				return;
			}

			auto& state = State();
			{
				std::scoped_lock lock{ state.hudMutex };
				if (a_generation != g_sessionGeneration.load(std::memory_order_acquire)) {
					return;
				}
				if (state.pendingHudMessages.size() >= NavmeshGuard::ReportedNavmeshTracker::kMaxHudNotifications) {
					return;
				}
				// Always queue first so FlushPendingHudNotifications preserves strict FIFO display order.
				state.pendingHudMessages.push_back(std::move(a_message));
				g_hasPendingHud.store(true, std::memory_order_release);
			}

			FlushPendingHudNotifications(a_generation);
		}

		class MenuOpenCloseSink final : public RE::BSTEventSink<RE::MenuOpenCloseEvent>
		{
		public:
			[[nodiscard]] static MenuOpenCloseSink& GetSingleton() noexcept
			{
				// Intentionally leaked on exit so UI shutdown never calls a destroyed event sink.
				static auto* instance = new MenuOpenCloseSink{};
				return *instance;
			}

			RE::BSEventNotifyControl ProcessEvent(
				const RE::MenuOpenCloseEvent* a_event,
				RE::BSTEventSource<RE::MenuOpenCloseEvent>*) override
			{
				if (!a_event) {
					return RE::BSEventNotifyControl::kContinue;
				}

				if (a_event->opening && a_event->menuName == RE::MainMenu::MENU_NAME) {
					ResetReportingForLoadTransition();
				} else if (
					g_hasPendingHud.load(std::memory_order_acquire) &&
					(!a_event->opening || a_event->menuName == RE::HUDMenu::MENU_NAME)) {
					// Defer one frame so UIManager finishes updating menuStack/pause counters before flushing.
					const std::uint64_t gen = g_sessionGeneration.load(std::memory_order_acquire);
					if (const auto* tasks = SKSE::GetTaskInterface()) {
						tasks->AddTask([gen]() {
							FlushPendingHudNotifications(gen);
						});
					} else {
						FlushPendingHudNotifications(gen);
					}
				}

				return RE::BSEventNotifyControl::kContinue;
			}
		};

		__declspec(noinline) void ResolveAndNotifyOnMainThread(
			std::uint32_t a_formId,
			bool          a_resolveLog,
			bool          a_notifyHud,
			std::uint64_t a_generation)
		{
			auto&      state = State();
			const bool sameGeneration = (a_generation == g_sessionGeneration.load(std::memory_order_acquire));
			if (!sameGeneration) {
				if (a_resolveLog) {
					// ResetReportingForLoadTransition() already purged unresolved slots atomically;
					// avoid mutating new-generation state from a stale task.
					SKSE::log::warn(
						"NavmeshInfoCrashFix: deferred main-thread detail lookup for broken NavMesh 0x{:08X} due to load/menu transition (will retry full logging on next encounter).",
						a_formId);
				}
				return;
			}

			std::string winningPlugin;

			if (a_formId != 0) {
				if (const auto* form = RE::TESForm::LookupByID(a_formId)) {
					if (const auto* lastFile = form->GetFile(-1)) {
						winningPlugin.assign(lastFile->GetFilename());
					}

					if (a_resolveLog) {
						std::string   originPlugin;
						std::uint32_t cellId = 0;
						std::string   cellName;
						std::string   cellEditorId;
						bool          isExterior = false;
						bool          hasCoords = false;
						std::int32_t  cellX = 0;
						std::int32_t  cellY = 0;
						std::string   worldEditorId;
						std::uint32_t worldFormId = 0;

						if (const auto* originFile = form->GetFile(0)) {
							originPlugin.assign(originFile->GetFilename());
						}

						if (const auto* navMesh = form->As<RE::NavMesh>()) {
							// Base TESChildCell is non-const for GetSaveParentCell() in CommonLibSSE-NG; function only reads parentCell.
							if (const auto* cell = static_cast<RE::TESChildCell*>(const_cast<RE::NavMesh*>(navMesh))->GetSaveParentCell()) {
								cellId = cell->GetFormID();
								if (const char* namePtr = cell->GetName(); namePtr && namePtr[0] != '\0') {
									cellName = NavmeshGuard::SanitizeLogField(namePtr);
								}
								if (const char* edidPtr = cell->GetFormEditorID(); edidPtr && edidPtr[0] != '\0') {
									cellEditorId = NavmeshGuard::SanitizeLogField(edidPtr);
								}
								isExterior = cell->IsExteriorCell();
								if (isExterior) {
									if (const auto* coords = const_cast<RE::TESObjectCELL*>(cell)->GetCoordinates()) {
										hasCoords = true;
										cellX = coords->cellX;
										cellY = coords->cellY;
									}
									if (const auto* world = cell->GetRuntimeData().worldSpace) {
										worldFormId = world->GetFormID();
										if (const char* worldEdid = world->GetFormEditorID(); worldEdid && worldEdid[0] != '\0') {
											worldEditorId = worldEdid;
										}
									}
								}
							}
						}

						const std::string safeWinning = NavmeshGuard::SanitizeLogField(winningPlugin);
						const std::string safeOrigin = NavmeshGuard::SanitizeLogField(originPlugin);
						const std::string pluginInfo = (safeWinning == safeOrigin) ?
						                                   std::format("plugin=\"{}\"", safeWinning.empty() ? "<unknown>" : safeWinning) :
						                                   std::format(
															   "winningOverride=\"{}\", originPlugin=\"{}\"",
															   safeWinning.empty() ? "<unknown>" : safeWinning,
															   safeOrigin.empty() ? "<unknown>" : safeOrigin);

						const std::uint32_t localFormId = form->GetLocalFormID();
						const std::string   localIdInfo = (localFormId != a_formId) ?
						                                      std::format(", localFormID=0x{:X}", localFormId) :
						                                      std::string{};

						if (cellId != 0) {
							const std::string exteriorInfo = NavmeshGuard::FormatExteriorLocation(
								isExterior,
								hasCoords,
								cellX,
								cellY,
								worldEditorId,
								worldFormId);
							SKSE::log::warn(
								"NavmeshInfoCrashFix: broken NavMesh 0x{:08X} details ({}, cell=0x{:08X}, cellName=\"{}\", cellEditorID=\"{}\"{}{}, deleted={}).",
								a_formId,
								pluginInfo,
								cellId,
								cellName.empty() ? "<unnamed>" : cellName,
								cellEditorId.empty() ? "<none>" : cellEditorId,
								exteriorInfo,
								localIdInfo,
								form->IsDeleted() ? "true" : "false");
						} else {
							SKSE::log::warn(
								"NavmeshInfoCrashFix: broken NavMesh 0x{:08X} details ({}{}, formType={}, deleted={}).",
								a_formId,
								pluginInfo,
								localIdInfo,
								static_cast<std::uint32_t>(form->GetFormType()),
								form->IsDeleted() ? "true" : "false");
						}
					}
				} else if (a_resolveLog) {
					SKSE::log::warn(
						"NavmeshInfoCrashFix: broken NavMesh 0x{:08X} could not be resolved in TESForm lookup table (transient or unloaded form).",
						a_formId);
				}

				if (a_resolveLog) {
					std::scoped_lock lock{ state.reportMutex };
					state.reportedTracker.MarkLogResolved(a_formId);
				}
			}

			if (a_notifyHud) {
				EnqueueOrShowHudNotification(NavmeshGuard::FormatHudNotification(a_formId, winningPlugin), a_generation);
			}
		}

		__declspec(noinline) void ReportBrokenNavmesh(RE::BSNavmesh* a_navmesh, std::string_view a_source) noexcept
		{
			try {
				if (g_reportingSaturated.load(std::memory_order_relaxed)) [[unlikely]] {
					return;
				}

				const std::uint32_t formId = a_navmesh ? a_navmesh->QNavmeshID() : 0;
				const std::uint64_t currentGen = g_sessionGeneration.load(std::memory_order_acquire);

				// Per-thread lock-free generation cache eliminates cross-core mutex contention and
				// false sharing even when multiple distinct broken navmeshes occur across AI workers.
				thread_local NavmeshGuard::ThreadLocalReportCache tlsCache{};
				if (tlsCache.Contains(currentGen, formId)) [[likely]] {
					return;
				}

				auto&                                     state = State();
				NavmeshGuard::BrokenNavmeshReportDecision decision{};
				std::uint64_t                             generationInsideLock = 0;
				{
					std::scoped_lock lock{ state.reportMutex };
					decision = state.reportedTracker.RecordDetection(formId);
					generationInsideLock = g_sessionGeneration.load(std::memory_order_acquire);
					g_reportingSaturated.store(state.reportedTracker.IsSaturated(), std::memory_order_release);
				}
				tlsCache.Record(generationInsideLock, formId);

				if (!decision.shouldLog && !decision.shouldNotifyHud) {
					return;
				}

				if (decision.logLimitReachedNow) {
					SKSE::log::warn(
						"NavmeshInfoCrashFix: unique broken-navmesh log limit ({}) reached; crashes continue to be prevented without further FormID log expansion.",
						NavmeshGuard::ReportedNavmeshTracker::kMaxLoggedIds);
				} else if (decision.shouldLog) {
					if (a_navmesh == nullptr) {
						SKSE::log::warn(
							"NavmeshInfoCrashFix: intercepted null BSNavmesh pointer (source={}, ptr=0x0); suppressing crash.",
							a_source);
					} else {
						SKSE::log::warn(
							"NavmeshInfoCrashFix: intercepted broken BSNavmesh with null BSNavmeshInfo (formID=0x{:08X}, source={}, ptr=0x{:X}); suppressing crash.",
							formId,
							a_source,
							reinterpret_cast<std::uintptr_t>(a_navmesh));
					}
				}

				const bool resolveLog = (formId != 0 && decision.shouldLog && !decision.logLimitReachedNow);
				if (resolveLog || decision.shouldNotifyHud) {
					if (const auto* tasks = SKSE::GetTaskInterface()) {
						tasks->AddTask([formId, resolveLog, notifyHud = decision.shouldNotifyHud, generationInsideLock]() {
							ResolveAndNotifyOnMainThread(formId, resolveLog, notifyHud, generationInsideLock);
						});
					} else {
						SKSE::log::warn("NavmeshInfoCrashFix: SKSE TaskInterface unavailable; cannot dispatch plugin lookup or HUD notification.");
					}
				}
			} catch (...) {
				// Never allow exceptions to unwind across raw call/branch hooks into engine code.
			}
		}

		template <std::atomic<GetNavmeshInfoFn*>* OrigSlot>
		RE::BSNavmeshInfo* SafeGetNavmeshInfo_Bfs(RE::BSNavmesh* a_navmesh) noexcept
		{
			if (a_navmesh) [[likely]] {
				if (const auto orig = OrigSlot->load(std::memory_order_relaxed)) [[likely]] {
					if (auto* info = orig(a_navmesh)) [[likely]] {
						return info;
					}
				}
			}

			ReportBrokenNavmesh(a_navmesh, "BFS");
			return EmptyNavmeshInfo();
		}

		template <class Array>
		inline void PruneNullNavmeshInfos(Array& a_out)
		{
			const auto getInfoFn = g_getNavmeshInfo.load(std::memory_order_relaxed);
			(void)NavmeshGuard::CompactValidEntries(
				a_out,
				[getInfoFn](const RE::BSTSmartPointer<RE::BSNavmesh>& a_entry) noexcept {
					if (a_entry && getInfoFn && getInfoFn(a_entry.get()) != nullptr) [[likely]] {
						return true;
					}
					ReportBrokenNavmesh(a_entry.get(), "Collection");
					return false;
				});
		}

		template <class Array, auto* OrigSlot>
		bool Hook_CollectNavmeshes(const RE::NiPoint3* a_pos, float a_radius, Array* a_out, bool a_fromNavmesh)
		{
			const auto orig = OrigSlot->load(std::memory_order_relaxed);
			const bool ok = orig ? orig(a_pos, a_radius, a_out, a_fromNavmesh) : false;
			if (a_out && !a_out->empty()) [[likely]] {
				PruneNullNavmeshInfos(*a_out);
				if (a_out->empty()) [[unlikely]] {
					return false;
				}
			}
			return ok;
		}

		inline void PruneObstacleNavmeshes(RE::BSScrapArray<ObstacleNavMeshRef>& a_out)
		{
			const auto getInfoFn = g_getNavmeshInfo.load(std::memory_order_relaxed);
			(void)NavmeshGuard::CompactValidEntries(
				a_out,
				[getInfoFn](const ObstacleNavMeshRef& a_entry) noexcept {
					RE::BSNavmesh* bsNavmesh = a_entry.ptr ? static_cast<RE::BSNavmesh*>(a_entry.ptr) : nullptr;
					if (bsNavmesh && getInfoFn && getInfoFn(bsNavmesh) != nullptr) [[likely]] {
						return true;
					}
					ReportBrokenNavmesh(bsNavmesh, "Obstacle");
					return false;
				});
		}

		template <std::size_t Index>
		bool Hook_CollectObstacleNavmeshes(
			const void*                           a_obstacleData,
			RE::BSScrapArray<ObstacleNavMeshRef>* a_out)
		{
			const auto orig = g_collectObstacleOrigs[Index].load(std::memory_order_relaxed);
			const bool ok = orig ? orig(a_obstacleData, a_out) : false;
			if (a_out && !a_out->empty()) {
				PruneObstacleNavmeshes(*a_out);
				if (a_out->empty()) [[unlikely]] {
					return false;
				}
			}
			return ok;
		}

		[[nodiscard]] std::optional<std::size_t> KnownBfsCallOffset(std::string_view a_name) noexcept
		{
			const auto ver = REL::Module::get().version();
			if (ver == SKSE::RUNTIME_SSE_1_7_104) {
				return a_name == "CollectScrapNavmeshes" ? std::optional<std::size_t>{ 0x5FE } : std::optional<std::size_t>{ 0x5EE };
			}
			if (ver == SKSE::RUNTIME_SSE_1_6_1170) {
				return std::size_t{ 0x5CE };
			}
			if (ver == SKSE::RUNTIME_SSE_1_5_97) {
				return a_name == "CollectScrapNavmeshes" ? std::optional<std::size_t>{ 0x4AD } : std::optional<std::size_t>{ 0x4AC };
			}
			return std::nullopt;
		}

		struct PreparedPatchTarget
		{
			std::uintptr_t   patchSite{ 0 };
			std::size_t      offset{ 0 };
			std::uintptr_t   expectedTarget{ 0 };
			bool             chained{ false };
			std::string_view label;
		};

		[[nodiscard]] bool IsOwnCallbackAddress(std::uintptr_t a_addr) noexcept
		{
			const std::array<std::uintptr_t, 8> ownCallbacks{
				reinterpret_cast<std::uintptr_t>(&SafeGetNavmeshInfo_Bfs<&g_scrapBfsOrig>),
				reinterpret_cast<std::uintptr_t>(&SafeGetNavmeshInfo_Bfs<&g_arrayBfsOrig>),
				reinterpret_cast<std::uintptr_t>(&Hook_CollectNavmeshes<RE::BSScrapArray<RE::BSTSmartPointer<RE::BSNavmesh>>, &g_collectScrapOrig>),
				reinterpret_cast<std::uintptr_t>(&Hook_CollectNavmeshes<RE::BSTArray<RE::BSTSmartPointer<RE::BSNavmesh>>, &g_collectArrayOrig>),
				reinterpret_cast<std::uintptr_t>(&Hook_CollectObstacleNavmeshes<0>),
				reinterpret_cast<std::uintptr_t>(&Hook_CollectObstacleNavmeshes<1>),
				reinterpret_cast<std::uintptr_t>(&Hook_CollectObstacleNavmeshes<2>),
				reinterpret_cast<std::uintptr_t>(&Hook_CollectObstacleNavmeshes<3>),
			};
			for (const auto cb : ownCallbacks) {
				if (a_addr == cb) {
					return true;
				}
			}
			return false;
		}

		[[nodiscard]] std::optional<std::size_t> QueryCommittedRegion(
			std::uintptr_t a_addr,
			std::uint32_t  a_requiredProtectMask,
			std::size_t    a_minRemaining) noexcept
		{
			constexpr std::uint32_t kMemCommit = 0x00001000u;
			constexpr std::uint32_t kPageNoAccess = 0x00000001u;
			constexpr std::uint32_t kPageGuard = 0x00000100u;

			if (a_addr == 0) {
				return std::nullopt;
			}
			REX::W32::MEMORY_BASIC_INFORMATION mbi{};
			if (REX::W32::VirtualQuery(reinterpret_cast<const void*>(a_addr), &mbi, sizeof(mbi)) != sizeof(mbi)) {
				return std::nullopt;
			}
			if (mbi.state != kMemCommit ||
			    (mbi.protect & (kPageNoAccess | kPageGuard)) != 0 ||
			    (mbi.protect & a_requiredProtectMask) == 0) {
				return std::nullopt;
			}
			const auto regionStart = reinterpret_cast<std::uintptr_t>(mbi.baseAddress);
			const auto regionEnd = regionStart + mbi.regionSize;
			if (regionEnd < regionStart || a_addr < regionStart || regionEnd < a_addr || regionEnd - a_addr < a_minRemaining) {
				return std::nullopt;
			}
			return regionEnd - a_addr;
		}

		[[nodiscard]] bool IsValidChainedCodeTarget(std::uintptr_t a_target) noexcept
		{
			// Exclude execute-only PAGE_EXECUTE (0x10) before reading stub bytes:
			// PAGE_EXECUTE_READ (0x20) | PAGE_EXECUTE_READWRITE (0x40) | PAGE_EXECUTE_WRITECOPY (0x80)
			constexpr std::uint32_t kReadableExecMask = 0x000000E0u;
			// PAGE_READONLY (0x02) | PAGE_READWRITE (0x04) | PAGE_WRITECOPY (0x08) | kReadableExecMask
			constexpr std::uint32_t kReadableMask = 0x000000EEu;
			constexpr int           kMaxRelayHops = 8;

			std::uintptr_t curr = a_target;
			for (int hop = 0; hop <= kMaxRelayHops; ++hop) {
				if (curr == 0 || IsOwnCallbackAddress(curr)) {
					return false;
				}
				const auto remaining = QueryCommittedRegion(curr, kReadableExecMask, 2);
				if (!remaining.has_value()) {
					return false;
				}
				const std::span<const std::byte> stubBytes{
					reinterpret_cast<const std::byte*>(curr),
					*remaining
				};
				if (!NavmeshGuard::IsPlausibleExecutableStub(stubBytes)) {
					return false;
				}
				std::optional<std::uintptr_t> nextHop = NavmeshGuard::TryResolveDirectRelayTarget(stubBytes, curr);
				if (!nextHop.has_value()) {
					if (const auto slotAddr = NavmeshGuard::TryResolveRipIndirectSlot(stubBytes, curr)) {
						if (!QueryCommittedRegion(*slotAddr, kReadableMask, sizeof(std::uintptr_t)).has_value()) {
							return false;
						}
						std::uintptr_t indirectDest = 0;
						std::memcpy(&indirectDest, reinterpret_cast<const void*>(*slotAddr), sizeof(indirectDest));
						nextHop = indirectDest;
					}
				}
				if (!nextHop.has_value()) {
					return true;
				}
				if (*nextHop == curr) {
					return false;
				}
				curr = *nextHop;
			}
			return false;
		}

		[[nodiscard]] std::optional<PreparedPatchTarget> ValidateInspectionForChaining(
			const NavmeshGuard::CallSiteInspection& a_inspection,
			std::uintptr_t                          a_patchSite,
			std::size_t                             a_offset,
			std::string_view                        a_label,
			std::string_view                        a_kind)
		{
			if (a_inspection.kind == NavmeshGuard::CallSiteMatchKind::kMismatch) {
				SKSE::log::error(
					"{}: {} signature verification failed at 0x{:X} (+0x{:X}); aborting.",
					a_label,
					a_kind,
					a_patchSite,
					a_offset);
				return std::nullopt;
			}
			if (a_inspection.kind == NavmeshGuard::CallSiteMatchKind::kChainedTarget) {
				if (!IsValidChainedCodeTarget(a_inspection.target)) {
					SKSE::log::error(
						"{}: existing {} target 0x{:X} at 0x{:X} is not valid executable code; aborting.",
						a_label,
						a_kind,
						a_inspection.target,
						a_patchSite);
					return std::nullopt;
				}
				SKSE::log::info(
					"{}: detected existing {} hook chain at 0x{:X} -> 0x{:X}; chaining cleanly.",
					a_label,
					a_kind,
					a_patchSite,
					a_inspection.target);
			}
			return PreparedPatchTarget{
				a_patchSite,
				a_offset,
				a_inspection.target,
				a_inspection.kind == NavmeshGuard::CallSiteMatchKind::kChainedTarget,
				a_label
			};
		}

		struct ObstacleCallerSpec
		{
			REL::VariantID   callerId;
			std::size_t      offsetSe1597;
			std::size_t      offsetAe161170;
			std::size_t      offsetAe17104;
			std::string_view label;
		};

		[[nodiscard]] std::optional<std::size_t> KnownObstacleCallOffset(const ObstacleCallerSpec& a_spec) noexcept
		{
			const auto ver = REL::Module::get().version();
			if (ver == SKSE::RUNTIME_SSE_1_7_104) {
				return a_spec.offsetAe17104;
			}
			if (ver == SKSE::RUNTIME_SSE_1_6_1170) {
				return a_spec.offsetAe161170;
			}
			if (ver == SKSE::RUNTIME_SSE_1_5_97) {
				return a_spec.offsetSe1597;
			}
			return std::nullopt;
		}

		[[nodiscard]] std::optional<PreparedPatchTarget> PrepareObstacleCallSite(
			const ObstacleCallerSpec& a_spec,
			std::uintptr_t            a_expectedCollectObstacle)
		{
			const auto callerAddr = REL::Relocation<std::uintptr_t>{ a_spec.callerId }.address();
			if (!callerAddr) {
				SKSE::log::error("{}: failed to resolve obstacle caller function address.", a_spec.label);
				return std::nullopt;
			}

			if (const auto knownOffset = KnownObstacleCallOffset(a_spec)) {
				const std::uintptr_t           siteAddr = callerAddr + *knownOffset;
				const std::span<const std::byte> siteBytes{
					reinterpret_cast<const std::byte*>(siteAddr),
					5
				};
				const auto inspection = NavmeshGuard::InspectCallTargetSite(
					siteBytes,
					siteAddr,
					a_expectedCollectObstacle);
				return ValidateInspectionForChaining(inspection, siteAddr, *knownOffset, a_spec.label, "obstacle call");
			}

			constexpr std::size_t          kScanStart = 0x000;
			constexpr std::size_t          kScanSize = 0x600;
			const std::span<const std::byte> codeWindow{
				reinterpret_cast<const std::byte*>(callerAddr + kScanStart),
				kScanSize
			};

			const auto relInWindow = NavmeshGuard::FindUniqueCallTargetSite(
				codeWindow,
				callerAddr + kScanStart,
				a_expectedCollectObstacle);
			if (!relInWindow.has_value()) {
				SKSE::log::error(
					"{}: unique CollectObstacleNavMeshes call site not found under 0x{:X}; aborting.",
					a_spec.label,
					callerAddr);
				return std::nullopt;
			}

			const std::size_t funcOffset = kScanStart + *relInWindow;
			return PreparedPatchTarget{
				callerAddr + funcOffset,
				funcOffset,
				a_expectedCollectObstacle,
				false,
				a_spec.label
			};
		}

		[[nodiscard]] std::optional<PreparedPatchTarget> PrepareBfsGuard(
			REL::VariantID   a_collectFuncId,
			std::uintptr_t   a_expectedGetNavmeshInfo,
			std::string_view a_label)
		{
			const auto funcAddr = REL::Relocation<std::uintptr_t>{ a_collectFuncId }.address();
			if (!funcAddr) {
				SKSE::log::error("{}: failed to resolve target function address.", a_label);
				return std::nullopt;
			}

			if (const auto knownOffset = KnownBfsCallOffset(a_label)) {
				const std::uintptr_t           siteAddr = funcAddr + *knownOffset;
				const std::span<const std::byte> siteBytes{
					reinterpret_cast<const std::byte*>(siteAddr),
					10
				};
				const auto inspection = NavmeshGuard::InspectKnownBfsCallSite(
					siteBytes,
					siteAddr,
					a_expectedGetNavmeshInfo);
				return ValidateInspectionForChaining(inspection, siteAddr, *knownOffset, a_label, "BFS call");
			}

			// Bounded fallback scan for unlisted SE/AE builds; stops cleanly at inter-function 0xCC padding.
			const bool          isSe = REL::Module::IsSE();
			const std::size_t   scanStart = 0x300;
			const std::size_t   scanSize = isSe ? 0x400 : 0x580;
			const std::span<const std::byte> codeWindow{
				reinterpret_cast<const std::byte*>(funcAddr + scanStart),
				scanSize
			};

			if (const auto relInWindow = NavmeshGuard::FindUniqueBfsGetNavmeshInfoCall(
					codeWindow,
					funcAddr + scanStart,
					a_expectedGetNavmeshInfo)) {
				const std::size_t funcOffset = scanStart + *relInWindow;
				return PreparedPatchTarget{
					funcAddr + funcOffset,
					funcOffset,
					a_expectedGetNavmeshInfo,
					false,
					a_label
				};
			}

			// Fallback for unlisted SE/AE builds when an earlier plugin already chained the BFS callsite.
			if (const auto chainedMatch = NavmeshGuard::FindUniqueBfsChainedCall(
					codeWindow,
					funcAddr + scanStart)) {
				const std::size_t    funcOffset = scanStart + chainedMatch->offset;
				const std::uintptr_t siteAddr = funcAddr + funcOffset;
				return ValidateInspectionForChaining(
					NavmeshGuard::CallSiteInspection{ NavmeshGuard::CallSiteMatchKind::kChainedTarget, chainedMatch->target },
					siteAddr,
					funcOffset,
					a_label,
					"BFS call");
			}

			SKSE::log::error(
				"{}: unique BFS GetNavmeshInfo call signature not found under 0x{:X}; aborting.",
				a_label,
				funcAddr);
			return std::nullopt;
		}

		[[nodiscard]] std::optional<PreparedPatchTarget> PrepareCollectWrapper(
			REL::VariantID   a_thunkId,
			REL::VariantID   a_collectFuncId,
			std::string_view a_label)
		{
			constexpr std::size_t kThunkSize = 17;
			constexpr std::size_t kJmpOffset = 12;

			const auto thunkAddr = REL::Relocation<std::uintptr_t>{ a_thunkId }.address();
			const auto collectAddr = REL::Relocation<std::uintptr_t>{ a_collectFuncId }.address();
			if (!thunkAddr || !collectAddr) {
				SKSE::log::error("{}: failed to resolve thunk or target address.", a_label);
				return std::nullopt;
			}

			const std::span<const std::byte> thunkBytes{
				reinterpret_cast<const std::byte*>(thunkAddr),
				kThunkSize
			};
			const auto inspection = NavmeshGuard::InspectWrapperTailJumpSite(thunkBytes, thunkAddr, collectAddr);
			return ValidateInspectionForChaining(inspection, thunkAddr + kJmpOffset, kJmpOffset, a_label, "wrapper thunk");
		}

		enum class PatchKind
		{
			kCall,
			kBranch
		};

		template <class FnPtr, class HookFn>
		void CommitPatchHook(
			const PreparedPatchTarget& a_hook,
			PatchKind                  a_patchKind,
			std::atomic<FnPtr*>&       a_origSlot,
			HookFn*                    a_hookFn,
			std::string_view           a_description)
		{
			// Pre-populate original target before patching so concurrent callers immediately see a valid target.
			a_origSlot.store(reinterpret_cast<FnPtr*>(a_hook.expectedTarget), std::memory_order_release);
			auto&                trampoline = SKSE::GetTrampoline();
			const std::uintptr_t resolved = (a_patchKind == PatchKind::kCall) ?
			                                    trampoline.write_call<5>(a_hook.patchSite, a_hookFn) :
			                                    trampoline.write_branch<5>(a_hook.patchSite, a_hookFn);
			if (resolved != a_hook.expectedTarget) {
				a_origSlot.store(reinterpret_cast<FnPtr*>(resolved), std::memory_order_release);
			}
			SKSE::log::info(
				"{}: installed {} at 0x{:X} (+0x{:X}) -> 0x{:X}{}.",
				a_hook.label,
				a_description,
				a_hook.patchSite,
				a_hook.offset,
				resolved,
				a_hook.chained ? " (chained)" : "");
		}

		template <std::size_t... Indices>
		void CommitObstacleHooks(
			const std::array<PreparedPatchTarget, sizeof...(Indices)>& a_hooks,
			std::index_sequence<Indices...>)
		{
			(CommitPatchHook(
				 a_hooks[Indices],
				 PatchKind::kCall,
				 g_collectObstacleOrigs[Indices],
				 &Hook_CollectObstacleNavmeshes<Indices>,
				 "obstacle null-info filter"),
			 ...);
		}
	}

	bool Install()
	{
		if (g_hooksInstalled.load(std::memory_order_acquire)) {
			return true;
		}

		constexpr REL::VariantID kGetNavmeshInfoId{ 88631, 91061, 0 };
		constexpr REL::VariantID kCollectScrapId{ 29887, 30696, 0 };
		constexpr REL::VariantID kCollectArrayId{ 29888, 30697, 0 };
		constexpr REL::VariantID kCollectScrapThunkId{ 29849, 30665, 0 };
		constexpr REL::VariantID kCollectArrayThunkId{ 29848, 30664, 0 };
		constexpr REL::VariantID kCollectObstacleId{ 29755, 30578, 0 };

		static constexpr std::array<ObstacleCallerSpec, 4> kObstacleCallers{
			ObstacleCallerSpec{ REL::VariantID{ 29639, 30472, 0 }, 0x1C6, 0x206, 0x206, "ObstacleCellAttach" },
			ObstacleCallerSpec{ REL::VariantID{ 29643, 30476, 0 }, 0x14A, 0x141, 0x141, "ObstacleAddOrUpdate" },
			ObstacleCallerSpec{ REL::VariantID{ 29644, 30477, 0 }, 0x384, 0x33F, 0x33F, "ObstacleRefreshBounds" },
			ObstacleCallerSpec{ REL::VariantID{ 29647, 30480, 0 }, 0x3F7, 0x318, 0x318, "ObstacleInsertQueued" },
		};

		const auto getInfoAddr = REL::Relocation<std::uintptr_t>{ kGetNavmeshInfoId }.address();
		if (!getInfoAddr) {
			SKSE::log::error("NavmeshInfoCrashFix: failed to resolve BSNavmesh::GetNavmeshInfo.");
			return false;
		}

		const auto collectObstacleAddr = REL::Relocation<std::uintptr_t>{ kCollectObstacleId }.address();
		if (!collectObstacleAddr) {
			SKSE::log::error("NavmeshInfoCrashFix: failed to resolve CollectObstacleNavMeshes.");
			return false;
		}

		// Two-phase validate-before-commit: verify every hook site and trampoline capacity before
		// mutating globals or executable bytes.
		const auto scrapBfs = PrepareBfsGuard(kCollectScrapId, getInfoAddr, "CollectScrapNavmeshes");
		const auto arrayBfs = PrepareBfsGuard(kCollectArrayId, getInfoAddr, "CollectArrayNavmeshes");
		const auto scrapWrap = PrepareCollectWrapper(kCollectScrapThunkId, kCollectScrapId, "CollectScrapNavmeshesWrapper");
		const auto arrayWrap = PrepareCollectWrapper(kCollectArrayThunkId, kCollectArrayId, "CollectArrayNavmeshesWrapper");
		if (!scrapBfs || !arrayBfs || !scrapWrap || !arrayWrap) {
			SKSE::log::error("NavmeshInfoCrashFix: pre-patch validation failed; zero executable bytes were modified.");
			return false;
		}

		std::array<PreparedPatchTarget, kObstacleCallers.size()> obstacleHooks{};
		for (std::size_t i = 0; i < kObstacleCallers.size(); ++i) {
			const auto prepared = PrepareObstacleCallSite(kObstacleCallers[i], collectObstacleAddr);
			if (!prepared) {
				SKSE::log::error("NavmeshInfoCrashFix: obstacle pre-patch validation failed; zero executable bytes were modified.");
				return false;
			}
			obstacleHooks[i] = *prepared;
		}

		// Worst-case 14-byte relay per distinct 5-byte hook callback (8 hooks * 14 = 112 bytes).
		constexpr std::size_t kMaxTrampolineBytes = 8 * 14;
		auto&                  trampoline = SKSE::GetTrampoline();
		if (trampoline.free_size() < kMaxTrampolineBytes) {
			SKSE::log::error(
				"NavmeshInfoCrashFix: insufficient SKSE trampoline space (free={} < required={}); aborting without patching.",
				trampoline.free_size(),
				kMaxTrampolineBytes);
			return false;
		}

		g_getNavmeshInfo.store(reinterpret_cast<GetNavmeshInfoFn*>(getInfoAddr), std::memory_order_release);
		CommitPatchHook(*scrapBfs, PatchKind::kCall, g_scrapBfsOrig, &SafeGetNavmeshInfo_Bfs<&g_scrapBfsOrig>, "BFS null-info guard");
		CommitPatchHook(*arrayBfs, PatchKind::kCall, g_arrayBfsOrig, &SafeGetNavmeshInfo_Bfs<&g_arrayBfsOrig>, "BFS null-info guard");
		CommitObstacleHooks(obstacleHooks, std::make_index_sequence<kObstacleCallers.size()>{});
		CommitPatchHook(
			*scrapWrap,
			PatchKind::kBranch,
			g_collectScrapOrig,
			&Hook_CollectNavmeshes<RE::BSScrapArray<RE::BSTSmartPointer<RE::BSNavmesh>>, &g_collectScrapOrig>,
			"output null-info filter");
		CommitPatchHook(
			*arrayWrap,
			PatchKind::kBranch,
			g_collectArrayOrig,
			&Hook_CollectNavmeshes<RE::BSTArray<RE::BSTSmartPointer<RE::BSNavmesh>>, &g_collectArrayOrig>,
			"output null-info filter");
		g_hooksInstalled.store(true, std::memory_order_release);
		return true;
	}

	void OnSKSEMessage(SKSE::MessagingInterface::Message* a_msg)
	{
		if (!a_msg) {
			return;
		}

		if (a_msg->type == SKSE::MessagingInterface::kPreLoadGame ||
		    a_msg->type == SKSE::MessagingInterface::kNewGame) {
			ResetReportingForLoadTransition();
			return;
		}

		if (a_msg->type != SKSE::MessagingInterface::kDataLoaded) {
			return;
		}

		if (auto* ui = RE::UI::GetSingleton()) {
			if (!g_uiSinkRegistered.exchange(true, std::memory_order_acq_rel)) {
				ui->AddEventSink(&MenuOpenCloseSink::GetSingleton());
				SKSE::log::info("NavmeshInfoCrashFix: registered UI menu listener for deferred HUD alerts.");
			}
			FlushPendingHudNotifications(g_sessionGeneration.load(std::memory_order_acquire));
		} else {
			SKSE::log::warn("NavmeshInfoCrashFix: RE::UI singleton unavailable at kDataLoaded; HUD alerts may be unavailable.");
		}
	}
}
