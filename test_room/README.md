# NavmeshInfoCrashFix — Expanded Test Room (`NavmeshInfoCrashFix_TestRoom.esp`)

Standalone test plugin completely isolated from the rest of Skyrim (Tamriel), designed for in-game verification of **every** navmesh and portal defect detected, neutralized, quarantined, repaired, and runtime-guarded by **NavmeshInfoCrashFix** — including multi-cell Visual Debugger tests.

Without `NavmeshInfoCrashFix`, Skyrim crashes deterministically upon entering these cells or triggering pathfinding / obstacle updates. With `NavmeshInfoCrashFix` active, all chambers remain stable, HUD/log diagnostics report every defect, and the `Visual Debugger` (default key `F8`) displays 3D bounding boxes, highlighted broken portal/triangle edges, filters, and 1-click cell/station teleports.

> All vanilla references use read-only `Skyrim.esm` FormIDs (`0x00xxxxxx`); no vanilla cells or records are modified or overridden.

---

## Reaching the Test Cells In-Game

Only reachable via console (`~` / `^`):

| Cell | Console Command | Purpose |
|---|---|---|
| Main Chamber (Interior) | `coc NavmeshCrashTestRoom` | West-to-East Nordic hall (`x = [-512 .. +2304]`) containing null-info, all 12 ESP-constructible structural defects, portals, and animated obstacle doors |
| Sub-Chamber (Interior) | `coc NavmeshCrashTestSubCell` | Second interior cell (also accessible on foot via East load door `NavmeshTestDoorToSubCell`) for multi-cell grouping, extreme coordinate >1e14, and `kEnableDisablePortal` tests |
| Isolated Exterior | `coc NavmeshCrashTestExt` | Custom worldspace cell `NavmeshCrashTestWorld (0,0)` (also accessible on foot via West load door `NavmeshTestDoorToExt`) |

---

## Expected Startup Scan Totals (`[StartupScan] bEnabled = true`)

| Category | Count | Details |
|---|---:|---|
| **Total `NAVM` records** | **34** | `4` valid floor anchors + `1` deleted target (`0x20`) + `9` null-info + `15` structural defects + `5` healthy portal-host `NAVM`s |
| **Safeguarded broken NavMeshes** | **24** | `9` null-info scenarios (also flagged at `LoadNVNM` via helper vertex 4) + `15` structural defects (`12` distinct `NavmeshDefectKind` types) |
| **Surgically repaired portal edges** | **16** | Across `5` host NavMeshes (`Interior`, `SubCell`, `Exterior`), covering all `5` failure reasons and both cross-mesh types `kPortal (0)` and `kEnableDisablePortal (3)` |
| **Untouched control edges** | **6** | `4` valid `kPortal (0)` + `1` `kLedgeUp (1)` + `1` `kLedgeDown (2)` (must **not** be stripped) |
| **Named runtime actors / obstacles** | **12** | `7` sandboxing NPCs (`BFS`, `Collection`, `Structural`, `East`, `Sub`, `Ext_Collection`, `Ext_BFS`) + `5` `L_ANIMSTATIC` obstacles (`Chest` / `AnimDoor`) |

*(Note: Opening the Visual Debugger overlay on initial load should list exactly **24** broken/quarantined NavMeshes and **16** repaired portal links; with `[VisualDebugger] bPromptOnRepairedPortals = false`, benign portal repairs do not interrupt normal play with a confirmation prompt.)*

---

## 1. Main Chamber: `NavmeshCrashTestRoom` (`coc NavmeshCrashTestRoom`)

### A. Valid Walkable Anchors & Null-`BSNavmeshInfo` Stations (Runtime Hooks)

