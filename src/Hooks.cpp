#include "Hooks.h"

#include "NavmeshGuardLogic.h"
#include "VisualDebugger.h"

#include <REX/W32/KERNEL32.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <limits>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace NavmeshInfoCrashFix::Hooks
{
	namespace
	{
		// Exclude execute-only PAGE_EXECUTE (0x10) before reading instruction bytes:
		// PAGE_EXECUTE_READ (0x20) | PAGE_EXECUTE_READWRITE (0x40) | PAGE_EXECUTE_WRITECOPY (0x80)
		constexpr std::uint32_t kReadableExecMask = 0x000000E0u;
		// PAGE_READONLY (0x02) | PAGE_READWRITE (0x04) | PAGE_WRITECOPY (0x08) | kReadableExecMask
		constexpr std::uint32_t kReadableMask = 0x000000EEu;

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
		static_assert(sizeof(RE::BSNavmeshVertex) == 0x0C);
		static_assert(sizeof(RE::BSNavmeshTriangle) == 0x10);
		static_assert(sizeof(RE::BSNavmeshTriangleEdgePortal) == 0x08);
		static_assert(sizeof(RE::BSNavmeshEdgeExtraInfo) == 0x0C);
		static_assert(sizeof(RE::BSNavmeshTriangleDoorPortal) == 0x10);
		static_assert(sizeof(RE::BSNavmeshClosedDoorInfo) == 0x10);
		static_assert(offsetof(RE::BSNavmesh, vertices) == 0x10);
		static_assert(offsetof(RE::BSNavmesh, triangles) == 0x28);
		static_assert(offsetof(RE::BSNavmesh, extraEdgeInfo) == 0x40);
		static_assert(offsetof(RE::BSNavmesh, doorPortals) == 0x58);
		static_assert(offsetof(RE::BSNavmesh, closedDoors) == 0x70);
		static_assert(offsetof(RE::BSNavmesh, coverTriangles) == 0x88);
		static_assert(offsetof(RE::BSNavmesh, meshGrid) == 0xA0);
		static_assert(sizeof(RE::NavMesh) == 0x140);
		static_assert(sizeof(RE::TESForm) == 0x20);
		static_assert(sizeof(RE::TESChildCell) == 0x08);
		static_assert(std::is_base_of_v<RE::BSNavmesh, RE::NavMesh>);
		static_assert(sizeof(ObstacleNavMeshRef) == sizeof(void*));
		static_assert(alignof(ObstacleNavMeshRef) == alignof(void*));
		static_assert(sizeof(RE::BSScrapArray<ObstacleNavMeshRef>) == 0x20);
		static_assert(sizeof(RE::BSTArray<RE::BSTSmartPointer<RE::BSNavmesh>>) == 0x18);
		static_assert(sizeof(RE::BSScrapArray<RE::BSNavmeshInfo*>) == 0x20);
		static_assert(sizeof(RE::BSTArray<RE::BSNavmeshInfo*>) == 0x18);
		static_assert(sizeof(RE::BSPathingLocation) == 0x30);
		static_assert(offsetof(RE::BSPathingLocation, location) == 0x00);
		static_assert(offsetof(RE::BSPathingLocation, navMeshInfo) == 0x10);
		static_assert(offsetof(RE::BSPathingLocation, navMeshInfoArray) == 0x18);
		static_assert(offsetof(RE::BSPathingLocation, pathingCell) == 0x20);
		static_assert(offsetof(RE::BSPathingLocation, triangle) == 0x28);
		static_assert(offsetof(RE::BSPathingLocation, flags) == 0x2A);
		static_assert(offsetof(RE::BSPathingLocation, clientData) == 0x2B);
		static_assert(offsetof(RE::BSNavmeshInfo, pathingCell) == 0x38);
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
		using CollectInfoFn = bool(const void*, void*);
		using LoadNvnmFn = void(RE::BSNavmesh*, void*);
		using PathingLocationCtorAFn = RE::BSPathingLocation*(RE::BSPathingLocation*, const RE::NiPoint3*, RE::BSNavmeshInfo*);
		using PathingLocationCtorBFn = RE::BSPathingLocation*(RE::BSPathingLocation*, const RE::NiPoint3*, RE::BSNavmeshInfo*, std::uint16_t);
		using ObstacleTaskLookupFn = void*(void*, RE::BSNavmeshInfo*);
		using ObstacleTaskQueueFn = void(void*, void*, std::uint32_t);
		using RenderScreenspaceUiFn = std::int64_t(std::int64_t);

		std::atomic<GetNavmeshInfoFn*>                    g_getNavmeshInfo{ nullptr };
		std::atomic<GetNavmeshInfoFn*>                    g_scrapBfsOrig{ nullptr };
		std::atomic<GetNavmeshInfoFn*>                    g_arrayBfsOrig{ nullptr };
		std::atomic<CollectScrapFn*>                      g_collectScrapOrig{ nullptr };
		std::atomic<CollectArrayFn*>                      g_collectArrayOrig{ nullptr };
		std::array<std::atomic<CollectObstacleFn*>, 4>    g_collectObstacleOrigs{};
		std::array<std::atomic<CollectInfoFn*>, 2>        g_collectScrapInfoOrigs{};
		std::array<std::atomic<CollectInfoFn*>, 2>        g_collectArrayInfoOrigs{};
		std::atomic<LoadNvnmFn*>                          g_loadNvnmOrig{ nullptr };
		std::atomic<PathingLocationCtorAFn*>              g_pathingCtorAOrig{ nullptr };
		std::atomic<PathingLocationCtorBFn*>              g_pathingCtorBOrig{ nullptr };
		std::array<std::atomic<ObstacleTaskLookupFn*>, 9> g_obstacleTaskLookupOrigs{};
		std::array<std::atomic<ObstacleTaskQueueFn*>, 9>  g_obstacleTaskQueueOrigs{};
		std::array<std::atomic<RenderScreenspaceUiFn*>, 2> g_renderScreenspaceUiOrigs{};

		template <std::size_t Index>
		std::int64_t Hook_RenderScreenspaceUi(std::int64_t a_menuManager)
		{
			const auto         orig = g_renderScreenspaceUiOrigs[Index].load(std::memory_order_acquire);
			const std::int64_t result = orig ? orig(a_menuManager) : 0;
			VisualDebugger::OnRenderScreenspaceUi();
			return result;
		}

		// Isolate read-mostly hot flags onto dedicated cache lines to eliminate false sharing across worker threads.
		alignas(64) std::atomic<std::uint64_t>             g_sessionGeneration{ 1 };
		alignas(64) std::atomic<bool>                      g_hasPendingHud{ false };
		alignas(64) std::atomic<bool>                      g_hasPendingStartupHud{ false };
		alignas(64) std::atomic<bool>                      g_uiSinkRegistered{ false };
		alignas(64) std::atomic<bool>                      g_reportingSaturated{ false };
		alignas(64) NavmeshGuard::LockFreeQuarantineLookup g_quarantineLookup{};
		alignas(64) std::atomic<bool>                      g_dataLoaded{ false };
		std::atomic<bool>                                  g_isSE{ false };
		std::atomic<bool>                                  g_hooksInstalled{ false };
		std::atomic<bool>                                  g_startupScanEnabled{ true };
		std::atomic<bool>                                  g_startupScanNotifyHud{ true };
		std::atomic<bool>                                  g_repairBrokenPortals{ true };

		static_assert(std::is_trivially_destructible_v<NavmeshGuard::ThreadLocalReportCache>);
		static_assert(std::atomic<std::uint64_t>::is_always_lock_free);
		static_assert(std::atomic<bool>::is_always_lock_free);
		static_assert(std::atomic<void*>::is_always_lock_free);

		struct PendingLoadFinding
		{
			std::uint32_t formId{ 0 };
			std::string   reason;
		};

		struct SharedState
		{
			std::mutex                                     reportMutex;
			NavmeshGuard::ReportedNavmeshTracker           reportedTracker;
			std::unordered_set<std::uint32_t>              quarantinedIds;
			std::unordered_map<std::uint32_t, std::string> quarantineReasons;
			std::vector<PendingLoadFinding>                pendingLoadFindings;
			std::vector<std::uint32_t>                     startupLoadedNavmeshIds;

			std::mutex               hudMutex;
			std::vector<std::string> pendingHudMessages;
			// Startup-scan and early LoadNVNM HUD messages survive MainMenu / initial save-load
			// transitions and are consumed once the player actually enters gameplay (HUDMenu active).
			std::vector<std::string> pendingStartupHudMessages;
		};

		// Intentionally leaked on exit so BSWin32TaskletManager worker threads never touch
		// destroyed mutexes or vectors during CRT static teardown.
		[[nodiscard]] inline SharedState& State() noexcept
		{
			static auto* instance = new SharedState{};
			return *instance;
		}

		void LoadIniConfiguration() noexcept
		{
			try {
				std::wstring modulePath(1024, L'\0');
				const auto   len = REX::W32::GetModuleFileNameW(
					REX::W32::GetCurrentModule(),
					modulePath.data(),
					static_cast<std::uint32_t>(modulePath.size()));
				if (len == 0 || len >= modulePath.size()) {
					SKSE::log::info("NavmeshInfoCrashFix: using default INI settings (bEnabled=true, bNotifyHud=true).");
					return;
				}
				modulePath.resize(len);
				std::filesystem::path iniPath(modulePath);
				iniPath.replace_extension(L".ini");

				std::ifstream file(iniPath, std::ios::binary);
				if (!file.is_open()) {
					VisualDebugger::Configure(VisualLogic::VisualDebuggerSettings{});
					SKSE::log::info("NavmeshInfoCrashFix: NavmeshInfoCrashFix.ini not found; using default StartupScan and VisualDebugger settings.");
					return;
				}

				const std::string content(
					(std::istreambuf_iterator<char>(file)),
					std::istreambuf_iterator<char>());
				const auto settings = NavmeshGuard::ParseStartupScanIni(content);
				const auto visSettings = VisualLogic::ParseVisualDebuggerIni(content);
				g_startupScanEnabled.store(settings.enabled, std::memory_order_release);
				g_startupScanNotifyHud.store(settings.notifyHud, std::memory_order_release);
				g_repairBrokenPortals.store(settings.repairBrokenPortals, std::memory_order_release);
				VisualDebugger::Configure(visSettings);
				SKSE::log::info(
					"NavmeshInfoCrashFix: loaded INI configuration ([StartupScan] bEnabled={}, bRepairBrokenPortals={}, bNotifyHud={} | [VisualDebugger] bEnabled={}, bPromptOnFinding={}, bPromptOnRepairedPortals={}, bShowStatusBanner={}, bShow3DMarkers={}, sToggleKey={}, sLanguage={}).",
					settings.enabled ? "true" : "false",
					settings.repairBrokenPortals ? "true" : "false",
					settings.notifyHud ? "true" : "false",
					visSettings.enabled ? "true" : "false",
					visSettings.promptOnFinding ? "true" : "false",
					visSettings.promptOnRepairedPortals ? "true" : "false",
					visSettings.showStatusBanner ? "true" : "false",
					visSettings.show3DMarkers ? "true" : "false",
					visSettings.toggleKeyName,
					visSettings.languageSetting);
			} catch (...) {
				SKSE::log::warn("NavmeshInfoCrashFix: failed to read NavmeshInfoCrashFix.ini; using default StartupScan settings.");
			}
		}

		[[nodiscard]] bool IsNavmeshQuarantined(std::uint32_t a_formId) noexcept
		{
			// Completely lock-free for both valid and quarantined IDs (up to 64 distinct broken forms).
			if (const auto fast = g_quarantineLookup.TryContains(a_formId)) [[likely]] {
				return *fast;
			}
			try {
				auto&            state = State();
				std::scoped_lock lock{ state.reportMutex };
				return state.quarantinedIds.contains(a_formId);
			} catch (...) {
				return false;
			}
		}

		void SetNavmeshQuarantined(std::uint32_t a_formId, std::string_view a_reason) noexcept
		{
			if (a_formId == 0) {
				return;
			}
			try {
				auto&            state = State();
				std::scoped_lock lock{ state.reportMutex };
				const bool       inserted = state.quarantinedIds.insert(a_formId).second;
				state.quarantineReasons[a_formId] = std::string(a_reason);
				if (inserted) {
					g_quarantineLookup.SyncFrom(state.quarantinedIds);
				}
			} catch (...) {
			}
		}

		void ClearNavmeshQuarantine(std::uint32_t a_formId) noexcept
		{
			if (a_formId == 0 || !g_quarantineLookup.HasEntries()) [[likely]] {
				return;
			}
			try {
				auto&            state = State();
				std::scoped_lock lock{ state.reportMutex };
				if (state.quarantinedIds.erase(a_formId) == 0) {
					return;
				}
				state.quarantineReasons.erase(a_formId);
				std::erase_if(state.pendingLoadFindings, [a_formId](const PendingLoadFinding& a_item) {
					return a_item.formId == a_formId;
				});
				VisualDebugger::EraseGeometrySnapshot(a_formId);
				if (state.quarantinedIds.empty()) {
					g_quarantineLookup.Clear();
				} else {
					g_quarantineLookup.SyncFrom(state.quarantinedIds);
				}
			} catch (...) {
			}
		}

		void RecordPendingLoadFinding(std::uint32_t a_formId, std::string_view a_reason) noexcept
		{
			if (a_formId == 0) {
				return;
			}
			try {
				auto&            state = State();
				std::scoped_lock lock{ state.reportMutex };
				for (auto& existing : state.pendingLoadFindings) {
					if (existing.formId == a_formId) {
						existing.reason.assign(a_reason);
						return;
					}
				}
				state.pendingLoadFindings.push_back({ a_formId, std::string(a_reason) });
			} catch (...) {
			}
		}

		void RecordStartupLoadedNavmeshId(std::uint32_t a_formId) noexcept
		{
			if (a_formId == 0) {
				return;
			}
			try {
				auto&            state = State();
				std::scoped_lock lock{ state.reportMutex };
				if (state.startupLoadedNavmeshIds.empty()) {
					state.startupLoadedNavmeshIds.reserve(8192);
				}
				state.startupLoadedNavmeshIds.push_back(a_formId);
			} catch (...) {
			}
		}

		[[nodiscard]] NavmeshGuard::NavmeshValidationResult ValidateBSNavmesh(const RE::BSNavmesh* a_navmesh) noexcept
		{
			if (!a_navmesh) {
				return {};
			}
			const auto& verts = a_navmesh->vertices;
			const auto& tris = a_navmesh->triangles;
			const auto& edgeInfo = a_navmesh->extraEdgeInfo;
			const auto& doors = a_navmesh->doorPortals;
			const auto& grid = a_navmesh->meshGrid;

			const auto& closedDoors = a_navmesh->closedDoors;
			const auto& coverTris = a_navmesh->coverTriangles;

			// Guard against corrupt BSTArray/SimpleArray headers with non-zero size but null data buffer.
			const std::size_t vertCount = verts.data() ? verts.size() : 0;
			const std::size_t triCount = tris.data() ? tris.size() : 0;
			const std::size_t edgeCount = edgeInfo.data() ? edgeInfo.size() : 0;
			const std::size_t doorCount = doors.size();
			const bool        doorsHasData = (doors.data() != nullptr);
			const std::size_t closedDoorCount = closedDoors.size();
			const bool        closedDoorsHasData = (closedDoors.data() != nullptr);
			const std::size_t coverTriCount = coverTris.size();
			const bool        coverTrisHasData = (coverTris.data() != nullptr);

			const NavmeshGuard::NavmeshGridHeader gridHeader{
				grid.gridSize,
				NavmeshGuard::NavmeshPoint3{ grid.gridBoundsMin.x, grid.gridBoundsMin.y, grid.gridBoundsMin.z },
				NavmeshGuard::NavmeshPoint3{ grid.gridBoundsMax.x, grid.gridBoundsMax.y, grid.gridBoundsMax.z },
				grid.gridData.data() ? grid.gridData.size() : 0,
				grid.columnSectionLen,
				grid.rowSectionLen
			};

			return NavmeshGuard::ValidateNavmeshStructureFull(
				vertCount,
				[&verts](std::size_t a_i) noexcept {
					const auto& p = verts[static_cast<std::uint32_t>(a_i)].location;
					return NavmeshGuard::NavmeshPoint3{ p.x, p.y, p.z };
				},
				triCount,
				[&tris](std::size_t a_i) noexcept {
					const auto& t = tris[static_cast<std::uint32_t>(a_i)];
					return NavmeshGuard::NavmeshTriangleData{
						{ t.vertices[0], t.vertices[1], t.vertices[2] },
						{ t.triangles[0], t.triangles[1], t.triangles[2] },
						t.triangleFlags.underlying()
					};
				},
				edgeCount,
				doorCount,
				[&doors, doorsHasData](std::size_t a_i) noexcept {
					return doorsHasData ? doors[static_cast<std::uint32_t>(a_i)].owningTriangleIndex : NavmeshGuard::kNoNeighborTriangle;
				},
				closedDoorCount,
				[&closedDoors, closedDoorsHasData](std::size_t a_i) noexcept {
					return closedDoorsHasData ? closedDoors[static_cast<std::uint32_t>(a_i)].triangleIndex : NavmeshGuard::kNoNeighborTriangle;
				},
				coverTriCount,
				[&coverTris, coverTrisHasData](std::size_t a_i) noexcept {
					return coverTrisHasData ? coverTris[static_cast<std::uint32_t>(a_i)] : NavmeshGuard::kNoNeighborTriangle;
				},
				gridHeader,
				[&grid](std::size_t a_cellIndex, auto&& a_visit) noexcept {
					if (!grid.gridData.data() || a_cellIndex >= grid.gridData.size()) {
						return;
					}
					const auto& cell = grid.gridData[a_cellIndex];
					if (cell.size() > 0 && !cell.data()) {
						a_visit(NavmeshGuard::kNoNeighborTriangle);
						return;
					}
					for (const std::uint16_t triIdx : cell) {
						a_visit(triIdx);
					}
				});
		}

		[[nodiscard]] inline NavmeshGuard::NavmeshHeaderDefect CheckNavmeshHeaderFast(const RE::BSNavmesh* a_navmesh) noexcept
		{
			return NavmeshGuard::ValidateNavmeshHeaderFast(
				a_navmesh->vertices.size(),
				a_navmesh->vertices.data() != nullptr,
				a_navmesh->triangles.size(),
				a_navmesh->triangles.data() != nullptr,
				a_navmesh->meshGrid.gridSize,
				a_navmesh->meshGrid.gridData.data() != nullptr);
		}

		[[nodiscard]] VisualLogic::GeometrySnapshot CaptureNavmeshGeometry(
			const RE::BSNavmesh* a_navmesh,
			std::size_t          a_preferredTriIdx = (std::numeric_limits<std::size_t>::max)()) noexcept
		{
			VisualLogic::GeometrySnapshot snap{};
			if (!a_navmesh || !a_navmesh->vertices.data() || a_navmesh->vertices.empty()) {
				return snap;
			}
			const auto& verts = a_navmesh->vertices;
			const auto& tris = a_navmesh->triangles;

			float minX = (std::numeric_limits<float>::max)();
			float minY = (std::numeric_limits<float>::max)();
			float minZ = (std::numeric_limits<float>::max)();
			float maxX = -(std::numeric_limits<float>::max)();
			float maxY = -(std::numeric_limits<float>::max)();
			float maxZ = -(std::numeric_limits<float>::max)();
			std::size_t finiteVerts = 0;

			const std::uint32_t safeVertCount = (std::min)(verts.size(), std::uint32_t{ 65536u });
			for (std::uint32_t i = 0; i < safeVertCount; ++i) {
				const auto& p = verts[i].location;
				const VisualLogic::Vec3f v{ p.x, p.y, p.z };
				if (!VisualLogic::IsFiniteVec3(v)) {
					continue;
				}
				minX = (std::min)(minX, v.x);
				minY = (std::min)(minY, v.y);
				minZ = (std::min)(minZ, v.z);
				maxX = (std::max)(maxX, v.x);
				maxY = (std::max)(maxY, v.y);
				maxZ = (std::max)(maxZ, v.z);
				++finiteVerts;
			}

			if (finiteVerts > 0) {
				snap.hasBounds = true;
				snap.boundsMin = { minX, minY, minZ };
				snap.boundsMax = { maxX, maxY, maxZ };
			}

			auto tryCopyTri = [&](std::size_t a_triIdx) -> bool {
				if (!tris.data() || a_triIdx >= tris.size()) {
					return false;
				}
				const auto& t = tris[static_cast<std::uint32_t>(a_triIdx)];
				for (int k = 0; k < 3; ++k) {
					if (t.vertices[k] >= verts.size()) {
						return false;
					}
					const auto& p = verts[t.vertices[k]].location;
					const VisualLogic::Vec3f v{ p.x, p.y, p.z };
					if (!VisualLogic::IsFiniteVec3(v)) {
						return false;
					}
					snap.tri[k] = v;
				}
				snap.hasTriangle = true;
				return true;
			};

			if (a_preferredTriIdx < tris.size()) {
				(void)tryCopyTri(a_preferredTriIdx);
			}
			if (!snap.hasTriangle && tris.data() && !tris.empty()) {
				const std::size_t limit = (std::min)(static_cast<std::size_t>(tris.size()), std::size_t{ 16 });
				for (std::size_t i = 0; i < limit; ++i) {
					if (tryCopyTri(i)) {
						break;
					}
				}
			}
			return snap;
		}

		[[nodiscard]] VisualLogic::GeometrySnapshot CapturePortalEdgeGeometry(
			const RE::BSNavmesh* a_navmesh,
			std::size_t          a_triIdx,
			std::uint8_t         a_edgeIdx) noexcept
		{
			VisualLogic::GeometrySnapshot snap{};
			if (!a_navmesh || !a_navmesh->vertices.data() || !a_navmesh->triangles.data()) {
				return snap;
			}
			const auto& verts = a_navmesh->vertices;
			const auto& tris = a_navmesh->triangles;
			if (a_triIdx >= tris.size() || a_edgeIdx > 2u) {
				return snap;
			}
			const auto& t = tris[static_cast<std::uint32_t>(a_triIdx)];
			for (int k = 0; k < 3; ++k) {
				if (t.vertices[k] >= verts.size()) {
					return snap;
				}
				const auto& p = verts[t.vertices[k]].location;
				const VisualLogic::Vec3f v{ p.x, p.y, p.z };
				if (!VisualLogic::IsFiniteVec3(v)) {
					return snap;
				}
				snap.tri[k] = v;
			}
			snap.hasTriangle = true;
			snap.highlightEdge = a_edgeIdx;
			return snap;
		}

		void PopulateCellMetadata(const RE::NavMesh* a_navMesh, VisualDebugger::FindingRecord& a_out) noexcept
		{
			try {
				if (!a_navMesh) {
					return;
				}
				if (const auto* lastFile = a_navMesh->GetFile(-1)) {
					a_out.pluginName = NavmeshGuard::SanitizeLogField(lastFile->GetFilename());
				}
				if (const auto* cell = static_cast<RE::TESChildCell*>(const_cast<RE::NavMesh*>(a_navMesh))->GetSaveParentCell()) {
					a_out.cellFormId = cell->GetFormID();
					if (const char* namePtr = cell->GetName(); namePtr && namePtr[0] != '\0') {
						a_out.cellDisplayName = NavmeshGuard::SanitizeLogField(namePtr);
					}
					if (const char* edidPtr = cell->GetFormEditorID(); edidPtr && edidPtr[0] != '\0') {
						a_out.cellEditorId = NavmeshGuard::SanitizeLogField(edidPtr);
						if (a_out.cellDisplayName.empty()) {
							a_out.cellDisplayName = a_out.cellEditorId;
						}
					}
					a_out.isExterior = cell->IsExteriorCell();
					if (a_out.isExterior) {
						if (const auto* coords = const_cast<RE::TESObjectCELL*>(cell)->GetCoordinates()) {
							a_out.hasExteriorCoords = true;
							a_out.cellX = coords->cellX;
							a_out.cellY = coords->cellY;
						}
						if (const auto* ws = cell->GetRuntimeData().worldSpace) {
							a_out.worldspaceFormId = ws->GetFormID();
							std::string wsLabel;
							if (const char* wsName = ws->GetName(); wsName && wsName[0] != '\0') {
								wsLabel = NavmeshGuard::SanitizeLogField(wsName);
							} else if (const char* wsEdid = ws->GetFormEditorID(); wsEdid && wsEdid[0] != '\0') {
								wsLabel = NavmeshGuard::SanitizeLogField(wsEdid);
							}
							if (!wsLabel.empty()) {
								if (a_out.cellDisplayName.empty() ||
								    NavmeshGuard::ini_detail::EqualsIgnoreCaseAscii(a_out.cellDisplayName, "Wilderness")) {
									a_out.cellDisplayName = std::move(wsLabel);
								}
							}
						}
					}
				}
			} catch (...) {
			}
		}

		// Single-threaded neutralization at LoadNVNM or kDataLoaded startup scan:
		// 1. Disables meshGrid (gridSize = 0, inverted FLT_MAX bounds) so GetGridAABB /
		//    FindTriangleAtPointAccepted return false cleanly while keeping gridData's heap intact.
		// 2. Strips all triangle edge-link flags (kEdge0_Link..kEdge2_Link) and resets neighbor/OOB
		//    vertex indices so NavMesh::Load's immediate post-LoadNVNM BSNavmeshInfo builder
		//    (AE 30327+0x1E3 -> 30362 -> 91275) never dereferences OOB extraEdgeInfo entries.
		void NeutralizeCorruptNavmesh(RE::BSNavmesh* a_navmesh) noexcept
		{
			if (!a_navmesh) {
				return;
			}
			constexpr float kFltMax = (std::numeric_limits<float>::max)();
			a_navmesh->meshGrid.gridSize = 0;
			a_navmesh->meshGrid.gridBoundsMin = RE::NiPoint3{ kFltMax, kFltMax, kFltMax };
			a_navmesh->meshGrid.gridBoundsMax = RE::NiPoint3{ -kFltMax, -kFltMax, -kFltMax };

			auto& tris = a_navmesh->triangles;
			if (tris.data() && !tris.empty() && tris.size() <= NavmeshGuard::kNoNeighborTriangle) {
				const std::size_t vertCount = a_navmesh->vertices.data() ? a_navmesh->vertices.size() : 0;
				for (auto& tri : tris) {
					static_assert(sizeof(tri.triangleFlags) == sizeof(std::uint16_t));
					static_assert(std::is_trivially_copyable_v<decltype(tri.triangleFlags)>);
					const std::uint16_t clearedFlags = static_cast<std::uint16_t>(
						tri.triangleFlags.underlying() & ~std::uint16_t{ 0x0007u });
					std::memcpy(std::addressof(tri.triangleFlags), &clearedFlags, sizeof(clearedFlags));
					tri.triangles[0] = NavmeshGuard::kNoNeighborTriangle;
					tri.triangles[1] = NavmeshGuard::kNoNeighborTriangle;
					tri.triangles[2] = NavmeshGuard::kNoNeighborTriangle;
					if (vertCount > 0) {
						for (std::size_t k = 0; k < 3; ++k) {
							if (tri.vertices[k] >= vertCount) {
								tri.vertices[k] = 0;
							}
						}
					}
				}
			}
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
				// Intentionally preserve state.pendingStartupHudMessages so one-time kDataLoaded
				// startup scan summaries survive MainMenu and the initial save/new-game load.
				state.pendingHudMessages.clear();
				g_reportingSaturated.store(false, std::memory_order_release);
				g_hasPendingHud.store(false, std::memory_order_release);
				VisualDebugger::OnLoadTransition();
			} catch (...) {
			}
		}

		void FlushPendingHudNotifications(std::uint64_t a_expectedGeneration)
		{
			const bool hasStartup = g_hasPendingStartupHud.load(std::memory_order_acquire);
			const bool hasSession = g_hasPendingHud.load(std::memory_order_acquire);
			if (!hasStartup && !hasSession) {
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
				if (!state.pendingStartupHudMessages.empty()) {
					toShow.swap(state.pendingStartupHudMessages);
					g_hasPendingStartupHud.store(false, std::memory_order_release);
				}
				if (a_expectedGeneration == g_sessionGeneration.load(std::memory_order_acquire) &&
				    !state.pendingHudMessages.empty()) {
					if (toShow.empty()) {
						toShow.swap(state.pendingHudMessages);
					} else {
						toShow.reserve(toShow.size() + state.pendingHudMessages.size());
						for (auto& msg : state.pendingHudMessages) {
							toShow.push_back(std::move(msg));
						}
						state.pendingHudMessages.clear();
					}
					g_hasPendingHud.store(false, std::memory_order_release);
				}
			}

			if (!toShow.empty()) {
				DispatchHudMessagesToEngine(toShow);
			}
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

		void EnqueueStartupHudNotification(std::string a_message)
		{
			if (a_message.empty()) {
				return;
			}

			auto& state = State();
			{
				std::scoped_lock lock{ state.hudMutex };
				if (state.pendingStartupHudMessages.size() >= NavmeshGuard::ReportedNavmeshTracker::kMaxHudNotifications) {
					return;
				}
				state.pendingStartupHudMessages.push_back(std::move(a_message));
				g_hasPendingStartupHud.store(true, std::memory_order_release);
			}

			FlushPendingHudNotifications(g_sessionGeneration.load(std::memory_order_acquire));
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
				try {
					if (!a_event) {
						return RE::BSEventNotifyControl::kContinue;
					}
					VisualDebugger::OnMenuOpenClose(a_event);

					if (a_event->opening && a_event->menuName == RE::MainMenu::MENU_NAME) {
						ResetReportingForLoadTransition();
					} else if (
						(g_hasPendingHud.load(std::memory_order_acquire) ||
						 g_hasPendingStartupHud.load(std::memory_order_acquire)) &&
						(!a_event->opening || a_event->menuName == RE::HUDMenu::MENU_NAME)) {
						// Defer one frame so UIManager finishes updating menuStack/pause counters before flushing.
						const std::uint64_t gen = g_sessionGeneration.load(std::memory_order_acquire);
						if (const auto* tasks = SKSE::GetTaskInterface()) {
							tasks->AddTask([gen]() {
								try {
									FlushPendingHudNotifications(gen);
								} catch (...) {
								}
							});
						} else {
							FlushPendingHudNotifications(gen);
						}
					}
				} catch (...) {
				}

				return RE::BSEventNotifyControl::kContinue;
			}
		};

		[[nodiscard]] std::string ResolveAndLogBrokenNavmeshDetails(
			std::uint32_t    a_formId,
			std::string_view a_reason,
			bool             a_isStartupPhase = false)
		{
			std::string winningPlugin;
			if (a_formId == 0) {
				return winningPlugin;
			}

			const std::string safeReason = NavmeshGuard::SanitizeLogField(a_reason.empty() ? "null BSNavmeshInfo" : a_reason);
			if (const auto* form = RE::TESForm::LookupByID(a_formId)) {
				if (const auto* lastFile = form->GetFile(-1)) {
					winningPlugin.assign(lastFile->GetFilename());
				}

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
						"NavmeshInfoCrashFix: broken NavMesh 0x{:08X} details ({}, cell=0x{:08X}, cellName=\"{}\", cellEditorID=\"{}\"{}{}, deleted={}, reason=\"{}\").",
						a_formId,
						pluginInfo,
						cellId,
						cellName.empty() ? "<unnamed>" : cellName,
						cellEditorId.empty() ? "<none>" : cellEditorId,
						exteriorInfo,
						localIdInfo,
						form->IsDeleted() ? "true" : "false",
						safeReason);
				} else {
					SKSE::log::warn(
						"NavmeshInfoCrashFix: broken NavMesh 0x{:08X} details ({}{}, formType={}, deleted={}, reason=\"{}\").",
						a_formId,
						pluginInfo,
						localIdInfo,
						static_cast<std::uint32_t>(form->GetFormType()),
						form->IsDeleted() ? "true" : "false",
						safeReason);
				}

				if (VisualDebugger::IsEnabled()) {
					if (const auto* navMeshForm = form->As<RE::NavMesh>()) {
						VisualDebugger::FindingRecord rec{};
						rec.kind = VisualDebugger::FindingKind::kBrokenNavmesh;
						rec.navmeshFormId = a_formId;
						rec.reason = safeReason;
						PopulateCellMetadata(navMeshForm, rec);
						if (rec.pluginName.empty()) {
							rec.pluginName = safeWinning;
						}
						// If no earlier pre-neutralization snapshot was stored (e.g. runtime null BSNavmeshInfo),
						// capture current resident geometry cleanly on the main thread.
						rec.geometry = CaptureNavmeshGeometry(static_cast<const RE::BSNavmesh*>(navMeshForm));
						VisualDebugger::RegisterBrokenNavmeshFinding(std::move(rec), a_isStartupPhase);
					}
				}
			} else {
				SKSE::log::warn(
					"NavmeshInfoCrashFix: broken NavMesh 0x{:08X} could not be resolved in TESForm lookup table (transient or unloaded form, reason=\"{}\").",
					a_formId,
					safeReason);
			}

			auto&            state = State();
			std::scoped_lock lock{ state.reportMutex };
			state.reportedTracker.MarkLogResolved(a_formId);
			return winningPlugin;
		}

		__declspec(noinline) void ResolveAndNotifyOnMainThread(
			std::uint32_t a_formId,
			bool          a_resolveLog,
			bool          a_notifyHud,
			std::uint64_t a_generation,
			std::string   a_reason) noexcept
		{
			try {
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
					if (a_resolveLog) {
						winningPlugin = ResolveAndLogBrokenNavmeshDetails(a_formId, a_reason, false);
					} else if (const auto* form = RE::TESForm::LookupByID(a_formId)) {
						if (const auto* lastFile = form->GetFile(-1)) {
							winningPlugin.assign(lastFile->GetFilename());
						}
					}
				}

				if (a_notifyHud) {
					EnqueueOrShowHudNotification(
						NavmeshGuard::FormatHudNotificationWithReason(a_formId, winningPlugin, a_reason),
						a_generation);
				}
			} catch (...) {
			}
		}

		// When a_reason is empty, resolves the quarantine reason inside reportMutex after
		// tlsCache misses so hot callers never double-lock or allocate outside try/catch.
		__declspec(noinline) void ReportBrokenNavmesh(
			RE::BSNavmesh*   a_navmesh,
			std::string_view a_source,
			std::string_view a_reason = "null BSNavmeshInfo",
			std::uint32_t    a_formIdOverride = 0) noexcept
		{
			try {
				if (g_reportingSaturated.load(std::memory_order_relaxed)) [[unlikely]] {
					return;
				}

				const std::uint32_t formId = (a_formIdOverride != 0) ?
				                                 a_formIdOverride :
				                                 (a_navmesh ? a_navmesh->QNavmeshID() : 0);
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
				std::string                               resolvedReason;
				{
					std::scoped_lock lock{ state.reportMutex };
					decision = state.reportedTracker.RecordDetection(formId);
					generationInsideLock = g_sessionGeneration.load(std::memory_order_acquire);
					g_reportingSaturated.store(state.reportedTracker.IsSaturated(), std::memory_order_release);
					if (decision.shouldLog || decision.shouldNotifyHud) {
						if (!a_reason.empty()) {
							resolvedReason.assign(a_reason);
						} else if (const auto it = state.quarantineReasons.find(formId); it != state.quarantineReasons.end()) {
							resolvedReason = it->second;
						} else {
							resolvedReason = "quarantined NavMesh";
						}
					}
				}
				tlsCache.Record(generationInsideLock, formId);

				if (!decision.shouldLog && !decision.shouldNotifyHud) {
					return;
				}

				const std::string safeReason = NavmeshGuard::SanitizeLogField(resolvedReason.empty() ? "null BSNavmeshInfo" : resolvedReason);
				if (decision.logLimitReachedNow) {
					SKSE::log::warn(
						"NavmeshInfoCrashFix: unique broken-navmesh log limit ({}) reached; crashes continue to be prevented without further FormID log expansion.",
						NavmeshGuard::ReportedNavmeshTracker::kMaxLoggedIds);
				} else if (decision.shouldLog) {
					if (a_navmesh == nullptr && formId == 0) {
						SKSE::log::warn(
							"NavmeshInfoCrashFix: intercepted null/broken navmesh reference (source={}, ptr=0x0, reason=\"{}\"); suppressing crash.",
							a_source,
							safeReason);
					} else {
						SKSE::log::warn(
							"NavmeshInfoCrashFix: intercepted broken BSNavmesh (formID=0x{:08X}, source={}, ptr=0x{:X}, reason=\"{}\"); suppressing crash.",
							formId,
							a_source,
							reinterpret_cast<std::uintptr_t>(a_navmesh),
							safeReason);
					}
				}

				const bool resolveLog = (formId != 0 && decision.shouldLog && !decision.logLimitReachedNow);
				if (resolveLog || decision.shouldNotifyHud) {
					if (const auto* tasks = SKSE::GetTaskInterface()) {
						tasks->AddTask([formId, resolveLog, notifyHud = decision.shouldNotifyHud, generationInsideLock, reasonStr = std::move(resolvedReason)]() mutable {
							ResolveAndNotifyOnMainThread(formId, resolveLog, notifyHud, generationInsideLock, std::move(reasonStr));
						});
					} else {
						SKSE::log::warn("NavmeshInfoCrashFix: SKSE TaskInterface unavailable; cannot dispatch plugin lookup or HUD notification.");
					}
				}
			} catch (...) {
				// Never allow exceptions to unwind across raw call/branch hooks into engine code.
			}
		}

		inline void ReportQuarantinedNavmesh(
			RE::BSNavmesh*   a_navmesh,
			std::uint32_t    a_formId,
			std::string_view a_source) noexcept
		{
			ReportBrokenNavmesh(a_navmesh, a_source, std::string_view{}, a_formId);
		}

		[[nodiscard]] bool IsUsableNavmesh(RE::BSNavmesh* a_navmesh, GetNavmeshInfoFn* a_getInfoFn, std::string_view a_source) noexcept
		{
			if (!a_navmesh) [[unlikely]] {
				ReportBrokenNavmesh(nullptr, a_source, "null BSNavmeshInfo");
				return false;
			}
			const std::uint32_t formId = a_navmesh->QNavmeshID();
			if (IsNavmeshQuarantined(formId)) [[unlikely]] {
				ReportQuarantinedNavmesh(a_navmesh, formId, a_source);
				return false;
			}
			if (const auto headerDefect = CheckNavmeshHeaderFast(a_navmesh); headerDefect != NavmeshGuard::NavmeshHeaderDefect::kNone) [[unlikely]] {
				ReportBrokenNavmesh(a_navmesh, a_source, NavmeshGuard::NavmeshHeaderDefectLabel(headerDefect), formId);
				return false;
			}
			if (a_getInfoFn && a_getInfoFn(a_navmesh) != nullptr) [[likely]] {
				return true;
			}
			ReportBrokenNavmesh(a_navmesh, a_source, "null BSNavmeshInfo", formId);
			return false;
		}

		template <std::atomic<GetNavmeshInfoFn*>* OrigSlot>
		RE::BSNavmeshInfo* SafeGetNavmeshInfo_Bfs(RE::BSNavmesh* a_navmesh) noexcept
		{
			if (a_navmesh) [[likely]] {
				const std::uint32_t formId = a_navmesh->QNavmeshID();
				if (IsNavmeshQuarantined(formId)) [[unlikely]] {
					ReportQuarantinedNavmesh(a_navmesh, formId, "BFS");
					return EmptyNavmeshInfo();
				}
				if (const auto headerDefect = CheckNavmeshHeaderFast(a_navmesh); headerDefect != NavmeshGuard::NavmeshHeaderDefect::kNone) [[unlikely]] {
					ReportBrokenNavmesh(a_navmesh, "BFS", NavmeshGuard::NavmeshHeaderDefectLabel(headerDefect), formId);
					return EmptyNavmeshInfo();
				}
				if (const auto orig = OrigSlot->load(std::memory_order_relaxed)) [[likely]] {
					if (auto* info = orig(a_navmesh)) [[likely]] {
						return info;
					}
				}
			}

			ReportBrokenNavmesh(a_navmesh, "BFS", "null BSNavmeshInfo");
			return EmptyNavmeshInfo();
		}

		template <class Array>
		inline void PruneNullNavmeshInfos(Array& a_out)
		{
			const auto getInfoFn = g_getNavmeshInfo.load(std::memory_order_relaxed);
			(void)NavmeshGuard::CompactValidEntries(
				a_out,
				[getInfoFn](const RE::BSTSmartPointer<RE::BSNavmesh>& a_entry) noexcept {
					return IsUsableNavmesh(a_entry.get(), getInfoFn, "Collection");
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
					return IsUsableNavmesh(bsNavmesh, getInfoFn, "Obstacle");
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

		template <std::size_t Index>
		void* Hook_GetOrCreateObstacleTaskData(void* a_manager, RE::BSNavmeshInfo* a_info) noexcept
		{
			if (!a_manager) [[unlikely]] {
				return nullptr;
			}
			if (!a_info || a_info == EmptyNavmeshInfo()) [[unlikely]] {
				ReportBrokenNavmesh(nullptr, "ObstacleTask", "null BSNavmeshInfo passed to NavMeshObstacleManager");
				return nullptr;
			}
			if (IsNavmeshQuarantined(a_info->navMeshID)) [[unlikely]] {
				ReportQuarantinedNavmesh(a_info->navMesh, a_info->navMeshID, "ObstacleTask");
				return nullptr;
			}
			if (const auto orig = g_obstacleTaskLookupOrigs[Index].load(std::memory_order_relaxed)) [[likely]] {
				return orig(a_manager, a_info);
			}
			return nullptr;
		}

		template <std::size_t Index>
		void Hook_QueueObstacleUpdate(void* a_taskData, void* a_obstacleDataPtr, std::uint32_t a_opFlag) noexcept
		{
			if (!a_taskData) [[unlikely]] {
				return;
			}
			if (const auto orig = g_obstacleTaskQueueOrigs[Index].load(std::memory_order_relaxed)) [[likely]] {
				orig(a_taskData, a_obstacleDataPtr, a_opFlag);
			}
		}

		template <class Array>
		[[nodiscard]] Array* ExtractInfoOutputArray(void* a_outWrapper) noexcept
		{
			if (!a_outWrapper) {
				return nullptr;
			}
			if (g_isSE.load(std::memory_order_relaxed)) {
				const auto* level1 = *reinterpret_cast<Array* const* const*>(a_outWrapper);
				return level1 ? *level1 : nullptr;
			}
			return *reinterpret_cast<Array* const*>(a_outWrapper);
		}

		template <class Array>
		inline void PruneNullAndQuarantinedInfos(Array& a_out)
		{
			const RE::BSNavmeshInfo* emptySentinel = EmptyNavmeshInfo();
			(void)NavmeshGuard::CompactValidEntries(
				a_out,
				[emptySentinel](const RE::BSNavmeshInfo* a_info) noexcept {
					if (!a_info || a_info == emptySentinel) [[unlikely]] {
						ReportBrokenNavmesh(nullptr, "InfoCollection", "null BSNavmeshInfo pushed by cell collector");
						return false;
					}
					if (IsNavmeshQuarantined(a_info->navMeshID)) [[unlikely]] {
						ReportQuarantinedNavmesh(a_info->navMesh, a_info->navMeshID, "InfoCollection");
						return false;
					}
					return true;
				});
		}

		template <class Array, auto* OrigArray, std::size_t Index>
		bool Hook_CollectInfos(const void* a_cellNavMeshes, void* a_outWrapper)
		{
			const auto orig = (*OrigArray)[Index].load(std::memory_order_relaxed);
			const bool ok = orig ? orig(a_cellNavMeshes, a_outWrapper) : false;
			if (auto* outArray = ExtractInfoOutputArray<Array>(a_outWrapper); outArray && !outArray->empty()) {
				PruneNullAndQuarantinedInfos(*outArray);
				if (outArray->empty()) [[unlikely]] {
					return false;
				}
			}
			return ok;
		}

		void Hook_LoadNVNM(RE::BSNavmesh* a_navmesh, void* a_stream) noexcept
		{
			if (const auto orig = g_loadNvnmOrig.load(std::memory_order_relaxed)) {
				orig(a_navmesh, a_stream);
			}
			if (!a_navmesh) {
				return;
			}
			try {
				const std::uint32_t formId = a_navmesh->QNavmeshID();
				const bool          isDataLoaded = g_dataLoaded.load(std::memory_order_acquire);
				if (!isDataLoaded && formId != 0) {
					RecordStartupLoadedNavmeshId(formId);
				}

				const auto res = ValidateBSNavmesh(a_navmesh);
				if (res.IsValid()) {
					// A later plugin in load order cleanly overrode or repaired an earlier corrupt NAVM.
					ClearNavmeshQuarantine(formId);

					// For lazily loaded cells after kDataLoaded, surgically disconnect any portals
					// pointing to null FormIDs or already-quarantined NavMeshes (100% lock-free).
					if (isDataLoaded && g_repairBrokenPortals.load(std::memory_order_acquire)) {
						auto&       tris = a_navmesh->triangles;
						const auto& extraEdges = a_navmesh->extraEdgeInfo;
						if (tris.data() && !tris.empty() && extraEdges.data() && !extraEdges.empty()) {
							(void)NavmeshGuard::SanitizeNavmeshPortalEdges(
								tris.size(),
								[&tris](std::size_t a_i) noexcept {
									const auto& t = tris[static_cast<std::uint32_t>(a_i)];
									return NavmeshGuard::NavmeshTriangleData{
										{ t.vertices[0], t.vertices[1], t.vertices[2] },
										{ t.triangles[0], t.triangles[1], t.triangles[2] },
										t.triangleFlags.underlying()
									};
								},
								extraEdges.size(),
								[&extraEdges](std::size_t a_i) noexcept {
									const auto& e = extraEdges[static_cast<std::uint32_t>(a_i)];
									return NavmeshGuard::NavmeshEdgePortalEntry{
										e.type.underlying(),
										e.portal.otherMeshID,
										e.portal.triangle
									};
								},
								[](std::uint32_t a_targetId, std::uint16_t) noexcept -> std::string_view {
									if (a_targetId == 0) {
										return "null target FormID";
									}
									if (IsNavmeshQuarantined(a_targetId)) {
										return "quarantined target NavMesh";
									}
									return {};
								},
								[&tris](std::size_t a_triIdx, std::uint8_t a_edge) noexcept {
									auto& t = tris[static_cast<std::uint32_t>(a_triIdx)];
									static_assert(sizeof(t.triangleFlags) == sizeof(std::uint16_t));
									static_assert(std::is_trivially_copyable_v<decltype(t.triangleFlags)>);
									const std::uint16_t clearedFlags = static_cast<std::uint16_t>(
										t.triangleFlags.underlying() & ~static_cast<std::uint16_t>(1u << a_edge));
									std::memcpy(std::addressof(t.triangleFlags), &clearedFlags, sizeof(clearedFlags));
									t.triangles[a_edge] = NavmeshGuard::kNoNeighborTriangle;
								},
								[a_navmesh, formId](const NavmeshGuard::RepairedPortalEdge& a_repaired, std::string_view a_reason) {
									SKSE::log::warn(
										"NavmeshInfoCrashFix: disconnected broken portal edge on lazily loaded NavMesh 0x{:08X} (tri={}, edge={}, extraInfo={}, targetNavMesh=0x{:08X}, targetTri={}, reason=\"{}\").",
										formId,
										a_repaired.triangleIndex,
										a_repaired.edgeIndex,
										a_repaired.extraInfoIndex,
										a_repaired.targetMeshId,
										a_repaired.targetTriangle,
										a_reason);
									if (!VisualDebugger::IsEnabled()) {
										return;
									}
									const auto portalGeom = CapturePortalEdgeGeometry(a_navmesh, a_repaired.triangleIndex, a_repaired.edgeIndex);
									if (const auto* tasks = SKSE::GetTaskInterface()) {
										std::string reasonCopy(a_reason);
										tasks->AddTask([formId, repaired = a_repaired, reasonCopy = std::move(reasonCopy), portalGeom]() mutable {
											try {
												VisualDebugger::FindingRecord rec{};
												rec.kind = VisualDebugger::FindingKind::kBrokenPortal;
												rec.navmeshFormId = formId;
												rec.sourceTriangle = static_cast<std::uint16_t>(repaired.triangleIndex);
												rec.portalEdgeIndex = repaired.edgeIndex;
												rec.targetNavmeshId = repaired.targetMeshId;
												rec.targetTriangle = repaired.targetTriangle;
												rec.reason = std::move(reasonCopy);
												rec.geometry = portalGeom;
												if (const auto* f = RE::TESForm::LookupByID<RE::NavMesh>(formId)) {
													PopulateCellMetadata(f, rec);
												}
												VisualDebugger::RegisterBrokenPortalFinding(std::move(rec), false);
											} catch (...) {
											}
										});
									}
								});
						}
					}
					return;
				}

				// Capture finite 3D bounds/triangle BEFORE neutralization strips indices and meshGrid.
				if (VisualDebugger::IsEnabled()) {
					VisualDebugger::RecordGeometrySnapshot(
						formId,
						CaptureNavmeshGeometry(a_navmesh, res.PreferredTriangleIndex().value_or((std::numeric_limits<std::size_t>::max)())));
				}

				// Neutralize corrupt grid immediately so even an OOM during formatting cannot leave it active.
				NeutralizeCorruptNavmesh(a_navmesh);
				std::string reason;
				try {
					reason = res.FormatReason();
				} catch (...) {
					reason.assign(res.DefectLabel());
				}
				SetNavmeshQuarantined(formId, reason);

				if (!isDataLoaded) {
					RecordPendingLoadFinding(formId, reason);
				} else {
					ReportBrokenNavmesh(a_navmesh, "LoadNVNM", reason, formId);
				}
			} catch (...) {
				// Never allow C++ exceptions to unwind across raw call hooks into engine code.
			}
		}

		template <bool HasExplicitTriangle>
		[[nodiscard]] inline RE::BSPathingLocation* ConstructPathingLocationSafe(
			RE::BSPathingLocation* a_this,
			const RE::NiPoint3*    a_loc,
			RE::BSNavmeshInfo*     a_info,
			std::uint16_t          a_triangle) noexcept
		{
			if (!a_this) [[unlikely]] {
				return nullptr;
			}

			RE::BSNavmeshInfo* effectiveInfo = a_info;
			if (!effectiveInfo || effectiveInfo == EmptyNavmeshInfo()) [[unlikely]] {
				ReportBrokenNavmesh(nullptr, "PathingLocation", "null BSNavmeshInfo passed to BSPathingLocation");
				effectiveInfo = nullptr;
			} else if (IsNavmeshQuarantined(effectiveInfo->navMeshID)) [[unlikely]] {
				ReportQuarantinedNavmesh(
					effectiveInfo->navMesh,
					effectiveInfo->navMeshID,
					"PathingLocation");
				effectiveInfo = nullptr;
			} else {
				if constexpr (HasExplicitTriangle) {
					if (const auto chainedB = g_pathingCtorBOrig.load(std::memory_order_relaxed)) [[unlikely]] {
						return chainedB(a_this, a_loc, effectiveInfo, a_triangle);
					}
				} else {
					if (const auto chainedA = g_pathingCtorAOrig.load(std::memory_order_relaxed)) [[unlikely]] {
						return chainedA(a_this, a_loc, effectiveInfo);
					}
				}
			}

			a_this->location = a_loc ? *a_loc : RE::NiPoint3{};
			a_this->navMeshInfo = effectiveInfo;
			a_this->navMeshInfoArray = nullptr;

			// Raw placement mirrors engine ctor: target memory is uninitialized (never DecRef prior garbage).
			RE::BSPathingCell* cellPtr = effectiveInfo ? effectiveInfo->pathingCell.get() : nullptr;
			static_assert(sizeof(a_this->pathingCell) == sizeof(cellPtr));
			std::memcpy(std::addressof(a_this->pathingCell), &cellPtr, sizeof(cellPtr));
			if (cellPtr) {
				cellPtr->IncRef();
			}

			if constexpr (HasExplicitTriangle) {
				a_this->triangle = effectiveInfo ? a_triangle : NavmeshGuard::kNoNeighborTriangle;
			} else {
				a_this->triangle = NavmeshGuard::kNoNeighborTriangle;
			}
			a_this->flags = 1;
			a_this->clientData = 0;
			return a_this;
		}

		RE::BSPathingLocation* SafePathingLocationCtorA(
			RE::BSPathingLocation* a_this,
			const RE::NiPoint3*    a_loc,
			RE::BSNavmeshInfo*     a_info) noexcept
		{
			return ConstructPathingLocationSafe<false>(
				a_this,
				a_loc,
				a_info,
				NavmeshGuard::kNoNeighborTriangle);
		}

		RE::BSPathingLocation* SafePathingLocationCtorB(
			RE::BSPathingLocation* a_this,
			const RE::NiPoint3*    a_loc,
			RE::BSNavmeshInfo*     a_info,
			std::uint16_t          a_triangle) noexcept
		{
			return ConstructPathingLocationSafe<true>(
				a_this,
				a_loc,
				a_info,
				a_triangle);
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
			const std::array<std::uintptr_t, 33> ownCallbacks{
				reinterpret_cast<std::uintptr_t>(&SafeGetNavmeshInfo_Bfs<&g_scrapBfsOrig>),
				reinterpret_cast<std::uintptr_t>(&SafeGetNavmeshInfo_Bfs<&g_arrayBfsOrig>),
				reinterpret_cast<std::uintptr_t>(&Hook_CollectNavmeshes<RE::BSScrapArray<RE::BSTSmartPointer<RE::BSNavmesh>>, &g_collectScrapOrig>),
				reinterpret_cast<std::uintptr_t>(&Hook_CollectNavmeshes<RE::BSTArray<RE::BSTSmartPointer<RE::BSNavmesh>>, &g_collectArrayOrig>),
				reinterpret_cast<std::uintptr_t>(&Hook_CollectObstacleNavmeshes<0>),
				reinterpret_cast<std::uintptr_t>(&Hook_CollectObstacleNavmeshes<1>),
				reinterpret_cast<std::uintptr_t>(&Hook_CollectObstacleNavmeshes<2>),
				reinterpret_cast<std::uintptr_t>(&Hook_CollectObstacleNavmeshes<3>),
				reinterpret_cast<std::uintptr_t>(&Hook_CollectInfos<RE::BSScrapArray<RE::BSNavmeshInfo*>, &g_collectScrapInfoOrigs, 0>),
				reinterpret_cast<std::uintptr_t>(&Hook_CollectInfos<RE::BSScrapArray<RE::BSNavmeshInfo*>, &g_collectScrapInfoOrigs, 1>),
				reinterpret_cast<std::uintptr_t>(&Hook_CollectInfos<RE::BSTArray<RE::BSNavmeshInfo*>, &g_collectArrayInfoOrigs, 0>),
				reinterpret_cast<std::uintptr_t>(&Hook_CollectInfos<RE::BSTArray<RE::BSNavmeshInfo*>, &g_collectArrayInfoOrigs, 1>),
				reinterpret_cast<std::uintptr_t>(&Hook_LoadNVNM),
				reinterpret_cast<std::uintptr_t>(&SafePathingLocationCtorA),
				reinterpret_cast<std::uintptr_t>(&SafePathingLocationCtorB),
				reinterpret_cast<std::uintptr_t>(&Hook_GetOrCreateObstacleTaskData<0>),
				reinterpret_cast<std::uintptr_t>(&Hook_GetOrCreateObstacleTaskData<1>),
				reinterpret_cast<std::uintptr_t>(&Hook_GetOrCreateObstacleTaskData<2>),
				reinterpret_cast<std::uintptr_t>(&Hook_GetOrCreateObstacleTaskData<3>),
				reinterpret_cast<std::uintptr_t>(&Hook_GetOrCreateObstacleTaskData<4>),
				reinterpret_cast<std::uintptr_t>(&Hook_GetOrCreateObstacleTaskData<5>),
				reinterpret_cast<std::uintptr_t>(&Hook_GetOrCreateObstacleTaskData<6>),
				reinterpret_cast<std::uintptr_t>(&Hook_GetOrCreateObstacleTaskData<7>),
				reinterpret_cast<std::uintptr_t>(&Hook_GetOrCreateObstacleTaskData<8>),
				reinterpret_cast<std::uintptr_t>(&Hook_QueueObstacleUpdate<0>),
				reinterpret_cast<std::uintptr_t>(&Hook_QueueObstacleUpdate<1>),
				reinterpret_cast<std::uintptr_t>(&Hook_QueueObstacleUpdate<2>),
				reinterpret_cast<std::uintptr_t>(&Hook_QueueObstacleUpdate<3>),
				reinterpret_cast<std::uintptr_t>(&Hook_QueueObstacleUpdate<4>),
				reinterpret_cast<std::uintptr_t>(&Hook_QueueObstacleUpdate<5>),
				reinterpret_cast<std::uintptr_t>(&Hook_QueueObstacleUpdate<6>),
				reinterpret_cast<std::uintptr_t>(&Hook_QueueObstacleUpdate<7>),
				reinterpret_cast<std::uintptr_t>(&Hook_QueueObstacleUpdate<8>),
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
			constexpr int kMaxRelayHops = 8;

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
			NavmeshGuard::CallSiteInspection resolved = a_inspection;
			if (resolved.kind == NavmeshGuard::CallSiteMatchKind::kChainedIndirectSlot) {
				if (!QueryCommittedRegion(resolved.target, kReadableMask, sizeof(std::uintptr_t)).has_value()) {
					SKSE::log::error(
						"{}: existing {} indirect relay slot 0x{:X} at 0x{:X} is unreadable; aborting.",
						a_label,
						a_kind,
						resolved.target,
						a_patchSite);
					return std::nullopt;
				}
				std::uintptr_t indirectDest = 0;
				std::memcpy(&indirectDest, reinterpret_cast<const void*>(resolved.target), sizeof(indirectDest));
				resolved = { NavmeshGuard::CallSiteMatchKind::kChainedTarget, indirectDest };
			}

			if (resolved.kind == NavmeshGuard::CallSiteMatchKind::kMismatch) {
				SKSE::log::error(
					"{}: {} signature verification failed at 0x{:X} (+0x{:X}); aborting.",
					a_label,
					a_kind,
					a_patchSite,
					a_offset);
				return std::nullopt;
			}
			if (resolved.kind == NavmeshGuard::CallSiteMatchKind::kChainedTarget) {
				if (!IsValidChainedCodeTarget(resolved.target)) {
					SKSE::log::error(
						"{}: existing {} target 0x{:X} at 0x{:X} is not valid executable code; aborting.",
						a_label,
						a_kind,
						resolved.target,
						a_patchSite);
					return std::nullopt;
				}
				SKSE::log::info(
					"{}: detected existing {} hook chain at 0x{:X} -> 0x{:X}; chaining cleanly.",
					a_label,
					a_kind,
					a_patchSite,
					resolved.target);
			}
			return PreparedPatchTarget{
				a_patchSite,
				a_offset,
				resolved.target,
				resolved.kind == NavmeshGuard::CallSiteMatchKind::kChainedTarget,
				a_label
			};
		}

		struct CallerPatchSpec
		{
			REL::VariantID   callerId;
			std::size_t      offsetSe1597;
			std::size_t      offsetAe161170;
			std::size_t      offsetAe17104;
			std::string_view label;
		};

		[[nodiscard]] std::optional<std::size_t> KnownCallerPatchOffset(const CallerPatchSpec& a_spec) noexcept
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

		[[nodiscard]] std::optional<PreparedPatchTarget> PrepareCallerSite(
			const CallerPatchSpec& a_spec,
			std::uintptr_t         a_expectedTarget,
			std::size_t            a_scanStart,
			std::size_t            a_scanSize,
			std::string_view       a_kind)
		{
			const auto callerAddr = REL::Relocation<std::uintptr_t>{ a_spec.callerId }.address();
			if (!callerAddr) {
				SKSE::log::error("{}: failed to resolve {} caller function address.", a_spec.label, a_kind);
				return std::nullopt;
			}

			if (const auto knownOffset = KnownCallerPatchOffset(a_spec)) {
				const std::uintptr_t siteAddr = callerAddr + *knownOffset;
				if (!QueryCommittedRegion(siteAddr, kReadableExecMask, 5).has_value()) {
					SKSE::log::error("{}: {} site 0x{:X} is not readable executable memory; aborting.", a_spec.label, a_kind, siteAddr);
					return std::nullopt;
				}
				const std::span<const std::byte> siteBytes{
					reinterpret_cast<const std::byte*>(siteAddr),
					5
				};
				const auto inspection = NavmeshGuard::InspectCallTargetSite(
					siteBytes,
					siteAddr,
					a_expectedTarget);
				return ValidateInspectionForChaining(inspection, siteAddr, *knownOffset, a_spec.label, a_kind);
			}

			const std::uintptr_t scanBase = callerAddr + a_scanStart;
			const auto           remaining = QueryCommittedRegion(scanBase, kReadableExecMask, 5);
			if (!remaining.has_value()) {
				SKSE::log::error("{}: {} fallback scan window at 0x{:X} is unreadable; aborting.", a_spec.label, a_kind, scanBase);
				return std::nullopt;
			}

			const std::span<const std::byte> codeWindow{
				reinterpret_cast<const std::byte*>(scanBase),
				(std::min)(a_scanSize, *remaining)
			};

			const auto relInWindow = NavmeshGuard::FindUniqueCallTargetSite(
				codeWindow,
				scanBase,
				a_expectedTarget);
			if (!relInWindow.has_value()) {
				SKSE::log::error(
					"{}: unique {} call site not found under 0x{:X}; aborting.",
					a_spec.label,
					a_kind,
					callerAddr);
				return std::nullopt;
			}

			const std::size_t funcOffset = a_scanStart + *relInWindow;
			return PreparedPatchTarget{
				callerAddr + funcOffset,
				funcOffset,
				a_expectedTarget,
				false,
				a_spec.label
			};
		}

		[[nodiscard]] std::optional<PreparedPatchTarget> PrepareLeafFunctionHook(
			REL::VariantID             a_funcId,
			std::span<const std::byte> a_expectedPrologue,
			std::string_view           a_label)
		{
			const auto entryAddr = REL::Relocation<std::uintptr_t>{ a_funcId }.address();
			if (!entryAddr) {
				SKSE::log::error("{}: failed to resolve leaf function entry address.", a_label);
				return std::nullopt;
			}
			const std::size_t requiredBytes = (std::max)(a_expectedPrologue.size(), std::size_t{ 16 });
			if (!QueryCommittedRegion(entryAddr, kReadableExecMask, requiredBytes).has_value()) {
				SKSE::log::error("{}: leaf function entry 0x{:X} is not readable executable memory; aborting.", a_label, entryAddr);
				return std::nullopt;
			}
			const std::span<const std::byte> entryBytes{
				reinterpret_cast<const std::byte*>(entryAddr),
				requiredBytes
			};
			const auto inspection = NavmeshGuard::InspectLeafFunctionEntry(entryBytes, entryAddr, a_expectedPrologue);
			return ValidateInspectionForChaining(inspection, entryAddr, 0, a_label, "leaf constructor");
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
				const std::uintptr_t siteAddr = funcAddr + *knownOffset;
				if (!QueryCommittedRegion(siteAddr, kReadableExecMask, 10).has_value()) {
					SKSE::log::error("{}: BFS call site 0x{:X} is not readable executable memory; aborting.", a_label, siteAddr);
					return std::nullopt;
				}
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

			// Bounded fallback scan for unlisted SE/AE builds; clamped to committed region and 0xCC padding.
			const bool           isSe = REL::Module::IsSE();
			const std::size_t    scanStart = 0x300;
			const std::size_t    scanSize = isSe ? 0x400 : 0x580;
			const std::uintptr_t scanBase = funcAddr + scanStart;
			const auto           remaining = QueryCommittedRegion(scanBase, kReadableExecMask, 10);
			if (!remaining.has_value()) {
				SKSE::log::error("{}: BFS fallback scan window at 0x{:X} is unreadable; aborting.", a_label, scanBase);
				return std::nullopt;
			}
			const std::span<const std::byte> codeWindow{
				reinterpret_cast<const std::byte*>(scanBase),
				(std::min)(scanSize, *remaining)
			};

			if (const auto relInWindow = NavmeshGuard::FindUniqueBfsGetNavmeshInfoCall(
					codeWindow,
					scanBase,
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
					scanBase)) {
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
			if (!QueryCommittedRegion(thunkAddr, kReadableExecMask, kThunkSize).has_value()) {
				SKSE::log::error("{}: wrapper thunk 0x{:X} is not readable executable memory; aborting.", a_label, thunkAddr);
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

		template <class Array, auto* OrigArray, std::size_t... Indices>
		void CommitInfoCollectorHooks(
			const std::array<PreparedPatchTarget, sizeof...(Indices)>& a_hooks,
			std::string_view                                           a_description,
			std::index_sequence<Indices...>)
		{
			(CommitPatchHook(
				 a_hooks[Indices],
				 PatchKind::kCall,
				 (*OrigArray)[Indices],
				 &Hook_CollectInfos<Array, OrigArray, Indices>,
				 a_description),
			 ...);
		}

		template <std::size_t... Indices>
		void CommitObstacleTaskPairHooks(
			const std::array<PreparedPatchTarget, sizeof...(Indices)>& a_lookupHooks,
			const std::array<PreparedPatchTarget, sizeof...(Indices)>& a_queueHooks,
			std::index_sequence<Indices...>)
		{
			(CommitPatchHook(
				 a_lookupHooks[Indices],
				 PatchKind::kCall,
				 g_obstacleTaskLookupOrigs[Indices],
				 &Hook_GetOrCreateObstacleTaskData<Indices>,
				 "obstacle task null-info guard"),
			 ...);
			(CommitPatchHook(
				 a_queueHooks[Indices],
				 PatchKind::kCall,
				 g_obstacleTaskQueueOrigs[Indices],
				 &Hook_QueueObstacleUpdate<Indices>,
				 "obstacle task null-target guard"),
			 ...);
		}

		template <class FnPtr, class HookFn>
		void CommitLeafBranchHook(
			const PreparedPatchTarget& a_hook,
			std::atomic<FnPtr*>&       a_origSlot,
			HookFn*                    a_hookFn,
			std::string_view           a_description)
		{
			a_origSlot.store(
				a_hook.chained ? reinterpret_cast<FnPtr*>(a_hook.expectedTarget) : nullptr,
				std::memory_order_release);
			// Leaf constructors have 2+2+3=7 bytes across the first three instructions; skip the 5-byte boundary
			// assert and pad bytes +5..+7 with 2 NOPs when unchained because HookFn never jumps to patchSite+5.
			auto& trampoline = SKSE::GetTrampoline();
			(void)trampoline.write_branch<5>(a_hook.patchSite, a_hookFn, true);
			if (!a_hook.chained) {
				static constexpr std::array<std::byte, 2> kNop2{ std::byte{ 0x90 }, std::byte{ 0x90 } };
				REL::safe_write(a_hook.patchSite + 5, kNop2.data(), kNop2.size());
			}
			SKSE::log::info(
				"{}: installed {} at 0x{:X}{}.",
				a_hook.label,
				a_description,
				a_hook.patchSite,
				a_hook.chained ? " (chained)" : "");
		}

		void RunStartupNavmeshScanAndFlushFindings() noexcept
		{
			try {
				auto& state = State();

				std::vector<PendingLoadFinding> pending;
				std::vector<std::uint32_t>      startupLoadedIds;
				{
					std::scoped_lock lock{ state.reportMutex };
					pending.swap(state.pendingLoadFindings);
					startupLoadedIds.swap(state.startupLoadedNavmeshIds);
				}

				const bool                        scanEnabled = g_startupScanEnabled.load(std::memory_order_acquire);
				const bool                        notifyHud = g_startupScanNotifyHud.load(std::memory_order_acquire);
				std::size_t                       scannedCount = 0;
				std::unordered_set<std::uint32_t> countedBrokenIds;

				auto recordAndLogStartupFinding = [&](std::uint32_t a_formId, std::string_view a_reason) {
					if (a_formId != 0) {
						countedBrokenIds.insert(a_formId);
					}
					NavmeshGuard::BrokenNavmeshReportDecision decision{};
					{
						std::scoped_lock lock{ state.reportMutex };
						decision = state.reportedTracker.RecordDetection(a_formId);
						g_reportingSaturated.store(state.reportedTracker.IsSaturated(), std::memory_order_release);
					}
					if (!decision.shouldLog && !decision.shouldNotifyHud) {
						return;
					}
					if (decision.logLimitReachedNow) {
						SKSE::log::warn(
							"NavmeshInfoCrashFix: unique broken-navmesh log limit ({}) reached; startup scan continues quarantining without further FormID log expansion.",
							NavmeshGuard::ReportedNavmeshTracker::kMaxLoggedIds);
						return;
					}
					std::string winningPlugin;
					if (decision.shouldLog) {
						winningPlugin = ResolveAndLogBrokenNavmeshDetails(a_formId, a_reason, true);
					}
					if (!scanEnabled && notifyHud && decision.shouldNotifyHud) {
						EnqueueStartupHudNotification(
							NavmeshGuard::FormatHudNotificationWithReason(a_formId, winningPlugin, a_reason));
					}
				};

				for (const auto& finding : pending) {
					if (const auto* form = RE::TESForm::LookupByID(finding.formId); form && form->IsDeleted()) {
						continue;
					}
					recordAndLogStartupFinding(finding.formId, finding.reason);
				}

				if (!scanEnabled) {
					VisualDebugger::OnStartupScanComplete(countedBrokenIds.size(), 0);
					SKSE::log::info("NavmeshInfoCrashFix: proactive kDataLoaded startup scan disabled via INI ([StartupScan] bEnabled=false).");
					return;
				}

				auto* dataHandler = RE::TESDataHandler::GetSingleton();
				if (!dataHandler) {
					SKSE::log::warn("NavmeshInfoCrashFix: TESDataHandler unavailable at kDataLoaded; skipping proactive startup scan.");
					return;
				}

				const bool repairPortals = g_repairBrokenPortals.load(std::memory_order_acquire);

				// Skyrim stores NAVM records as CELL children rather than in TESDataHandler::GetFormArray<RE::NavMesh>(),
				// which is normally empty. Resolve all NavMeshes captured during startup LoadNVNM (plus any formArray entries).
				for (RE::NavMesh* nm : dataHandler->GetFormArray<RE::NavMesh>()) {
					if (nm && !nm->IsDeleted()) {
						startupLoadedIds.push_back(nm->GetFormID());
					}
				}
				std::sort(startupLoadedIds.begin(), startupLoadedIds.end());
				startupLoadedIds.erase(
					std::unique(startupLoadedIds.begin(), startupLoadedIds.end()),
					startupLoadedIds.end());

				std::vector<RE::NavMesh*> navMeshes;
				navMeshes.reserve(startupLoadedIds.size());
				for (const std::uint32_t id : startupLoadedIds) {
					if (auto* form = RE::TESForm::LookupByID(id); form && !form->IsDeleted()) {
						if (auto* nm = form->As<RE::NavMesh>()) {
							navMeshes.push_back(nm);
						}
					}
				}

				// Cache active NavMesh triangle counts during Pass 1 so Pass 2 avoids tens of
				// thousands of global TESForm::LookupByID lock acquisitions.
				std::unordered_map<std::uint32_t, std::uint32_t> activeTriCounts;
				if (repairPortals) {
					activeTriCounts.reserve(navMeshes.size());
				}

				for (RE::NavMesh* navMesh : navMeshes) {
					if (!navMesh || navMesh->IsDeleted()) {
						continue;
					}
					++scannedCount;

					auto*               bsNavmesh = static_cast<RE::BSNavmesh*>(navMesh);
					const std::uint32_t formId = navMesh->GetFormID();

					// Preserve original LoadNVNM defect reason instead of re-validating a neutralized meshGrid.
					if (countedBrokenIds.contains(formId)) {
						continue;
					}
					if (IsNavmeshQuarantined(formId)) {
						std::string existingReason;
						{
							std::scoped_lock lock{ state.reportMutex };
							if (const auto it = state.quarantineReasons.find(formId); it != state.quarantineReasons.end()) {
								existingReason = it->second;
							}
						}
						recordAndLogStartupFinding(formId, existingReason.empty() ? "quarantined NavMesh" : existingReason);
						continue;
					}

					const bool missingInfo = (QueryNavmeshInfoRaw(bsNavmesh) == nullptr);
					const bool hasResidentGeometry =
						(bsNavmesh->vertices.data() && !bsNavmesh->vertices.empty()) ||
						(bsNavmesh->triangles.data() && !bsNavmesh->triangles.empty());

					// If the engine already unloaded geometry for a previously validated NavMesh before kDataLoaded,
					// only flag missing BSNavmeshInfo without falsely treating unloaded arrays as corrupt.
					const auto structRes = hasResidentGeometry ? ValidateBSNavmesh(bsNavmesh) : NavmeshGuard::NavmeshValidationResult{};
					if (!missingInfo && structRes.IsValid()) {
						if (repairPortals && hasResidentGeometry) {
							const std::uint32_t triCount = bsNavmesh->triangles.data() ?
							                                   static_cast<std::uint32_t>(bsNavmesh->triangles.size()) :
							                                   0u;
							activeTriCounts.emplace(formId, triCount);
						}
						continue;
					}

					if (VisualDebugger::IsEnabled()) {
						VisualDebugger::RecordGeometrySnapshot(
							formId,
							CaptureNavmeshGeometry(bsNavmesh, structRes.PreferredTriangleIndex().value_or((std::numeric_limits<std::size_t>::max)())));
					}

					std::string reason;
					if (!structRes.IsValid()) {
						reason = structRes.FormatReason();
						if (missingInfo) {
							reason.append("; null BSNavmeshInfo");
						}
						NeutralizeCorruptNavmesh(bsNavmesh);
						SetNavmeshQuarantined(formId, reason);
					} else {
						reason = "null BSNavmeshInfo";
					}

					recordAndLogStartupFinding(formId, reason);
				}

				std::size_t           repairedPortalEdges = 0;
				std::size_t           repairedPortalLogs = 0;
				constexpr std::size_t kMaxPortalRepairLogs = 64;

				if (repairPortals) {
					// Memoizes fallback TESForm::LookupByID results for target FormIDs absent from activeTriCounts.
					struct FallbackTargetInfo
					{
						std::string_view staticDefect{};
						std::uint32_t    triCount{ 0 };
					};
					std::unordered_map<std::uint32_t, FallbackTargetInfo> fallbackTargetCache;

					auto classifyPortalTarget = [&](std::uint32_t a_targetId, std::uint16_t a_targetTri) -> std::string_view {
						if (a_targetId == 0) {
							return "null target FormID";
						}
						if (IsNavmeshQuarantined(a_targetId)) {
							return "quarantined target NavMesh";
						}
						if (const auto it = activeTriCounts.find(a_targetId); it != activeTriCounts.end()) {
							if (it->second > 0 && a_targetTri >= it->second) {
								return "out-of-bounds target portal triangle";
							}
							return {};
						}

						auto [fbIt, inserted] = fallbackTargetCache.try_emplace(a_targetId);
						if (inserted) {
							const auto* targetForm = RE::TESForm::LookupByID(a_targetId);
							if (!targetForm) {
								// Unresolved FormIDs can exist in official ESMs (cut cells) and are
								// handled cleanly by engine null checks + our runtime guards.
								fbIt->second = {};
							} else if (targetForm->IsDeleted()) {
								fbIt->second.staticDefect = "deleted target NavMesh";
							} else if (const auto* targetNav = targetForm->As<RE::NavMesh>()) {
								const auto* targetBs = static_cast<const RE::BSNavmesh*>(targetNav);
								fbIt->second.triCount = targetBs->triangles.data() ?
								                            static_cast<std::uint32_t>(targetBs->triangles.size()) :
								                            0u;
							} else {
								fbIt->second.staticDefect = "target FormID is not a NavMesh";
							}
						}

						if (!fbIt->second.staticDefect.empty()) {
							return fbIt->second.staticDefect;
						}
						// Only flag OOB when the target navmesh actually has loaded geometry (avoid false positives
						// on valid but currently unloaded navmesh forms whose triangles array is empty).
						if (fbIt->second.triCount > 0 && a_targetTri >= fbIt->second.triCount) {
							return "out-of-bounds target portal triangle";
						}
						return {};
					};

					for (RE::NavMesh* navMesh : navMeshes) {
						if (!navMesh || navMesh->IsDeleted()) {
							continue;
						}
						const std::uint32_t formId = navMesh->GetFormID();
						if (countedBrokenIds.contains(formId) || IsNavmeshQuarantined(formId)) {
							continue;
						}
						auto*       bsNavmesh = static_cast<RE::BSNavmesh*>(navMesh);
						auto&       tris = bsNavmesh->triangles;
						const auto& extraEdges = bsNavmesh->extraEdgeInfo;
						if (!tris.data() || tris.empty() || !extraEdges.data() || extraEdges.empty()) {
							continue;
						}

						std::optional<std::string> lazySourcePlugin;
						repairedPortalEdges += NavmeshGuard::SanitizeNavmeshPortalEdges(
							tris.size(),
							[&tris](std::size_t a_i) noexcept {
								const auto& t = tris[static_cast<std::uint32_t>(a_i)];
								return NavmeshGuard::NavmeshTriangleData{
									{ t.vertices[0], t.vertices[1], t.vertices[2] },
									{ t.triangles[0], t.triangles[1], t.triangles[2] },
									t.triangleFlags.underlying()
								};
							},
							extraEdges.size(),
							[&extraEdges](std::size_t a_i) noexcept {
								const auto& e = extraEdges[static_cast<std::uint32_t>(a_i)];
								return NavmeshGuard::NavmeshEdgePortalEntry{
									e.type.underlying(),
									e.portal.otherMeshID,
									e.portal.triangle
								};
							},
							classifyPortalTarget,
							[&tris](std::size_t a_triIdx, std::uint8_t a_edge) noexcept {
								auto& t = tris[static_cast<std::uint32_t>(a_triIdx)];
								static_assert(sizeof(t.triangleFlags) == sizeof(std::uint16_t));
								static_assert(std::is_trivially_copyable_v<decltype(t.triangleFlags)>);
								const std::uint16_t clearedFlags = static_cast<std::uint16_t>(
									t.triangleFlags.underlying() & ~static_cast<std::uint16_t>(1u << a_edge));
								std::memcpy(std::addressof(t.triangleFlags), &clearedFlags, sizeof(clearedFlags));
								t.triangles[a_edge] = NavmeshGuard::kNoNeighborTriangle;
							},
							[&](const NavmeshGuard::RepairedPortalEdge& a_repaired, std::string_view a_reason) {
								if (VisualDebugger::IsEnabled()) {
									VisualDebugger::FindingRecord rec{};
									rec.kind = VisualDebugger::FindingKind::kBrokenPortal;
									rec.navmeshFormId = formId;
									rec.sourceTriangle = static_cast<std::uint16_t>(a_repaired.triangleIndex);
									rec.portalEdgeIndex = a_repaired.edgeIndex;
									rec.targetNavmeshId = a_repaired.targetMeshId;
									rec.targetTriangle = a_repaired.targetTriangle;
									rec.reason = NavmeshGuard::SanitizeLogField(a_reason);
									rec.geometry = CapturePortalEdgeGeometry(bsNavmesh, a_repaired.triangleIndex, a_repaired.edgeIndex);
									PopulateCellMetadata(navMesh, rec);
									VisualDebugger::RegisterBrokenPortalFinding(std::move(rec), true);
								}
								if (repairedPortalLogs < kMaxPortalRepairLogs) {
									++repairedPortalLogs;
									if (!lazySourcePlugin.has_value()) {
										std::string plugin;
										if (const auto* lastFile = navMesh->GetFile(-1)) {
											plugin = NavmeshGuard::SanitizeLogField(lastFile->GetFilename());
										}
										lazySourcePlugin = std::move(plugin);
									}
									SKSE::log::warn(
										"NavmeshInfoCrashFix: disconnected broken portal edge on NavMesh 0x{:08X} (plugin=\"{}\", tri={}, edge={}, extraInfo={}, targetNavMesh=0x{:08X}, targetTri={}, reason=\"{}\").",
										formId,
										lazySourcePlugin->empty() ? "<unknown>" : *lazySourcePlugin,
										a_repaired.triangleIndex,
										a_repaired.edgeIndex,
										a_repaired.extraInfoIndex,
										a_repaired.targetMeshId,
										a_repaired.targetTriangle,
										a_reason);
								} else if (repairedPortalLogs == kMaxPortalRepairLogs) {
									++repairedPortalLogs;
									SKSE::log::warn(
										"NavmeshInfoCrashFix: broken-portal log limit ({}) reached; continuing silent portal repairs.",
										kMaxPortalRepairLogs);
								}
							});
					}
				}

				const std::size_t brokenCount = countedBrokenIds.size();
				SKSE::log::info(
					"NavmeshInfoCrashFix: startup scan inspected {} active NavMesh form(s); {} broken NavMesh(es) safeguarded, {} broken portal link(s) repaired.",
					scannedCount,
					brokenCount,
					repairedPortalEdges);

				VisualDebugger::OnStartupScanComplete(brokenCount, repairedPortalEdges);

				if ((brokenCount > 0 || repairedPortalEdges > 0) && notifyHud) {
					EnqueueStartupHudNotification(NavmeshGuard::FormatStartupScanHudSummary(brokenCount, repairedPortalEdges));
				}
			} catch (...) {
				SKSE::log::error("NavmeshInfoCrashFix: unexpected exception during kDataLoaded navmesh startup scan.");
			}
		}
	}

	bool Install()
	{
		if (g_hooksInstalled.load(std::memory_order_acquire)) {
			return true;
		}

		g_isSE.store(REL::Module::IsSE(), std::memory_order_release);
		LoadIniConfiguration();

		constexpr REL::VariantID kGetNavmeshInfoId{ 88631, 91061, 0 };
		constexpr REL::VariantID kCollectScrapId{ 29887, 30696, 0 };
		constexpr REL::VariantID kCollectArrayId{ 29888, 30697, 0 };
		constexpr REL::VariantID kCollectScrapThunkId{ 29849, 30665, 0 };
		constexpr REL::VariantID kCollectArrayThunkId{ 29848, 30664, 0 };
		constexpr REL::VariantID kCollectObstacleId{ 29755, 30578, 0 };
		constexpr REL::VariantID kLoadNvnmId{ 88662, 91099, 0 };
		constexpr REL::VariantID kCollectScrapInfosId{ 29889, 30706, 0 };
		constexpr REL::VariantID kCollectArrayInfosId{ 29890, 30707, 0 };
		constexpr REL::VariantID kPathingCtorAId{ 87966, 90347, 0 };
		constexpr REL::VariantID kPathingCtorBId{ 87967, 90348, 0 };
		constexpr REL::VariantID kObstacleTaskLookupId{ 29645, 30478, 0 };
		constexpr REL::VariantID kObstacleTaskQueueId{ 29792, 30608, 0 };

		static constexpr std::array<CallerPatchSpec, 4> kObstacleCallers{
			CallerPatchSpec{ REL::VariantID{ 29639, 30472, 0 }, 0x1C6, 0x206, 0x206, "ObstacleCellAttach" },
			CallerPatchSpec{ REL::VariantID{ 29643, 30476, 0 }, 0x14A, 0x141, 0x141, "ObstacleAddOrUpdate" },
			CallerPatchSpec{ REL::VariantID{ 29644, 30477, 0 }, 0x384, 0x33F, 0x33F, "ObstacleRefreshBounds" },
			CallerPatchSpec{ REL::VariantID{ 29647, 30480, 0 }, 0x3F7, 0x318, 0x318, "ObstacleInsertQueued" },
		};
		static constexpr CallerPatchSpec kLoadNvnmSpec{
			REL::VariantID{ 29479, 30327, 0 }, 0x113, 0x113, 0x113, "NavMeshLoadNVNM"
		};
		static constexpr std::array<CallerPatchSpec, 2> kScrapInfoCallers{
			CallerPatchSpec{ REL::VariantID{ 29902, 30632, 0 }, 0x68, 0x31, 0x31, "CollectScrapInfosPrimary" },
			CallerPatchSpec{ REL::VariantID{ 29902, 30632, 0 }, 0xCF, 0x89, 0x89, "CollectScrapInfosSecondary" },
		};
		static constexpr std::array<CallerPatchSpec, 2> kArrayInfoCallers{
			CallerPatchSpec{ REL::VariantID{ 29903, 30631, 0 }, 0x68, 0x31, 0x31, "CollectArrayInfosPrimary" },
			CallerPatchSpec{ REL::VariantID{ 29903, 30631, 0 }, 0xCF, 0x89, 0x89, "CollectArrayInfosSecondary" },
		};
		struct ObstacleTaskPairSpec
		{
			CallerPatchSpec lookup;
			CallerPatchSpec queue;
			std::size_t     scanStart;
			std::size_t     scanSize;
		};
		static constexpr std::array<ObstacleTaskPairSpec, 9> kObstacleTaskCallers{
			ObstacleTaskPairSpec{
				{ REL::VariantID{ 29638, 30471, 0 }, 0x126, 0x125, 0x125, "ObstacleTaskLookup_30471" },
				{ REL::VariantID{ 29638, 30471, 0 }, 0x137, 0x136, 0x136, "ObstacleTaskQueue_30471" },
				0x000, 0x300
			},
			ObstacleTaskPairSpec{
				{ REL::VariantID{ 29639, 30472, 0 }, 0x21E, 0x24D, 0x24D, "ObstacleTaskLookup_30472" },
				{ REL::VariantID{ 29639, 30472, 0 }, 0x22F, 0x25E, 0x25E, "ObstacleTaskQueue_30472" },
				0x000, 0x400
			},
			ObstacleTaskPairSpec{
				{ REL::VariantID{ 29640, 30473, 0 }, 0x126, 0x118, 0x118, "ObstacleTaskLookup_30473" },
				{ REL::VariantID{ 29640, 30473, 0 }, 0x137, 0x129, 0x129, "ObstacleTaskQueue_30473" },
				0x000, 0x300
			},
			ObstacleTaskPairSpec{
				{ REL::VariantID{ 29643, 30476, 0 }, 0x060, 0x060, 0x060, "ObstacleTaskLookup_30476_Detach" },
				{ REL::VariantID{ 29643, 30476, 0 }, 0x071, 0x071, 0x071, "ObstacleTaskQueue_30476_Detach" },
				0x040, 0x060
			},
			ObstacleTaskPairSpec{
				{ REL::VariantID{ 29643, 30476, 0 }, 0x1A2, 0x184, 0x184, "ObstacleTaskLookup_30476_Attach" },
				{ REL::VariantID{ 29643, 30476, 0 }, 0x1B3, 0x195, 0x195, "ObstacleTaskQueue_30476_Attach" },
				0x150, 0x0A0
			},
			ObstacleTaskPairSpec{
				{ REL::VariantID{ 29644, 30477, 0 }, 0x0FE, 0x0FF, 0x0FF, "ObstacleTaskLookup_30477_Detach" },
				{ REL::VariantID{ 29644, 30477, 0 }, 0x10F, 0x110, 0x110, "ObstacleTaskQueue_30477_Detach" },
				0x0D0, 0x070
			},
			ObstacleTaskPairSpec{
				{ REL::VariantID{ 29644, 30477, 0 }, 0x3D2, 0x382, 0x382, "ObstacleTaskLookup_30477_Attach" },
				{ REL::VariantID{ 29644, 30477, 0 }, 0x3E3, 0x393, 0x393, "ObstacleTaskQueue_30477_Attach" },
				0x340, 0x0E0
			},
			ObstacleTaskPairSpec{
				{ REL::VariantID{ 29647, 30480, 0 }, 0x452, 0x362, 0x362, "ObstacleTaskLookup_30480" },
				{ REL::VariantID{ 29647, 30480, 0 }, 0x464, 0x374, 0x374, "ObstacleTaskQueue_30480" },
				0x000, 0x600
			},
			ObstacleTaskPairSpec{
				{ REL::VariantID{ 29648, 30481, 0 }, 0x190, 0x1FE, 0x1FE, "ObstacleTaskLookup_30481" },
				{ REL::VariantID{ 29648, 30481, 0 }, 0x1A1, 0x20F, 0x20F, "ObstacleTaskQueue_30481" },
				0x000, 0x400
			},
		};
		static constexpr std::array<std::byte, 16> kPathingLocationPrologue{
			std::byte{ 0x8B }, std::byte{ 0x02 },
			std::byte{ 0x89 }, std::byte{ 0x01 },
			std::byte{ 0x8B }, std::byte{ 0x42 }, std::byte{ 0x04 },
			std::byte{ 0x89 }, std::byte{ 0x41 }, std::byte{ 0x04 },
			std::byte{ 0x8B }, std::byte{ 0x42 }, std::byte{ 0x08 },
			std::byte{ 0x89 }, std::byte{ 0x41 }, std::byte{ 0x08 },
		};

		const auto getInfoAddr = REL::Relocation<std::uintptr_t>{ kGetNavmeshInfoId }.address();
		const auto collectObstacleAddr = REL::Relocation<std::uintptr_t>{ kCollectObstacleId }.address();
		const auto loadNvnmAddr = REL::Relocation<std::uintptr_t>{ kLoadNvnmId }.address();
		const auto collectScrapInfosAddr = REL::Relocation<std::uintptr_t>{ kCollectScrapInfosId }.address();
		const auto collectArrayInfosAddr = REL::Relocation<std::uintptr_t>{ kCollectArrayInfosId }.address();
		const auto obstacleTaskLookupAddr = REL::Relocation<std::uintptr_t>{ kObstacleTaskLookupId }.address();
		const auto obstacleTaskQueueAddr = REL::Relocation<std::uintptr_t>{ kObstacleTaskQueueId }.address();
		if (!getInfoAddr || !collectObstacleAddr || !loadNvnmAddr || !collectScrapInfosAddr || !collectArrayInfosAddr ||
		    !obstacleTaskLookupAddr || !obstacleTaskQueueAddr) {
			SKSE::log::error("NavmeshInfoCrashFix: failed to resolve required Address Library targets.");
			return false;
		}

		// Two-phase validate-before-commit: verify every hook site and trampoline capacity before
		// mutating globals or executable bytes.
		const auto scrapBfs = PrepareBfsGuard(kCollectScrapId, getInfoAddr, "CollectScrapNavmeshes");
		const auto arrayBfs = PrepareBfsGuard(kCollectArrayId, getInfoAddr, "CollectArrayNavmeshes");
		const auto scrapWrap = PrepareCollectWrapper(kCollectScrapThunkId, kCollectScrapId, "CollectScrapNavmeshesWrapper");
		const auto arrayWrap = PrepareCollectWrapper(kCollectArrayThunkId, kCollectArrayId, "CollectArrayNavmeshesWrapper");
		const auto loadNvnmHook = PrepareCallerSite(kLoadNvnmSpec, loadNvnmAddr, 0xD0, 0x80, "LoadNVNM call");
		const auto pathingCtorAHook = PrepareLeafFunctionHook(kPathingCtorAId, kPathingLocationPrologue, "BSPathingLocationCtorA");
		const auto pathingCtorBHook = PrepareLeafFunctionHook(kPathingCtorBId, kPathingLocationPrologue, "BSPathingLocationCtorB");
		if (!scrapBfs || !arrayBfs || !scrapWrap || !arrayWrap || !loadNvnmHook || !pathingCtorAHook || !pathingCtorBHook) {
			SKSE::log::error("NavmeshInfoCrashFix: pre-patch validation failed; zero executable bytes were modified.");
			return false;
		}

		std::array<PreparedPatchTarget, kObstacleCallers.size()> obstacleHooks{};
		for (std::size_t i = 0; i < kObstacleCallers.size(); ++i) {
			const auto prepared = PrepareCallerSite(kObstacleCallers[i], collectObstacleAddr, 0x000, 0x600, "obstacle call");
			if (!prepared) {
				SKSE::log::error("NavmeshInfoCrashFix: obstacle pre-patch validation failed; zero executable bytes were modified.");
				return false;
			}
			obstacleHooks[i] = *prepared;
		}

		std::array<PreparedPatchTarget, 2> scrapInfoHooks{};
		std::array<PreparedPatchTarget, 2> arrayInfoHooks{};
		for (std::size_t i = 0; i < 2; ++i) {
			const std::size_t scanStart = (i == 0) ? 0x10 : 0x70;
			const std::size_t scanSize = (i == 0) ? 0x70 : 0xA0;
			const auto scrapPrep = PrepareCallerSite(kScrapInfoCallers[i], collectScrapInfosAddr, scanStart, scanSize, "CollectScrapInfos call");
			const auto arrayPrep = PrepareCallerSite(kArrayInfoCallers[i], collectArrayInfosAddr, scanStart, scanSize, "CollectArrayInfos call");
			if (!scrapPrep || !arrayPrep) {
				SKSE::log::error("NavmeshInfoCrashFix: info collector pre-patch validation failed; zero executable bytes were modified.");
				return false;
			}
			scrapInfoHooks[i] = *scrapPrep;
			arrayInfoHooks[i] = *arrayPrep;
		}

		std::array<PreparedPatchTarget, kObstacleTaskCallers.size()> obstacleTaskLookupHooks{};
		std::array<PreparedPatchTarget, kObstacleTaskCallers.size()> obstacleTaskQueueHooks{};
		for (std::size_t i = 0; i < kObstacleTaskCallers.size(); ++i) {
			const auto& spec = kObstacleTaskCallers[i];
			const auto  lookupPrep = PrepareCallerSite(spec.lookup, obstacleTaskLookupAddr, spec.scanStart, spec.scanSize, "obstacle task lookup call");
			const auto  queuePrep = PrepareCallerSite(spec.queue, obstacleTaskQueueAddr, spec.scanStart, spec.scanSize, "obstacle task queue call");
			if (!lookupPrep || !queuePrep) {
				SKSE::log::error("NavmeshInfoCrashFix: obstacle task pre-patch validation failed; zero executable bytes were modified.");
				return false;
			}
			obstacleTaskLookupHooks[i] = *lookupPrep;
			obstacleTaskQueueHooks[i] = *queuePrep;
		}

		// Worst-case 14-byte relay per distinct 5-byte hook callback (33 core hooks + optional 2 UI hooks).
		std::optional<PreparedPatchTarget> uiDrawHook0;
		std::optional<PreparedPatchTarget> uiDrawHook1;
		if (VisualDebugger::IsEnabled()) {
			constexpr REL::VariantID kRenderScreenspaceUiId{ 79947, 82084, 0 };
			const auto               renderUiAddr = REL::Relocation<std::uintptr_t>{ kRenderScreenspaceUiId }.address();
			if (renderUiAddr) {
				constexpr CallerPatchSpec kMainDrawUiSpec{
					REL::VariantID{ 35556, 36555, 0 }, 0x3AB, 0x371, 0x371, "MainDrawScreenspaceUI"
				};
				constexpr CallerPatchSpec kPausedDrawUiSpec{
					REL::VariantID{ 38085, 39039, 0 }, 0x19A, 0x19A, 0x1A0, "PausedDrawScreenspaceUI"
				};
				uiDrawHook0 = PrepareCallerSite(kMainDrawUiSpec, renderUiAddr, 0x200, 0x300, "UI render call");
				uiDrawHook1 = PrepareCallerSite(kPausedDrawUiSpec, renderUiAddr, 0x100, 0x200, "paused UI render call");
			}
			if (!uiDrawHook0 || !uiDrawHook1) {
				SKSE::log::warn("NavmeshInfoCrashFix: native MenuManager::Render UI hooks unavailable on this runtime; Visual Debugger will use DXGI::Present fallback.");
			}
		}

		const bool        installUiHooks = uiDrawHook0.has_value() && uiDrawHook1.has_value();
		const std::size_t coreTrampolineBytes = 33 * 14;
		const std::size_t requiredTrampolineBytes = coreTrampolineBytes + (installUiHooks ? 2 * 14 : 0);
		auto&             trampoline = SKSE::GetTrampoline();
		if (trampoline.free_size() < coreTrampolineBytes) {
			SKSE::log::error(
				"NavmeshInfoCrashFix: insufficient SKSE trampoline space (free={} < required={}); aborting without patching.",
				trampoline.free_size(),
				coreTrampolineBytes);
			return false;
		}
		const bool commitUiHooks = installUiHooks && (trampoline.free_size() >= requiredTrampolineBytes);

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
		CommitPatchHook(
			*loadNvnmHook,
			PatchKind::kCall,
			g_loadNvnmOrig,
			&Hook_LoadNVNM,
			"NVNM geometry validator");
		CommitInfoCollectorHooks<RE::BSScrapArray<RE::BSNavmeshInfo*>, &g_collectScrapInfoOrigs>(
			scrapInfoHooks,
			"scrap info filter",
			std::make_index_sequence<2>{});
		CommitInfoCollectorHooks<RE::BSTArray<RE::BSNavmeshInfo*>, &g_collectArrayInfoOrigs>(
			arrayInfoHooks,
			"array info filter",
			std::make_index_sequence<2>{});
		CommitLeafBranchHook(*pathingCtorAHook, g_pathingCtorAOrig, &SafePathingLocationCtorA, "BSPathingLocation null-info guard");
		CommitLeafBranchHook(*pathingCtorBHook, g_pathingCtorBOrig, &SafePathingLocationCtorB, "BSPathingLocation triangle null-info guard");
		CommitObstacleTaskPairHooks(
			obstacleTaskLookupHooks,
			obstacleTaskQueueHooks,
			std::make_index_sequence<kObstacleTaskCallers.size()>{});
		if (commitUiHooks) {
			CommitPatchHook(*uiDrawHook0, PatchKind::kCall, g_renderScreenspaceUiOrigs[0], &Hook_RenderScreenspaceUi<0>, "UI render hook (gameplay)");
			CommitPatchHook(*uiDrawHook1, PatchKind::kCall, g_renderScreenspaceUiOrigs[1], &Hook_RenderScreenspaceUi<1>, "UI render hook (menu)");
			VisualDebugger::SetNativeUiHookActive(true);
		} else {
			VisualDebugger::SetNativeUiHookActive(false);
		}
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

		if (a_msg->type == SKSE::MessagingInterface::kPostLoadGame) {
			VisualDebugger::OnPostLoadGame();
			return;
		}

		if (a_msg->type != SKSE::MessagingInterface::kDataLoaded) {
			return;
		}

		g_dataLoaded.store(true, std::memory_order_release);
		VisualDebugger::OnDataLoaded();

		if (auto* ui = RE::UI::GetSingleton()) {
			if (!g_uiSinkRegistered.exchange(true, std::memory_order_acq_rel)) {
				ui->AddEventSink(&MenuOpenCloseSink::GetSingleton());
				SKSE::log::info("NavmeshInfoCrashFix: registered UI menu listener for deferred HUD alerts.");
			}
			RunStartupNavmeshScanAndFlushFindings();
			FlushPendingHudNotifications(g_sessionGeneration.load(std::memory_order_acquire));
		} else {
			RunStartupNavmeshScanAndFlushFindings();
			SKSE::log::warn("NavmeshInfoCrashFix: RE::UI singleton unavailable at kDataLoaded; HUD alerts may be unavailable.");
		}
	}
}
