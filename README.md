# NavmeshInfoCrashFix

[![Platform](https://img.shields.io/badge/PLATFORM-WINDOWS-lightgrey?style=for-the-badge)](#)
[![Skyrim](https://img.shields.io/badge/SKYRIM-1.7.104.0-007ec6?style=for-the-badge)](#runtime-compatibility)
[![Edition](https://img.shields.io/badge/EDITION-AE%20%2F%20SE-005a9e?style=for-the-badge)](#runtime-compatibility)
[![SKSE](https://img.shields.io/badge/SKSE-2.3.1-fe7d37?style=for-the-badge)](#end-user-requirements)
[![License](https://img.shields.io/badge/LICENSE-GPL--3.0--OR--LATER-97ca00?style=for-the-badge)](LICENSE)

Native SKSE plugin (`v1.0.0`) that prevents desktop crashes caused by null or unlinked `BSNavmeshInfo*` entries during Skyrim navmesh pathfinding, collection, and obstacle pruning, while reporting the offending plugin, FormID, and cell coordinates safely on the main thread.

- **Primary Target:** Skyrim Anniversary Edition **1.7.104.0** (SKSE64 2.3.1, Address Library v5)
- **Target Scope:** Universal Flat-Rim SE/AE single DLL (`AddressLibrary=yes`, `NoStructUse=yes`, `AddressLibraryV5=yes`, `ENABLE_SKYRIM_VR=OFF`)
- **Author:** DoK
- **Standalone Plugin:** Requires only the DLL (plus matching PDB for crash loggers); no ESP/ESL/BSA or external assets are required.

---

## End-User Requirements

- [SKSE64](https://skse.silverlock.org/) matching your Skyrim executable (`2.3.1` for `1.7.104.0`, `2.2.8` for `1.6.1170.0`, `2.0.20` for `1.5.97.0`)
- [Address Library for SKSE Plugins](https://www.nexusmods.com/skyrimspecialedition/mods/32444)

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

- Hooks 8 verified engine call/tail-jump sites (`RE::REL::RelocationID` / `VariantOffset`):
  - `CollectScrapNavmeshes` & `CollectArrayNavmeshes` BFS `BSNavmesh::GetNavmeshInfo` calls + wrapper tail-jump targets (with multi-runtime instruction verification & chained-relay fallback)
  - All 4 callers of `CollectObstacleNavMeshes` (filters null `BSNavmesh` pointers / null navmesh info out of obstacle arrays)
- Preserves third-party hook chaining across all 8 hook sites via atomic original-target dispatch and chained executable stub verification.
- Queues broken/unresolvable `NavMesh` diagnostics to Skyrim's main-thread task interface (`SKSE::GetTaskInterface()->AddTask`) using thread-local deduplication and session-generation tracking, logging plugin provenance, runtime/local FormID, cell/editor ID, and worldspace/grid coordinates to the SKSE log and showing a HUD notice once per broken form per session.

---

## Build Requirements & Exact Dependency Revision

- **Compiler / Toolchain:** Visual Studio 2022/2026 MSVC (`v14.51+`, x64, C++23, `/MD`)
- **Build Tools:** CMake `>= 3.28`, Ninja, vcpkg
- **CommonLib:** [`alandtse/CommonLibSSE-NG`](https://github.com/alandtse/CommonLibSSE-NG)
  - **Tag / Version:** `v19.0.0`
  - **Pinned Commit:** `645723cf22c207e648db86b7170429eada48bad6`
  - **Preset:** Flat-Rim (`ENABLE_SKYRIM_SE=ON`, `ENABLE_SKYRIM_AE=ON`, `ENABLE_SKYRIM_VR=OFF`, `SKSE_SUPPORT_PATCH_SAFETY=ON`, `SKSE_SUPPORT_XBYAK=OFF`)

Dependencies (`vcpkg.json` manifest using upstream baseline `00c5775211f45cd08b37fce0484b4cb940e422ab`):
- `spdlog` (`wchar`), `rapidcsv`, `directxmath`, `directxtk`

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
- `build/relwithdebinfo/NavmeshGuardTests.exe`

---

## License

This project materially links [`alandtse/CommonLibSSE-NG`](https://github.com/alandtse/CommonLibSSE-NG) and is therefore licensed under the **GNU General Public License v3.0 or later (`GPL-3.0-or-later`)**, with the upstream **Modding Exception** and **GPL-3.0 Linking Exception (with Corresponding Source)**.

- Primary License: [LICENSE](LICENSE)
- Additional Permissions / Exceptions: [EXCEPTIONS.md](EXCEPTIONS.md)
- Upstream & Statically Linked Attributions: [NOTICE](NOTICE)
