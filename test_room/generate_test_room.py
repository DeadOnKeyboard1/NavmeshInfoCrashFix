#!/usr/bin/env python3
"""
Generates NavmeshInfoCrashFix_TestRoom.esp:
A standalone Skyrim SE/AE plugin containing a coc-only interior test chamber
(NavmeshCrashTestRoom) and an isolated custom exterior worldspace cell
(NavmeshCrashTestExt) unreachable from Tamriel, covering every static/engine-loadable
broken navmesh & portal scenario detected and repaired by NavmeshInfoCrashFix:
  - Null BSNavmeshInfo* across BFS, Collection, Obstacle (Chest & AnimDoor), Interior & Exterior
  - Structural NVNM corruptions with valid BSNavmeshInfo*:
      * Out-of-bounds vertex index (kOutOfBoundsVertexIndex)
      * Out-of-bounds neighbor triangle (kOutOfBoundsNeighborTriangle)
      * Out-of-bounds linked edge info (kOutOfBoundsEdgeLink)
      * Out-of-bounds cover triangle (kOutOfBoundsCoverTriangle)
      * Invalid meshGrid bounds (kInvalidGridBounds)
      * Invalid meshGrid section length (kInvalidGridSectionLength)
      * Out-of-bounds meshGrid triangle (kOutOfBoundsGridTriangle)
  - Surgical cross-mesh portal repair (bRepairBrokenPortals):
      * Healthy host NavMesh with 1 valid portal + 1 OOB target triangle portal +
        1 portal targeting a quarantined NavMesh (only the 2 broken edges are disconnected).

All vanilla references are read-only Skyrim.esm FormIDs (0x00xxxxxx).
Zero vanilla records are modified or overridden.
"""

from __future__ import annotations

import math
import pathlib
import struct
import zipfile


SCRIPT_DIR = pathlib.Path(__file__).resolve().parent
OUT_ESP = SCRIPT_DIR / "NavmeshInfoCrashFix_TestRoom.esp"
OUT_ZIP = SCRIPT_DIR / "NavmeshInfoCrashFix_TestRoom_VortexTest.zip"

# ---------------------------------------------------------------------------
# Verified vanilla Skyrim.esm FormIDs (master 0x00xxxxxx)
# ---------------------------------------------------------------------------
VANILLA_STAT_COC_MARKER = 0x00000032
VANILLA_STAT_NOR_MID = 0x00013F81         # NorRmSmMid01 (256x256 floor+ceiling)
VANILLA_STAT_NOR_FLOOR = 0x0002B899       # NorRmSmMidFloorOnly01 (256x256 open floor)
VANILLA_STAT_NOR_WALL_FRONT = 0x00013F82  # NorRmSmWallFront01 (+Y side at rz=0)
VANILLA_STAT_NOR_WALL_SIDE = 0x00013F86   # NorRmSmWallSide01 (-X side at rz=0)
VANILLA_STAT_NOR_COR_IN = 0x00013F7C      # NorRmSmCorIn01 (-X/+Y inner corner at rz=0)

VANILLA_LIGH_CANDLE = 0x00088237          # DefaultCandleLight01
VANILLA_CONT_CHEST = 0x000EA299           # UnownedChest (Chest01.nif -> L_ANIMSTATIC obstacle)
VANILLA_DOOR_ANIM = 0x000C78A3            # FarmhouseAnimDoor01 (L_ANIMSTATIC obstacle)
VANILLA_DOOR_LOAD = 0x000F1C16            # NorDoorSmLoad01MinUse (Load door)

VANILLA_NPC_FARMER = 0x000BD75E           # WEDL14Farmer (ImperialRace, clean clothes/face)
VANILLA_RACE_IMPERIAL = 0x00013744        # ImperialRace
VANILLA_PACK_SANDBOX_256 = 0x000956B8     # DefaultSandboxCurrentLocation256

VANILLA_LTMP_INTERIOR = 0x000300E2        # ThalmorEmbassy05 Lighting Template (LGTM)
VANILLA_IMGS_INTERIOR = 0x0002EDEB        # ThalmorEmbassy05 ImageSpace (IMGS)


# ---------------------------------------------------------------------------
# Low-level TES4 / SSE binary record serializers
# ---------------------------------------------------------------------------
def sub(tag: bytes, payload: bytes) -> bytes:
    assert len(tag) == 4
    assert len(payload) <= 0xFFFF
    return tag + struct.pack("<H", len(payload)) + payload


def sub_zstr(tag: bytes, text: str) -> bytes:
    return sub(tag, text.encode("utf-8") + b"\x00")


def sub_u32(tag: bytes, val: int) -> bytes:
    return sub(tag, struct.pack("<I", val))


