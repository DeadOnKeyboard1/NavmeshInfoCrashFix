# NavmeshInfoCrashFix Testraum (`NavmeshInfoCrashFix_TestRoom.esp`)

Reproduzierbares Test-Plugin mit einem reinen `coc`-Testraum (keine Verbindung zu Tamriel) sowie einer isolierten Test-Exterior-Worldspace-Zelle (`NavmeshCrashTestWorld`) zum Testen **aller** statisch über eine `.esp` erzeugbaren Fehlerfälle, die `NavmeshInfoCrashFix` erkennt, abfängt und repariert:

- **8 × `BSNavmeshInfo == nullptr`** (Interior + Exterior über `BFS`, `Obstacle` und `Collection`)
- **7 × strukturelle NVNM-Korruptionen** mit gültiger `BSNavmeshInfo*` (`LoadNVNM` + `StartupScan` Quarantäne)
- **1 × gesunder Portal-Host** (`NAVM_ValidPortalHost`) mit 1 gültigen + 2 defekten Cross-Mesh-Portalen (`bRepairBrokenPortals = true`)

> **Wichtig:** Es wird nur `Skyrim.esm` als Master benötigt. Keine Vanilla-Records werden überschrieben.

## Dateien

- `NavmeshInfoCrashFix_TestRoom.esp` — Direkt verwendbare `.esp` (in `Skyrim Special Edition\Data\` kopieren und aktivieren).
- `NavmeshInfoCrashFix_TestRoom_VortexTest.zip` — Paketiertes Archiv für Vortex / MO2.
- `generate_test_room.py` — Reproduzierbarer Python-Generator.
- `validate_test_room.py` — Statischer Binär-Validator gegen `Skyrim.esm` und Engine-Offsets.

## Erreichbarkeit (nur per `coc`)

- **Interior-Testraum:** `coc NavmeshCrashTestRoom`
- **Isolierte Test-Exterior-Zelle (`NavmeshCrashTestWorld`, Koordinate `(0, 0)`):** `coc NavmeshCrashTestExt`
  (alternativ über die Ladetür ganz im Westen von `NavmeshCrashTestRoom`).

## Enthaltene Test-Stationen (bei Ladeindex `01` direkt nach `Skyrim.esm`)

### 1. Interior — `BSNavmeshInfo == nullptr` (`coc NavmeshCrashTestRoom`)

| Station | Position | `NAVM` EDID | Ausgelöste Quelle | Mechanismus |
| :--- | :--- | :--- | :--- | :--- |
| Mitte (BFS Ost) | `(192, 0, 4)` | `NAVM_Broken_BFS` | `"BFS"` | Überlappt `NAVM_ValidFloor`; `NavmeshTestWalker_BFS` läuft im 256-Radius |
| Mitte (BFS West) | `(-192, 0, 4)` | `NAVM_Broken_BFS_West` | `"BFS"` | Zweiter BFS-Überlappungsbereich westlich des Spawns |
| Nordwest (Truhe) | `(-320, +160, 4)` | `NAVM_Broken_ObstacleChest` | `"Obstacle"` | Direkt unter `UnownedChest`; feuert bei `ObstacleCellAttach` + `ObstacleTask` |
| Südwest (Schwenktür) | `(-320, -160, 4)` | `NAVM_Broken_ObstacleDoor` | `"Obstacle"` | Direkt unter `FarmhouseAnimDoor01`; feuert bei Attach sowie Öffnen/Schließen (`E`) |
| Ost-Alkov | `(1408, 0, 4)` | `NAVM_Broken_Collection` | `"Collection"` | Isoliert (>1088 Einheiten); `NavmeshTestWalker_Collection` triggert `Hook_CollectNavmeshes` |

### 2. Interior — Strukturelle NVNM-Defekte (mit gültiger `BSNavmeshInfo*`)

Werden bereits beim Laden in `Hook_LoadNVNM` (und im `StartupScan`) erkannt, neutralisiert (`gridSize = 0`) und lock-frei quarantiniert:

| Position | `NAVM` EDID | Erwarteter Defekt (`reason=...`) |
| :--- | :--- | :--- |
| `(512, +128, 4)` | `NAVM_Struct_OobVertex` | `out-of-bounds triangle vertex index` (`index=99`) |
| `(512, -128, 4)` | `NAVM_Struct_OobNeighbor` | `out-of-bounds neighbor triangle index` (`index=42`) |
| `(640, +128, 4)` | `NAVM_Struct_OobEdgeLink` | `out-of-bounds linked edge info index` (`index=5`) |
| `(640, -128, 4)` | `NAVM_Struct_OobCover` | `out-of-bounds cover triangle index` (`tri=99`) |
| `(896, +128, 4)` | `NAVM_Struct_InvalidBounds` | `invalid meshGrid bounds` |
| `(896, -128, 4)` | `NAVM_Struct_InvalidSection` | `invalid meshGrid section length` |
| `(1024, 0, 4)` | `NAVM_Struct_OobGridTri` | `out-of-bounds meshGrid triangle index` (`tri=7`) |

### 3. Interior — Chirurgische Cross-Mesh-Portal-Reparatur (`bRepairBrokenPortals = true`)

| Position | `NAVM` EDID | Enthaltene Portale (`extraEdgeInfo`) | Erwartetes Verhalten |
| :--- | :--- | :--- | :--- |
| `(768, 0, 4)` | `NAVM_ValidPortalHost` | `extra[0]` → `NAVM_ValidFloor` Tri `0` (gültig)<br>`extra[1]` → `NAVM_ValidFloor` Tri `99` (OOB)<br>`extra[2]` → `NAVM_Struct_OobVertex` Tri `0` (quarantiniert) | `NAVM_ValidPortalHost` bleibt aktiv; **nur** `extra[1]` und `extra[2]` werden im `StartupScan` Pass 2 sauber getrennt & geloggt |

### 4. Isolierte Exterior-Zelle (`coc NavmeshCrashTestExt`, `NavmeshCrashTestWorld (0, 0)`)

| Station | Position | `NAVM` EDID | Ausgelöste Quelle | Besonderheit |
| :--- | :--- | :--- | :--- | :--- |
| West-Plattform | `(1280, 2048, 4)` | `NAVM_BrokenExt_Collection` | `"Collection"` | `worldspace="NavmeshCrashTestWorld", coords=(0, 0)` |
| Mittel-Plattform | `(2048, 2176, 4)` | `NAVM_BrokenExt_Obstacle` | `"Obstacle"` | Direkt unter `UnownedChest` |
| Ost-Plattform | `(2944, 2048, 4)` | `NAVM_BrokenExt_BFS` | `"BFS"` | Überlappt `NAVM_ValidExtFloor` |

## Erwartete Verifikation im Spiel

1. Spiel mit `NavmeshInfoCrashFix.dll`, `NavmeshInfoCrashFix.ini` (`bEnabled = true`, `bRepairBrokenPortals = true`) und aktiviertem `NavmeshInfoCrashFix_TestRoom.esp` starten.
2. Direkt nach dem Laden des Spielstands erscheint die einmalige Startup-Scan-HUD-Meldung:
   `NavmeshInfoCrashFix: Startup scan safeguarded 15 broken NavMeshes and 2 portal links - see SKSE log`
   (8 × `null BSNavmeshInfo` + 7 × strukturelle Defekte = **15**, plus **2** reparierte Portale auf `NAVM_ValidPortalHost`).
3. Per `coc NavmeshCrashTestRoom` in den Testraum wechseln: kein CTD, alle 3 Walker laufen fehlerfrei, westliche Tür (`(-320, -160)`) per `E` öffnen/schließen, anschließend per Ladetür oder `coc NavmeshCrashTestExt` in die Exterior-Zelle wechseln.