| Station (`EDID`) | Bounds `(x, y)` | Scenario / Covered Hooks |
|---|---|---|
| `NAVM_ValidFloor` | `[-192..192] x [-192..192]` | Valid West/Center walkable floor for player, `NavmeshTestWalker_BFS`, and portal targets |
| `NAVM_ValidFloor_East` | `[1920..2368] x [-192..192]` | Valid East walkable floor leading to `NavmeshTestDoorToSubCell` and `NavmeshTestWalker_East` |
| `NAVM_Broken_BFS` | `[64..320] x [-192..192]` | `SafeGetNavmeshInfo_Bfs` / `BSPathingLocation` / Startup Scan (`z=1e15` null-info trigger) |
| `NAVM_Broken_BFS_West` | `[-320..-64] x [-192..192]` | West-side `BFS` coverage |
| `NAVM_Broken_ObstacleChest` | `[-448..-192] x [64..256]` | `Hook_CollectObstacleNavmeshes` & `ObstacleTask` via `NavmeshTestObstacle_Chest` |
| `NAVM_Broken_ObstacleDoor` | `[-448..-192] x [-256..-64]` | `Obstacle` handling via animated door `NavmeshTestObstacle_AnimDoor` |
| `NAVM_Broken_Collection` | `[1280..1536] x [-192..192]` | `Hook_CollectNavmeshes` & `CollectScrap/ArrayInfos` with `NavmeshTestWalker_Collection` |

### B. All 12 ESP-Constructible `NVNM` Structural Defects (`ValidateNavmeshStructureFull`)

| Station (`EDID`) | Bounds `(x, y)` | `NavmeshDefectKind` & Injected Defect |
|---|---|---|
| `NAVM_Struct_OobVertex` | `[448..576] x [64..192]` | `kOutOfBoundsVertexIndex` (`tri 0`: vertex index `99` with `4` vertices) |
| `NAVM_Struct_OobNeighbor` | `[448..576] x [-192..-64]` | `kOutOfBoundsNeighborTriangle` (`tri 0`: neighbor `42` with `2` triangles) |
| `NAVM_Struct_OobEdgeLink` | `[576..704] x [64..192]` | `kOutOfBoundsEdgeLink` (`kEdge0_Link` index `5` with `extraEdgeInfo = 0`) |
| `NAVM_Struct_OobCover` | `[576..704] x [-192..-64]` | `kOutOfBoundsCoverTriangle` (`coverTriangles = [99]`) |
| `NAVM_Struct_InvalidBounds` | `[832..960] x [64..192]` | `kInvalidGridBounds` (`gridBoundsMin.x > gridBoundsMax.x`) |
| `NAVM_Struct_InvalidSection` | `[832..960] x [-192..-64]` | `kInvalidGridSectionLength` (`columnSectionLen = -1.0`) |
| `NAVM_Struct_OobGridTri` | `[960..1088] x [-64..64]` | `kOutOfBoundsGridTriangle` (`meshGrid` references triangle `7`) |
| `NAVM_Struct_TooFewVerts` | `[1088..1216] x [64..192]` | `kTooFewVertices` (`vertices = 2 < 3`, `triangles = 0`, `gridSize = 0`) |
| `NAVM_Struct_EmptyTris` | `[1088..1216] x [-192..-64]` | `kEmptyTriangles` (`vertices = 4`, `triangles = 0`, `gridSize = 0`) |
| `NAVM_Struct_InvalidCoord` | `[1536..1664] x [64..192]` | `kInvalidVertexCoordinate` (`NaN` on vertex 3 while `0..2` stay finite for 3D markers) |
| `NAVM_Struct_OobDoorTri` | `[1536..1664] x [-192..-64]` | `kOutOfBoundsDoorTriangle` (`doorPortals[0].owningTriangleIndex = 99`) + `NavmeshTestObstacle_DoorEast` |
| `NAVM_Struct_MissingGrid` | `[1664..1792] x [64..192]` | `kMissingMeshGrid` (`triangles = 2`, `meshGrid.gridSize = 0`) |

> **Not included in static ESP (verified in C++ unit tests `NavmeshGuardTests.exe`):**  
> `kTooManyTriangles` (> 65,535 triangles, would require `>1 MB` subrecord bloat), `kExcessiveGridSize` (`gridSize > 4096` would trigger a `>400 MB` OOM allocation inside `BSNavmeshGrid::Load` prior to `Hook_LoadNVNM`), `kMeshGridCellCountMismatch` (sequential `LoadNVNM` always allocates `gridSize²` cells), and `kOutOfBoundsClosedDoorTriangle` (`closedDoors` is runtime in-memory state only).