def sub_u16(tag: bytes, val: int) -> bytes:
    return sub(tag, struct.pack("<H", val))


def sub_f32(tag: bytes, val: float) -> bytes:
    return sub(tag, struct.pack("<f", val))


def record(tag: bytes, fid: int, subrecords: list[bytes], flags: int = 0) -> bytes:
    assert len(tag) == 4
    payload = b"".join(subrecords)
    # 24-byte SSE record header: tag(4), dataSize(4), flags(4), formID(4), vc1(2), vc2(2), ver(2), unk(2)
    return tag + struct.pack("<IIIHH", len(payload), flags, fid, 0, 0) + b"\x2c\x00\x00\x00" + payload


def grup(label: bytes, gtype: int, children: list[bytes]) -> bytes:
    assert len(label) == 4
    payload = b"".join(children)
    size = 24 + len(payload)
    # 24-byte SSE GRUP header: "GRUP"(4), groupSize(4), label(4), groupType(4), stamp(2)+unk(2)+ver/unk(4)
    return b"GRUP" + struct.pack("<I4sIII", size, label, gtype, 0, 0) + payload


def count_nodes(chunks: list[bytes]) -> int:
    """Count total records and GRUPs across serialized top-level chunks for HEDR.numRecords."""
    total = 0

    def walk(buf: bytes) -> None:
        nonlocal total
        pos = 0
        n = len(buf)
        while pos + 24 <= n:
            tag = buf[pos:pos + 4]
            total += 1
            if tag == b"GRUP":
                gsize = struct.unpack_from("<I", buf, pos + 4)[0]
                walk(buf[pos + 24:pos + gsize])
                pos += gsize
            else:
                dsize = struct.unpack_from("<I", buf, pos + 4)[0]
                pos += 24 + dsize

    for chunk in chunks:
        walk(chunk)
    return total


# ---------------------------------------------------------------------------
# Subrecord builders
# ---------------------------------------------------------------------------
def build_nvnm(
    *,
    worldspace_fid: int,
    cell_or_grid: int,
    min_x: float,
    max_x: float,
    min_y: float,
    max_y: float,
    z: float,
    edid: str,
    trigger_null_info: bool = False,
    defect: str | None = None,
    extra_edges: list[tuple[int, int, int]] | None = None,
    tri0_override: tuple[int, int, int, int, int, int, int, int] | None = None,
    tri1_override: tuple[int, int, int, int, int, int, int, int] | None = None,
) -> list[bytes]:
    """
    Build a 2-triangle quad BSNavmesh (NVNM v12).
    Supports:
      - trigger_null_info: appends an unreferenced vertex at z=1.0e15f so NavMeshInfoMap
        destroys BSNavmeshInfo (unk110 == nullptr).
      - defect: injects a specific structural NVNM corruption while keeping BSNavmeshInfo valid:
          * "oob_vertex"       -> kOutOfBoundsVertexIndex
          * "oob_neighbor"     -> kOutOfBoundsNeighborTriangle
          * "oob_edge_link"    -> kOutOfBoundsEdgeLink
          * "oob_cover"        -> kOutOfBoundsCoverTriangle
          * "invalid_bounds"   -> kInvalidGridBounds
          * "invalid_section"  -> kInvalidGridSectionLength
          * "oob_grid_tri"     -> kOutOfBoundsGridTriangle
      - extra_edges: list of (type_u32, otherMeshID_u32, targetTriangle_u16) serialized as 10-byte
        NVNM edge-extra-info entries.
    """
    cx = 0.5 * (min_x + max_x)
    cy = 0.5 * (min_y + max_y)

    vertices = [
        (min_x, min_y, z),  # 0: SW
        (max_x, min_y, z),  # 1: SE
        (max_x, max_y, z),  # 2: NE
        (min_x, max_y, z),  # 3: NW
    ]
    if trigger_null_info:
        vertices.append((cx, cy, 1.0e15))

    # Diagonal edge 2 (v2 -> v0 vs v0 -> v2) shared cleanly across the two triangles
    # Flag 0x0800 matches Skyrim.esm walkable ground triangles
    t0 = tri0_override or (0, 1, 2, -1, -1, 1, 0x0800, 0x0000)
    t1 = tri1_override or (2, 3, 0, -1, -1, 0, 0x0800, 0x0000)

    cover_tris: list[int] = []
    col_len = max_x - min_x
    row_len = max_y - min_y
    b_min = (min_x, min_y, z - 16.0)
    b_max = (max_x, max_y, z + 32.0)
    grid_tris = [0, 1]

    if defect == "oob_vertex":
        t0 = (0, 1, 99, -1, -1, 1, 0x0800, 0x0000)
    elif defect == "oob_neighbor":
        t0 = (0, 1, 2, 42, -1, 1, 0x0800, 0x0000)
    elif defect == "oob_edge_link":
        # kEdge0_Link (0x0001) set, edge 0 index = 5 with extraEdgeInfo count = 0
        t0 = (0, 1, 2, 5, -1, 1, 0x0801, 0x0000)
    elif defect == "oob_cover":
        cover_tris = [99]
    elif defect == "invalid_bounds":
        b_min = (max_x + 64.0, min_y, z - 16.0)
        b_max = (min_x, max_y, z + 32.0)
    elif defect == "invalid_section":
        col_len = -1.0
    elif defect == "oob_grid_tri":
        grid_tris = [0, 7]
    elif defect is not None:
        raise ValueError(f"Unknown defect kind: {defect!r}")

    tris = [t0, t1]
    edges = extra_edges or []

    parts = [
        struct.pack("<IIII", 12, 0xA5E9A03C, worldspace_fid, cell_or_grid),
        struct.pack("<I", len(vertices)),
        b"".join(struct.pack("<fff", *v) for v in vertices),
        struct.pack("<I", len(tris)),
        b"".join(struct.pack("<3H3hHH", *t) for t in tris),
        struct.pack("<I", len(edges)),
        b"".join(struct.pack("<IIH", etype, target_fid, target_tri) for etype, target_fid, target_tri in edges),
        struct.pack("<I", 0),  # doorPortals count
        struct.pack("<I", len(cover_tris)),
        b"".join(struct.pack("<H", ct) for ct in cover_tris),
        struct.pack("<Iff3f3f", 1, col_len, row_len, *b_min, *b_max),
        struct.pack("<I", len(grid_tris)) + b"".join(struct.pack("<H", gt) for gt in grid_tris),
    ]
    nvnm_bytes = b"".join(parts)

    return [
        sub_zstr(b"EDID", edid),
        sub(b"NVER", struct.pack("<I", 12)),
        sub(b"NVNM", nvnm_bytes),
    ]


