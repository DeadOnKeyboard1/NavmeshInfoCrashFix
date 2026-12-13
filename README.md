# NavmeshInfoCrashFix

[![Platform](https://img.shields.io/badge/PLATFORM-WINDOWS-lightgrey?style=for-the-badge)](#)
[![Skyrim](https://img.shields.io/badge/SKYRIM-1.7.104.0-007ec6?style=for-the-badge)](#runtime-compatibility)
[![Edition](https://img.shields.io/badge/EDITION-AE%20%2F%20SE-005a9e?style=for-the-badge)](#runtime-compatibility)
[![SKSE](https://img.shields.io/badge/SKSE-2.3.1-fe7d37?style=for-the-badge)](#end-user-requirements)
[![License](https://img.shields.io/badge/LICENSE-GPL--3.0--OR--LATER-97ca00?style=for-the-badge)](LICENSE)

Native SKSE plugin (`v2.1.1`) that prevents desktop crashes caused by null, unlinked, or structurally corrupt `BSNavmesh` / `BSNavmeshInfo*` records during Skyrim navmesh loading, pathfinding, collection, obstacle pruning, and `BSPathingLocation` construction, while reporting the offending plugin, FormID, defect reason, and cell coordinates safely on the main thread.

- **Primary Target:** Skyrim Anniversary Edition **1.7.104.0** (SKSE64 2.3.1, Address Library v5)
- **Target Scope:** Universal Flat-Rim SE/AE single DLL (`AddressLibrary=yes`, `NoStructUse=yes`, `AddressLibraryV5=yes`, `ENABLE_SKYRIM_VR=OFF`)
- **Author:** DoK
- **Standalone Plugin:** Requires only the DLL (plus matching PDB for crash loggers and optional `NavmeshInfoCrashFix.ini`); no ESP/ESL/BSA or external assets are required.

---

## End-User Requirements

- [SKSE64](https://skse.silverlock.org/) matching your Skyrim executable (`2.3.1` for `1.7.104.0`, `2.2.8` for `1.6.1170.0`, `2.0.20` for `1.5.97.0`)
- [Address Library for SKSE Plugins](https://www.nexusmods.com/skyrimspecialedition/mods/32444)

---

## Configuration (`NavmeshInfoCrashFix.ini`)

Place `NavmeshInfoCrashFix.ini` next to `NavmeshInfoCrashFix.dll` inside `Data/SKSE/Plugins/` (if omitted, all options default to `true`):

```ini
[StartupScan]
bEnabled = true
bRepairBrokenPortals = true
bNotifyHud = true

[VisualDebugger]
bEnabled = true
bPromptOnFinding = true
bPromptOnRepairedPortals = false
bShowStatusBanner = true
bShow3DMarkers = true
bShow3DLabels = true
sToggleKey = F8
sLanguage = auto
```

- **`bEnabled`**: Runs a proactive scan over all active `NavMesh` forms right after `kDataLoaded`, safeguarding and logging missing `BSNavmeshInfo` pointers or corrupt geometry before gameplay starts. Set to `false` to rely strictly on `LoadNVNM` validation and reactive runtime hooks.
- **`bRepairBrokenPortals`**: During the startup scan, surgically disconnects individual cross-mesh portal edges that point to out-of-bounds target triangles or deleted/quarantined `NavMesh` forms without quarantining the healthy source cell.
- **`bNotifyHud`**: Displays a one-time HUD summary once in-game if the startup scan safeguarded broken navmeshes or repaired broken portals (or individual alerts for early `LoadNVNM` findings when `bEnabled = false`). Full details are always written to `NavmeshInfoCrashFix.log`.
- **`[VisualDebugger]` (`bEnabled`, `bPromptOnFinding`, `bPromptOnRepairedPortals`, `bShowStatusBanner`, `bShow3DMarkers`, `bShow3DLabels`, `sToggleKey`, `sLanguage`)**: Optional localized D3D11/ImGui overlay rendered directly in Skyrim's native `MenuManager::Render` UI pass (with automatic `DXGI::Present` fallback), featuring glowing 3D triangle/portal highlights, a "Yes (Teleport) / Open List / Cancel" confirmation popup on broken/quarantined NavMeshes (`bPromptOnRepairedPortals = false` avoids interrupting normal play on benign vanilla portal repairs), a toggleable top-left status banner (`bShowStatusBanner`), 1-click teleport directly to the defect, configurable toggle hotkey (default `F8`), and automatic Skyrim language detection across all 10 Skyrim languages (falling back to English if unrecognized). Set `[VisualDebugger] bEnabled = false` to disable the D3D11 overlay hooks completely.

---

## Runtime Compatibility

| Runtime | Address Library | Status |
| --- | --- | --- |
| Skyrim AE `1.7.104.0` (Steam) | Format 5 (`versionlib-1-7-104-0.bin`) | **Statically verified; User confirmed** |
| Skyrim AE `1.6.1170.0` (Steam) | Format 2 | **Statically verified** (Requires in-game test) |
| Skyrim SE `1.5.97.0` | Format 1 | **Statically verified** (Requires in-game test) |
| Skyrim VR | — | Not supported (`ENABLE_SKYRIM_VR=OFF`) |

---

## Technical Summary & Compatibility Method

- Validates and commits **33 core engine hook sites** (plus 2 optional native `MenuManager::Render` UI hooks when `[VisualDebugger] bEnabled = true`) using a two-phase validate-before-commit pipeline (`RE::REL::RelocationID` / `VariantID`):
  - **2 BFS guards:** `CollectScrapNavmeshes` & `CollectArrayNavmeshes` `BSNavmesh::GetNavmeshInfo` call sites (returning a zeroed read-only `BSNavmeshInfo` fallback on null/quarantined meshes)
  - **2 collection wrappers:** `CollectScrapNavmeshes` & `CollectArrayNavmeshes` wrapper tail-jumps (in-place pruning without foreign allocator growth)
  - **4 obstacle callers:** All 4 callers of `CollectObstacleNavMeshes` (filters null/quarantined `BSNavmesh` references cleanly with proper intrusive refcount release)
  - **4 info-collector callers:** Primary & secondary callers of `CollectScrapInfos` and `CollectArrayInfos` (prunes null/quarantined `BSNavmeshInfo*` entries)
  - **1 NVNM geometry validator:** `LoadNVNM` call site (validates vertices, triangles, edge links, door portals, closed doors, cover triangles, and `meshGrid` invariants on load, neutralizing corrupt geometry/links before `BSNavmeshInfo` creation and quarantining broken FormIDs via a lock-free 512-bit Bloom filter + seqlock inline lookup)
  - **2 leaf constructor guards:** Both `BSPathingLocation` constructors (safely handle null or quarantined `BSNavmeshInfo*` inputs)
  - **18 paired obstacle-task guards:** All 9 callers of `NavMeshObstacleManager::GetOrCreateObstacleTaskData` (SE `29645` / AE `30478`) and its paired `QueueObstacleUpdate` (SE `29792` / AE `30608`), covering detach/cleanup loops (`30471`, `30473`, `30476`, `30477`, `30481`) as well as attach loops (`30472`, `30476`, `30477`, `30480`)
- Preserves third-party hook chaining across all 33 hook sites via atomic original-target dispatch and executable relay verification (including `E9`, `EB`, 14-byte inline `FF 25`, and 6-byte RIP-relative `FF 25` indirect slots).
- Queues broken/unresolvable `NavMesh` diagnostics to Skyrim's main-thread task interface (`SKSE::GetTaskInterface()->AddTask`) using lock-free thread-local deduplication and session-generation tracking, logging plugin provenance, runtime/local FormID, defect reason, cell/editor ID, and worldspace/grid coordinates to the SKSE log and showing deferred HUD notices cleanly once in-game.

---

## Build Requirements & Exact Dependency Revision

- **Compiler / Toolchain:** Visual Studio 2022/2026 MSVC (`v14.51+`, x64, C++23, `/MD`)
- **Build Tools:** CMake `>= 3.28`, Ninja, vcpkg
- **CommonLib:** [`alandtse/CommonLibSSE-NG`](https://github.com/alandtse/CommonLibSSE-NG)
  - **Tag / Version:** `v19.0.0`
  - **Pinned Commit:** `645723cf22c207e648db86b7170429eada48bad6`
  - **Preset:** Flat-Rim (`ENABLE_SKYRIM_SE=ON`, `ENABLE_SKYRIM_AE=ON`, `ENABLE_SKYRIM_VR=OFF`, `SKSE_SUPPORT_PATCH_SAFETY=ON`, `SKSE_SUPPORT_XBYAK=OFF`)

Dependencies (`vcpkg.json` manifest using upstream baseline `00c5775211f45cd08b37fce0484b4cb940e422ab`):
- `spdlog` (`wchar`), `rapidcsv`, `directxmath`, `directxtk`, `imgui` (`dx11-binding`, `win32-binding`)

---

## Reproducible Build Instructions

1. Provide `CommonLibSSE-NG` (`v19.0.0`, commit `645723cf22c207e648db86b7170429eada48bad6`) via one of:
   - `-DCOMMONLIB_ROOT=/path/to/CommonLibSSE-NG`
   - Environment variable `COMMONLIB_SSE_PATH`
   - Local checkout at `extern/CommonLibSSE-NG`
   - Installed CMake package (`CMAKE_PREFIX_PATH` / vcpkg for `find_package(CommonLibSSE CONFIG REQUIRED)`)
2. Configure and build (from an x64 Native Tools command prompt, with `VCPKG_ROOT` or `CMAKE_TOOLCHAIN_FILE` set):
   ```powershell
   cmake --preset build-relwithdebinfo -DCOMMONLIB_ROOT=<path-to-CommonLibSSE-NG> -DCMAKE_TOOLCHAIN_FILE=%VCPKG_ROOT%/scripts/buildsystems/vcpkg.cmake
   cmake --build --preset relwithdebinfo --parallel
   ```
3. Run standalone host unit tests:
   ```powershell
   ctest --test-dir build/relwithdebinfo --output-on-failure
   ```

Output artifacts:
- `build/relwithdebinfo/NavmeshInfoCrashFix.dll`
- `build/relwithdebinfo/NavmeshInfoCrashFix.pdb`
- `build/relwithdebinfo/NavmeshInfoCrashFix.ini`
- `build/relwithdebinfo/NavmeshGuardTests.exe`

---

## License

This project materially links [`alandtse/CommonLibSSE-NG`](https://github.com/alandtse/CommonLibSSE-NG) and is therefore licensed under the **GNU General Public License v3.0 or later (`GPL-3.0-or-later`)**, with the upstream **Modding Exception** and **GPL-3.0 Linking Exception (with Corresponding Source)**.

- Primary License: [LICENSE](LICENSE)
- Additional Permissions / Exceptions: [EXCEPTIONS.md](EXCEPTIONS.md)
- Upstream & Statically Linked Attributions: [NOTICE](NOTICE)