### C. Surgical Portal Repair (`SanitizeNavmeshPortalEdges`) & Deleted Target

| Record (`EDID`) | Edge Type(s) | Tested Cases |
|---|---|---|
| `NAVM_DeletedTarget` | — | Real `NAVM` record carrying the `Deleted (0x00000020)` flag as a target for deleted-portal repairs |
| `NAVM_ValidPortalHost` | `kPortal (0)` | `1x` valid control (`NAVM_ValidFloor:0`) · `1x` OOB target tri (`99`) · `1x` quarantined target (`NAVM_Struct_OobVertex`) |
| `NAVM_PortalHost_AllDefects` | `kPortal (0)`, `kEnableDisablePortal (3)`, `kLedgeUp (1)`, `kLedgeDown (2)` | Tri 0 (`0x0807`): null FormID (`0x0`), deleted NAVM, non-NAVM (`fid_cell_int`) -> all 3 stripped! Tri 1 (`0x0807`): `kEnableDisablePortal -> deleted NAVM` stripped, **both ledge links (`1`, `2`) preserved (`0x0806`)**! |
| `NAVM_PortalHost_EdgeTypes2` | `kEnableDisablePortal (3)`, `kPortal (0)` | Explicitly tests `type = 3` for null FormID, non-NAVM (`fid_cell_int`) & OOB target tri (`NAVM_ValidFloor_East:99`) + `1x` valid `kPortal` control |

---

## 2. Second Interior Cell: `NavmeshCrashTestSubCell` (`coc NavmeshCrashTestSubCell`)

Accessible via the East load door `NavmeshTestDoorToSubCell` (`x = 2388, y = 0`) or `coc NavmeshCrashTestSubCell`:

| Station (`EDID`) | Contents |
|---|---|
| `NAVM_Sub_ValidFloor` | Walkable anchor floor (`[-256..256] x [-192..192]`) |
| `NAVM_Sub_NullInfo` | Null-info overlay with `NavmeshTestWalker_Sub` + `NavmeshTestSub_Chest` |
| `NAVM_Sub_Struct_ExtremeCoord` | `kInvalidVertexCoordinate` via **finite extreme coordinate** (`z = 2.0e14f > 1.0e14f`) |
| `NAVM_Sub_PortalHost` | `kEnableDisablePortal (3) -> quarantined target` (`NAVM_Struct_OobVertex`) + `kPortal -> OOB tri 99` + `1x` valid control |

---

## 3. Isolated Exterior: `NavmeshCrashTestExt` (`coc NavmeshCrashTestExt`)

Custom `WorldSpace` cell `NavmeshCrashTestWorld (0,0)` (also accessible via `NavmeshTestDoorToExt`):

| Station (`EDID`) | Scenario |
|---|---|
| `NAVM_ValidExtFloor` | Valid exterior floor (`[2688..2944]`) |
| `NAVM_BrokenExt_Collection` | Exterior null-info `Collection` (`NavmeshTestExtWalker_Collection`) |
| `NAVM_BrokenExt_Obstacle` | Exterior null-info `Obstacle` (`NavmeshTestExt_Chest`) |
| `NAVM_BrokenExt_BFS` | Exterior null-info `BFS` (`NavmeshTestExtWalker_BFS`) |
| `NAVM_Ext_Struct_OobGridTri` | Structural `kOutOfBoundsGridTriangle` with exterior cell metadata (`WorldSpace + (0,0)`) |
| `NAVM_Ext_Struct_MissingGrid` | Structural `kMissingMeshGrid` with exterior cell metadata |
| `NAVM_Ext_PortalHost` | `5` broken portals (`OOB tri`, `quarantined`, `deleted`, `null FormID`, `non-NAVM`) across `kPortal (0)` & `kEnableDisablePortal (3)` + `1x` valid control |

---

## Generation, Installation & Offline Validation

```powershell
python .\generate_test_room.py
python .\validate_test_room.py
```

* Vortex / MO2 package: `NavmeshInfoCrashFix_TestRoom_VortexTest.zip`
* Direct plugin file: `NavmeshInfoCrashFix_TestRoom.esp`