def build_refr(
    fid: int,
    base_fid: int,
    x: float,
    y: float,
    z: float,
    rz: float = 0.0,
    edid: str | None = None,
    xtel: tuple[int, float, float, float, float] | None = None,
    persistent: bool = False,
) -> bytes:
    subs: list[bytes] = []
    if edid:
        subs.append(sub_zstr(b"EDID", edid))
    subs.append(sub_u32(b"NAME", base_fid))
    if xtel is not None:
        dest_fid, dx, dy, dz, drz = xtel
        subs.append(
            sub(
                b"XTEL",
                struct.pack("<I6fI", dest_fid, dx, dy, dz, 0.0, 0.0, drz, 0),
            )
        )
    subs.append(sub(b"DATA", struct.pack("<6f", x, y, z, 0.0, 0.0, rz)))
    flags = 0x00000400 if persistent else 0x00000000
    return record(b"REFR", fid, subs, flags=flags)


def build_achr(
    fid: int,
    npc_fid: int,
    x: float,
    y: float,
    z: float,
    rz: float = 0.0,
    edid: str | None = None,
) -> bytes:
    subs: list[bytes] = []
    if edid:
        subs.append(sub_zstr(b"EDID", edid))
    subs.append(sub_u32(b"NAME", npc_fid))
    subs.append(sub(b"DATA", struct.pack("<6f", x, y, z, 0.0, 0.0, rz)))
    return record(b"ACHR", fid, subs, flags=0x00000400)


def main() -> None:
    # Start local FormIDs at 0x01000834 (decimal local offset 2100 -> Cell Block 0, SubBlock 0)
    next_id = 0x01000834

    def alloc(count: int = 1) -> int:
        nonlocal next_id
        fid = next_id
        next_id += count
        return fid

    # Pre-allocate FormIDs cleanly so cross-references (XTEL doors, cells, world) resolve cleanly
    fid_cell_int = alloc()            # 0x01000834 -> NavmeshCrashTestRoom
    fid_npc_walker = alloc()          # 0x01000835 -> NavmeshTestWalker (NPC_)
    fid_wrld = alloc()                # 0x01000836 -> NavmeshCrashTestWorld
    fid_wrld_persist_cell = alloc()   # 0x01000837 -> Persistent cell of WRLD
    fid_cell_ext = alloc()            # 0x01000838 -> NavmeshCrashTestExt (0,0)
    fid_door_to_ext = alloc()         # 0x01000839 -> Persistent load door in interior
    fid_door_to_int = alloc()         # 0x0100083A -> Persistent return door in exterior

    # -----------------------------------------------------------------------
    # 1. NPC_ GRUP: peaceful sandboxing villager cloned cleanly via TPLT
    # -----------------------------------------------------------------------
    npc_acbs = struct.pack("<IHHhhHHHIhh", 0x00000012, 0, 0, 1, 0, 0, 100, 35, 0x019F, 0, 0)
    npc_aidt = bytes.fromhex("0002320300020000000000000000000000000000")
    npc_rec = record(
        b"NPC_",
        fid_npc_walker,
        [
            sub_zstr(b"EDID", "NavmeshTestWalker"),
            sub(b"OBND", b"\x00" * 12),
            sub(b"ACBS", npc_acbs),
            sub_u32(b"TPLT", VANILLA_NPC_FARMER),
            sub_u32(b"RNAM", VANILLA_RACE_IMPERIAL),
            sub(b"AIDT", npc_aidt),
            sub_u32(b"PKID", VANILLA_PACK_SANDBOX_256),
            sub_zstr(b"FULL", "Navmesh Test Walker"),
            sub(b"DATA", b""),
        ],
    )
    grup_npc = grup(b"NPC_", 0, [npc_rec])

    # -----------------------------------------------------------------------
    # 2. Interior Test Cell: NavmeshCrashTestRoom (9 x 3 Nordic chamber)
    # -----------------------------------------------------------------------
    int_xcll = bytes.fromhex(
        "58585200"  # Ambient RGBX
        "40403800"  # Directional
        "3c3c4400"  # Fog Near
        "00000000"  # Fog Near Dist (0.0)
        "00409c45"  # Fog Far Dist (5000.0)
        "00000000"  # Rot XY
        "5a000000"  # Rot Z
        "00000000"
        "00204b46"  # Clip Dist (13000.0)
        "3333333f"  # Fog Power
        "48484000"  # Amb +X
        "40403800"  # Amb -X
        "48484400"  # Amb +Y
        "42423c00"  # Amb -Y
        "50504800"  # Amb +Z
        "30302c00"  # Amb -Z
        "00000000"
        "0000803f"  # Specular / Fresnel (1.0)
        "4b636100"
        "0000803f"
        "00409c45"
        "0080bb45"
        "00000000"
    )
    assert len(int_xcll) == 92

    int_cell_rec = record(
        b"CELL",
        fid_cell_int,
        [
            sub_zstr(b"EDID", "NavmeshCrashTestRoom"),
            sub_zstr(b"FULL", "Navmesh Crash Test Room"),
            sub_u16(b"DATA", 0x0001),  # IsInteriorCell (no water)
            sub(b"XCLL", int_xcll),
            sub_u32(b"LTMP", VANILLA_LTMP_INTERIOR),
            sub_f32(b"XCLW", -10000.0),
            sub_u32(b"XCIM", VANILLA_IMGS_INTERIOR),
        ],
    )

    int_persist = [
        # Load door against West wall (-596, 0, 0) -> teleports to NavmeshCrashTestExt
        build_refr(
            fid_door_to_ext,
            VANILLA_DOOR_LOAD,
            -596.0,
            0.0,
            0.0,
            rz=0.0,
            edid="NavmeshTestDoorToExt",
            xtel=(fid_door_to_int, 2048.0, 1856.0, 8.0, 0.0),
            persistent=True,
        ),
        # Walker 1 (Center BFS station): stands on NAVM_ValidFloor overlapping NAVM_Broken_BFS
        build_achr(
            alloc(),
            fid_npc_walker,
            32.0,
            96.0,
            8.0,
            rz=0.0,
            edid="NavmeshTestWalker_BFS",
        ),
        # Walker 2 (Far East Collection station): isolated > 1088 units East on NAVM_Broken_Collection
        build_achr(
            alloc(),
            fid_npc_walker,
            1408.0,
            0.0,
            8.0,
            rz=math.pi,
            edid="NavmeshTestWalker_Collection",
        ),
        # Walker 3 (Mid-East Structural & Portal station): walks near NAVM_ValidPortalHost + structural defects
        build_achr(
            alloc(),
            fid_npc_walker,
            768.0,
            0.0,
            8.0,
            rz=math.pi,
            edid="NavmeshTestWalker_Structural",
        ),
    ]

    int_temp: list[bytes] = [
        build_refr(
            alloc(),
            VANILLA_STAT_COC_MARKER,
            0.0,
            0.0,
            8.0,
            rz=0.0,
            edid="NavmeshTestRoom_COC",
        ),
    ]

    # Build enclosed 9 x 3 Nordic chamber: x in [-512 .. +1536], y in [-256, 0, +256]
    xs = [-512.0, -256.0, 0.0, 256.0, 512.0, 768.0, 1024.0, 1280.0, 1536.0]
    int_temp.append(build_refr(alloc(), VANILLA_STAT_NOR_COR_IN, -512.0, 256.0, 0.0, 0.0))
    int_temp.append(build_refr(alloc(), VANILLA_STAT_NOR_COR_IN, 1536.0, 256.0, 0.0, math.pi / 2.0))
    int_temp.append(build_refr(alloc(), VANILLA_STAT_NOR_COR_IN, 1536.0, -256.0, 0.0, math.pi))
    int_temp.append(build_refr(alloc(), VANILLA_STAT_NOR_COR_IN, -512.0, -256.0, 0.0, 1.5 * math.pi))
    int_temp.append(build_refr(alloc(), VANILLA_STAT_NOR_WALL_SIDE, -512.0, 0.0, 0.0, 0.0))
    int_temp.append(build_refr(alloc(), VANILLA_STAT_NOR_WALL_SIDE, 1536.0, 0.0, 0.0, math.pi))
    for x in xs[1:-1]:
        int_temp.append(build_refr(alloc(), VANILLA_STAT_NOR_WALL_FRONT, x, 256.0, 0.0, 0.0))
        int_temp.append(build_refr(alloc(), VANILLA_STAT_NOR_MID, x, 0.0, 0.0, 0.0))
        int_temp.append(build_refr(alloc(), VANILLA_STAT_NOR_WALL_FRONT, x, -256.0, 0.0, math.pi))

    for lx in [-384.0, -128.0, 128.0, 512.0, 1024.0, 1408.0]:
        int_temp.append(build_refr(alloc(), VANILLA_LIGH_CANDLE, lx, 0.0, 224.0, 0.0))

    # West Obstacle Objects (L_ANIMSTATIC meshes overlapping broken NAVMs)
    int_temp.append(
        build_refr(
            alloc(),
            VANILLA_CONT_CHEST,
            -320.0,
            160.0,
            0.0,
            rz=0.0,
            edid="NavmeshTestObstacle_Chest",
        )
    )
    int_temp.append(
        build_refr(
            alloc(),
            VANILLA_DOOR_ANIM,
            -320.0,
            -160.0,
            0.0,
            rz=0.0,
            edid="NavmeshTestObstacle_AnimDoor",
        )
    )

    # -----------------------------------------------------------------------
    # Interior NavMeshes:
    # A. Valid Anchor + Null-BSNavmeshInfo stations (BFS / Obstacle / Collection)
    # -----------------------------------------------------------------------
    fid_navm_valid = alloc()
    int_temp.append(
        record(
            b"NAVM",
            fid_navm_valid,
            build_nvnm(
                worldspace_fid=0,
                cell_or_grid=fid_cell_int,
                min_x=-192.0,
                max_x=192.0,
                min_y=-192.0,
                max_y=192.0,
                z=4.0,
                trigger_null_info=False,
                edid="NAVM_ValidFloor",
            ),
        )
    )

    fid_navm_bfs = alloc()
    int_temp.append(
        record(
            b"NAVM",
            fid_navm_bfs,
            build_nvnm(
                worldspace_fid=0,
                cell_or_grid=fid_cell_int,
                min_x=64.0,
                max_x=320.0,
                min_y=-192.0,
                max_y=192.0,
                z=4.0,
                trigger_null_info=True,
                edid="NAVM_Broken_BFS",
            ),
        )
    )

    fid_navm_bfs2 = alloc()
    int_temp.append(
        record(
            b"NAVM",
            fid_navm_bfs2,
            build_nvnm(
                worldspace_fid=0,
                cell_or_grid=fid_cell_int,
                min_x=-320.0,
                max_x=-64.0,
                min_y=-192.0,
                max_y=192.0,
                z=4.0,
                trigger_null_info=True,
                edid="NAVM_Broken_BFS_West",
            ),
        )
    )

    fid_navm_obs_chest = alloc()
    int_temp.append(
        record(
            b"NAVM",
            fid_navm_obs_chest,
            build_nvnm(
                worldspace_fid=0,
                cell_or_grid=fid_cell_int,
                min_x=-448.0,
                max_x=-192.0,
                min_y=64.0,
                max_y=256.0,
                z=4.0,
                trigger_null_info=True,
                edid="NAVM_Broken_ObstacleChest",
            ),
        )
    )

    fid_navm_obs_door = alloc()
    int_temp.append(
        record(
            b"NAVM",
            fid_navm_obs_door,
            build_nvnm(
                worldspace_fid=0,
                cell_or_grid=fid_cell_int,
                min_x=-448.0,
                max_x=-192.0,
                min_y=-256.0,
                max_y=-64.0,
                z=4.0,
                trigger_null_info=True,
                edid="NAVM_Broken_ObstacleDoor",
            ),
        )
    )

    fid_navm_coll = alloc()
    int_temp.append(
        record(
            b"NAVM",
            fid_navm_coll,
            build_nvnm(
                worldspace_fid=0,
                cell_or_grid=fid_cell_int,
                min_x=1280.0,
                max_x=1536.0,
                min_y=-192.0,
                max_y=192.0,
                z=4.0,
                trigger_null_info=True,
                edid="NAVM_Broken_Collection",
            ),
        )
    )

    # -----------------------------------------------------------------------
    # B. Structural NVNM Defect stations (valid BSNavmeshInfo*, corrupt NVNM!)
    #    Placed along the Mid-East corridor x in [448..1088]
    # -----------------------------------------------------------------------
    structural_specs = [
        ("NAVM_Struct_OobVertex",      "oob_vertex",      448.0, 576.0,  64.0, 192.0),
        ("NAVM_Struct_OobNeighbor",    "oob_neighbor",    448.0, 576.0, -192.0, -64.0),
        ("NAVM_Struct_OobEdgeLink",    "oob_edge_link",   576.0, 704.0,  64.0, 192.0),
        ("NAVM_Struct_OobCover",       "oob_cover",       576.0, 704.0, -192.0, -64.0),
        ("NAVM_Struct_InvalidBounds",  "invalid_bounds",  832.0, 960.0,  64.0, 192.0),
        ("NAVM_Struct_InvalidSection", "invalid_section", 832.0, 960.0, -192.0, -64.0),
        ("NAVM_Struct_OobGridTri",     "oob_grid_tri",    960.0, 1088.0, -64.0, 64.0),
    ]
    structural_fids: list[tuple[str, str, int]] = []
    for edid, defect_kind, x0, x1, y0, y1 in structural_specs:
        fid = alloc()
        structural_fids.append((edid, defect_kind, fid))
        int_temp.append(
            record(
                b"NAVM",
                fid,
                build_nvnm(
                    worldspace_fid=0,
                    cell_or_grid=fid_cell_int,
                    min_x=x0,
                    max_x=x1,
                    min_y=y0,
                    max_y=y1,
                    z=4.0,
                    trigger_null_info=False,
                    defect=defect_kind,
                    edid=edid,
                ),
            )
        )

    # -----------------------------------------------------------------------
    # C. Surgical Cross-Mesh Portal Repair station (bRepairBrokenPortals=true)
    #    Healthy host NavMesh at (704..832, -64..64) with 3 portal edges:
    #      - extra[0]: VALID kPortal -> NAVM_ValidFloor tri 0 (must remain intact)
    #      - extra[1]: BROKEN kPortal -> NAVM_ValidFloor tri 99 (OOB target tri -> disconnected)
    #      - extra[2]: BROKEN kPortal -> NAVM_Struct_OobVertex tri 0 (quarantined target -> disconnected)
    # -----------------------------------------------------------------------
    fid_navm_portal_host = alloc()
    fid_struct_oob_vtx = structural_fids[0][2]
    int_temp.append(
        record(
            b"NAVM",
            fid_navm_portal_host,
            build_nvnm(
                worldspace_fid=0,
                cell_or_grid=fid_cell_int,
                min_x=704.0,
                max_x=832.0,
                min_y=-64.0,
                max_y=64.0,
                z=4.0,
                trigger_null_info=False,
                edid="NAVM_ValidPortalHost",
                extra_edges=[
                    (0, fid_navm_valid, 0),       # 0: healthy portal
                    (0, fid_navm_valid, 99),      # 1: OOB target portal triangle
                    (0, fid_struct_oob_vtx, 0),   # 2: quarantined target NavMesh
                ],
                # tri0: edge 0 -> extra[0] (link), edge 1 -> extra[1] (link), edge 2 -> tri 1
                tri0_override=(0, 1, 2, 0, 1, 1, 0x0803, 0x0000),
                # tri1: edge 0 -> extra[2] (link), edge 1 -> -1, edge 2 -> tri 0
                tri1_override=(2, 3, 0, 2, -1, 0, 0x0801, 0x0000),
            ),
        )
    )

    cell_fid_le = struct.pack("<I", fid_cell_int)
    cell_children = grup(
        cell_fid_le,
        6,
        [
            grup(cell_fid_le, 8, int_persist),
            grup(cell_fid_le, 9, int_temp),
        ],
    )
    grup_cell = grup(
        b"CELL",
        0,
        [
            grup(
                struct.pack("<I", 0),
                2,
                [
                    grup(
                        struct.pack("<I", 0),
                        3,
                        [int_cell_rec, cell_children],
                    )
                ],
            )
        ],
    )

    # -----------------------------------------------------------------------
    # 3. Isolated Exterior Worldspace: NavmeshCrashTestWorld -> NavmeshCrashTestExt (0,0)
    # -----------------------------------------------------------------------
    wrld_rec = record(
        b"WRLD",
        fid_wrld,
        [
            sub_zstr(b"EDID", "NavmeshCrashTestWorld"),
            sub_zstr(b"FULL", "Navmesh Crash Test World"),
            sub_u32(b"NAM2", 0x00000018),
            sub_u32(b"NAM3", 0x00000018),
            sub_f32(b"NAM4", 0.0),
            sub(b"DNAM", struct.pack("<ff", -1000.0, -20000.0)),
            sub(b"MNAM", b"\x00" * 28),
            sub(b"ONAM", struct.pack("<4f", 1.0, 0.0, 0.0, 0.0)),
            sub_f32(b"NAMA", 1.0),
            sub(b"DATA", b"\x01"),  # Small World
            sub(b"NAM0", struct.pack("<ff", -4096.0, -4096.0)),
            sub(b"NAM9", struct.pack("<ff", 8192.0, 8192.0)),
        ],
    )

    wrld_persist_cell_rec = record(
        b"CELL",
        fid_wrld_persist_cell,
        [
            sub_u16(b"DATA", 0x0002),
            sub(b"XCLC", struct.pack("<iii", 0, 0, 0)),
            sub_u32(b"LTMP", 0),
            sub(b"XCLW", struct.pack("<I", 0x7F7FFFFF)),
        ],
        flags=0x00000400,
    )
    wrld_persist_fid_le = struct.pack("<I", fid_wrld_persist_cell)
    wrld_persist_refs = [
        build_refr(
            fid_door_to_int,
            VANILLA_DOOR_LOAD,
            2048.0,
            1720.0,
            0.0,
            rz=math.pi / 2.0,
            edid="NavmeshTestDoorToInt",
            xtel=(fid_door_to_ext, -448.0, 0.0, 8.0, math.pi / 2.0),
            persistent=True,
        ),
        build_achr(
            alloc(),
            fid_npc_walker,
            1280.0,
            2048.0,
            8.0,
            rz=0.0,
            edid="NavmeshTestExtWalker_Collection",
        ),
        build_achr(
            alloc(),
            fid_npc_walker,
            2816.0,
            2048.0,
            8.0,
            rz=math.pi,
            edid="NavmeshTestExtWalker_BFS",
        ),
    ]
    wrld_persist_children = grup(
        wrld_persist_fid_le,
        6,
        [grup(wrld_persist_fid_le, 8, wrld_persist_refs)],
    )

    ext_cell_rec = record(
        b"CELL",
        fid_cell_ext,
        [
            sub_zstr(b"EDID", "NavmeshCrashTestExt"),
            sub_zstr(b"FULL", "Navmesh Crash Test Exterior"),
            sub_u16(b"DATA", 0x0002),
            sub(b"XCLC", struct.pack("<iii", 0, 0, 0)),
            sub_u32(b"LTMP", 0),
            sub(b"XCLW", struct.pack("<I", 0x7F7FFFFF)),
        ],
    )
    ext_temp: list[bytes] = [
        build_refr(
            alloc(),
            VANILLA_STAT_COC_MARKER,
            2048.0,
            2048.0,
            8.0,
            rz=0.0,
            edid="NavmeshTestExt_COC",
        ),
        build_refr(
            alloc(),
            VANILLA_CONT_CHEST,
            2048.0,
            2176.0,
            0.0,
            rz=0.0,
            edid="NavmeshTestExt_Chest",
        ),
    ]
    for ex in range(1024, 3073, 256):
        for ey in (1792.0, 2048.0, 2304.0):
            ext_temp.append(build_refr(alloc(), VANILLA_STAT_NOR_FLOOR, float(ex), ey, 0.0, 0.0))

    fid_navm_ext_coll = alloc()
    ext_temp.append(
        record(
            b"NAVM",
            fid_navm_ext_coll,
            build_nvnm(
                worldspace_fid=fid_wrld,
                cell_or_grid=0,
                min_x=1152.0,
                max_x=1408.0,
                min_y=1920.0,
                max_y=2176.0,
                z=4.0,
                trigger_null_info=True,
                edid="NAVM_BrokenExt_Collection",
            ),
        )
    )

    fid_navm_ext_obs = alloc()
    ext_temp.append(
        record(
            b"NAVM",
            fid_navm_ext_obs,
            build_nvnm(
                worldspace_fid=fid_wrld,
                cell_or_grid=0,
                min_x=1920.0,
                max_x=2176.0,
                min_y=2048.0,
                max_y=2304.0,
                z=4.0,
                trigger_null_info=True,
                edid="NAVM_BrokenExt_Obstacle",
            ),
        )
    )

    fid_navm_ext_valid = alloc()
    ext_temp.append(
        record(
            b"NAVM",
            fid_navm_ext_valid,
            build_nvnm(
                worldspace_fid=fid_wrld,
                cell_or_grid=0,
                min_x=2688.0,
                max_x=2944.0,
                min_y=1920.0,
                max_y=2176.0,
                z=4.0,
                trigger_null_info=False,
                edid="NAVM_ValidExtFloor",
            ),
        )
    )

    fid_navm_ext_bfs = alloc()
    ext_temp.append(
        record(
            b"NAVM",
            fid_navm_ext_bfs,
            build_nvnm(
                worldspace_fid=fid_wrld,
                cell_or_grid=0,
                min_x=2816.0,
                max_x=3072.0,
                min_y=1920.0,
                max_y=2176.0,
                z=4.0,
                trigger_null_info=True,
                edid="NAVM_BrokenExt_BFS",
            ),
        )
    )

    ext_fid_le = struct.pack("<I", fid_cell_ext)
    ext_children = grup(ext_fid_le, 6, [grup(ext_fid_le, 9, ext_temp)])
    zero_yx = struct.pack("<hh", 0, 0)
    wrld_children = grup(
        struct.pack("<I", fid_wrld),
        1,
        [
            wrld_persist_cell_rec,
            wrld_persist_children,
            grup(
                zero_yx,
                4,
                [
                    grup(
                        zero_yx,
                        5,
                        [ext_cell_rec, ext_children],
                    )
                ],
            ),
        ],
    )
    grup_wrld = grup(b"WRLD", 0, [wrld_rec, wrld_children])

    # -----------------------------------------------------------------------
    # 4. TES4 Header (HEDR v1.70 for full 1.5.97 / 1.6.1170 / 1.7.104 compat)
    # -----------------------------------------------------------------------
    top_chunks = [grup_npc, grup_cell, grup_wrld]
    total_nodes = count_nodes(top_chunks)
    next_obj_id = (next_id & 0x00FFFFFF) + 1

    tes4_rec = record(
        b"TES4",
        0,
        [
            sub(b"HEDR", struct.pack("<fII", 1.70, total_nodes, next_obj_id)),
            sub_zstr(b"CNAM", "DoK"),
            sub_zstr(
                b"SNAM",
                "Test room (coc NavmeshCrashTestRoom) & isolated exterior cell "
                "(coc NavmeshCrashTestExt) for NavmeshInfoCrashFix.",
            ),
            sub_zstr(b"MAST", "Skyrim.esm"),
            sub(b"DATA", struct.pack("<Q", 0)),
        ],
    )

    OUT_ESP.parent.mkdir(parents=True, exist_ok=True)
    OUT_ESP.write_bytes(tes4_rec + b"".join(top_chunks))

    with zipfile.ZipFile(OUT_ZIP, "w", compression=zipfile.ZIP_DEFLATED) as zf:
        zf.write(OUT_ESP, arcname=OUT_ESP.name)

    print(f"Wrote {OUT_ESP} ({OUT_ESP.stat().st_size} bytes), nextObjectID=0x{next_obj_id:X}, nodes={total_nodes}")
    print(f"Wrote {OUT_ZIP} ({OUT_ZIP.stat().st_size} bytes)")
    print("Null-BSNavmeshInfo NAVMs (8):")
    for label, fid in [
        ("NAVM_Broken_BFS (Interior, BFS)", fid_navm_bfs),
        ("NAVM_Broken_BFS_West (Interior, BFS)", fid_navm_bfs2),
        ("NAVM_Broken_ObstacleChest (Interior, Obstacle)", fid_navm_obs_chest),
        ("NAVM_Broken_ObstacleDoor (Interior, Obstacle)", fid_navm_obs_door),
        ("NAVM_Broken_Collection (Interior, Collection)", fid_navm_coll),
        ("NAVM_BrokenExt_Collection (Exterior, Collection)", fid_navm_ext_coll),
        ("NAVM_BrokenExt_Obstacle (Exterior, Obstacle)", fid_navm_ext_obs),
        ("NAVM_BrokenExt_BFS (Exterior, BFS)", fid_navm_ext_bfs),
    ]:
        print(f"  0x{fid:08X}  {label}")
    print("Structural-Defect NAVMs (7, valid BSNavmeshInfo*):")
    for edid, defect_kind, fid in structural_fids:
        print(f"  0x{fid:08X}  {edid} ({defect_kind})")
    print("Surgical Portal-Repair Host NAVM (1, healthy host with 2 broken + 1 valid portal):")
    print(f"  0x{fid_navm_portal_host:08X}  NAVM_ValidPortalHost")


if __name__ == "__main__":
    main()
