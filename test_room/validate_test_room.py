#!/usr/bin/env python3
"""
Strict offline validator for NavmeshInfoCrashFix_TestRoom.esp and its Vortex ZIP:
1. Parses every GRUP & record & subrecord cleanly (verifying bounds, CELL block/subblock
   placement, and HEDR.numRecords).
2. Verifies zero duplicate FormIDs and zero missing vanilla FormIDs against Skyrim.esm
   (when Skyrim.esm is present on the host).
3. Parses every NVNM v12 subrecord identically to BSNavmesh::LoadNVNM / BSNavmeshGrid::Load
   and mirrors NavmeshGuard::ValidateNavmeshStructureFull + SanitizeNavmeshPortalEdges across
   all test chambers (NavmeshCrashTestRoom, NavmeshCrashTestSubCell, NavmeshCrashTestExt).
4. Checks both the generated ESP and Vortex test ZIP for privacy/path leaks and byte equality.
"""

from __future__ import annotations

import math
import os
import pathlib
import re
import struct
import zipfile


SCRIPT_DIR = pathlib.Path(__file__).resolve().parent
ESP_PATH = SCRIPT_DIR / "NavmeshInfoCrashFix_TestRoom.esp"
ZIP_PATH = SCRIPT_DIR / "NavmeshInfoCrashFix_TestRoom_VortexTest.zip"


def find_skyrim_esm() -> pathlib.Path | None:
    if env_path := os.environ.get("SKYRIM_ESM_PATH"):
        p = pathlib.Path(env_path)
        if p.exists():
            return p
    if skyrim_dir := os.environ.get("SKYRIM_DIR"):
        p = pathlib.Path(skyrim_dir) / "Data" / "Skyrim.esm"
        if p.exists():
            return p
    try:
        import winreg

        for subkey in (
            r"SOFTWARE\WOW6432Node\Bethesda Softworks\Skyrim Special Edition",
            r"SOFTWARE\Bethesda Softworks\Skyrim Special Edition",
        ):
            try:
                with winreg.OpenKey(winreg.HKEY_LOCAL_MACHINE, subkey) as key:
                    val, _ = winreg.QueryValueEx(key, "Installed Path")
                    p = pathlib.Path(val) / "Data" / "Skyrim.esm"
                    if p.exists():
                        return p
            except OSError:
                continue
    except ImportError:
        pass
    default_steam = pathlib.Path(r"C:\Program Files (x86)\Steam\steamapps\common\Skyrim Special Edition\Data\Skyrim.esm")
    if default_steam.exists():
        return default_steam
    for drive in ("D", "E", "F", "G"):
        candidate = pathlib.Path(f"{drive}:/SteamLibrary/steamapps/common/Skyrim Special Edition/Data/Skyrim.esm")
        if candidate.exists():
            return candidate
    return None


ESM_PATH = find_skyrim_esm()
MAX_COORD_MAG = 1.0e14
NULL_INFO_TRIGGER_Z = 5.0e14


def iter_subrecords(payload: bytes):
    pos = 0
    n = len(payload)
    while pos + 6 <= n:
        st = payload[pos:pos + 4]
        ss = struct.unpack_from("<H", payload, pos + 4)[0]
        pos += 6
        assert pos + ss <= n, f"Subrecord {st!r} overruns record payload"
        yield st, payload[pos:pos + ss]
        pos += ss
    assert pos == n, f"Trailing {n - pos} bytes in record payload"


def parse_nvnm(nv: bytes) -> dict:
    pos = 0
    ver, magic, wrld, arg, vc = struct.unpack_from("<IIIII", nv, pos)
    pos += 20
    assert ver == 12, f"Expected NVNM version 12, got {ver}"
    assert magic == 0xA5E9A03C, f"Bad NVNM magic 0x{magic:08X}"

    verts = []
    for _ in range(vc):
        verts.append(struct.unpack_from("<3f", nv, pos))
        pos += 12

    tc = struct.unpack_from("<I", nv, pos)[0]
    pos += 4
    tris = []
    for _ in range(tc):
        v0, v1, v2, e0, e1, e2, tf, tr = struct.unpack_from("<3H3hHH", nv, pos)
        tris.append(((v0, v1, v2), (e0, e1, e2), tf, tr))
        pos += 16

    ec = struct.unpack_from("<I", nv, pos)[0]
    pos += 4
    extra_edges = []
    for _ in range(ec):
        etype, target_fid, target_tri = struct.unpack_from("<IIH", nv, pos)
        extra_edges.append((etype, target_fid, target_tri))
        pos += 10

    dc = struct.unpack_from("<I", nv, pos)[0]
    pos += 4
    door_portals = []
    for _ in range(dc):
        dtri, dtag = struct.unpack_from("<HI", nv, pos)
        pos += 6
        if dtag != 0:
            # Non-zero BSNavmeshDoorPortal serialized key is followed by a 4-byte FormID on disk
            dref = struct.unpack_from("<I", nv, pos)[0]
            pos += 4
            door_portals.append((dtri, dtag, dref))
        else:
            door_portals.append((dtri, dtag, 0))

    cc = struct.unpack_from("<I", nv, pos)[0]
    pos += 4
    cover_tris = []
    for _ in range(cc):
        cover_tris.append(struct.unpack_from("<H", nv, pos)[0])
        pos += 2

    grid_div, col_len, row_len, minx, miny, minz, maxx, maxy, maxz = struct.unpack_from(
        "<Iff3f3f", nv, pos
    )
    pos += 36

    grid_cells = []
    if grid_div > 0:
        for _ in range(grid_div * grid_div):
            gcnt = struct.unpack_from("<I", nv, pos)[0]
            pos += 4
            cell_tris = []
            for _ in range(gcnt):
                cell_tris.append(struct.unpack_from("<H", nv, pos)[0])
                pos += 2
            grid_cells.append(cell_tris)

    assert pos == len(nv), f"NVNM parsed {pos} != len {len(nv)}"

    finite_verts = [v for v in verts if all(math.isfinite(c) for c in v)]
    if finite_verts:
        approx = (
            sum(v[0] for v in finite_verts) / len(finite_verts),
            sum(v[1] for v in finite_verts) / len(finite_verts),
            sum(v[2] for v in finite_verts) / len(finite_verts),
        )
    else:
        approx = (0.0, 0.0, 0.0)

    # Intentional null-info trigger pattern: 5th unreferenced vertex with z >= 5e14
    info_destroyed = vc == 5 and abs(verts[4][2]) >= NULL_INFO_TRIGGER_Z

    def point_ok(pt: tuple[float, float, float]) -> bool:
        return all(math.isfinite(c) and abs(c) <= MAX_COORD_MAG for c in pt)

    # Mirror NavmeshGuard::ValidateNavmeshStructureFull exact check order
    structural_defect = None
    if vc < 3:
        structural_defect = "kTooFewVertices"
    elif tc == 0:
        structural_defect = "kEmptyTriangles"
    elif tc > 0xFFFF:
        structural_defect = "kTooManyTriangles"
    elif any(not point_ok(v) for v in verts):
        structural_defect = "kInvalidVertexCoordinate"

    if structural_defect is None:
        for v0, v1, v2 in (t[0] for t in tris):
            if v0 >= vc or v1 >= vc or v2 >= vc:
                structural_defect = "kOutOfBoundsVertexIndex"
                break
            if structural_defect:
                break
    if structural_defect is None:
        for _vs, (e0, e1, e2), tf, _tr in tris:
            for e_idx, neighbor in enumerate((e0, e1, e2)):
                u16_nb = neighbor & 0xFFFF
                is_link = (tf & (1 << e_idx)) != 0
                if is_link:
                    if u16_nb >= ec:
                        structural_defect = "kOutOfBoundsEdgeLink"
                        break
                elif u16_nb != 0xFFFF and u16_nb >= tc:
                    structural_defect = "kOutOfBoundsNeighborTriangle"
                    break
            if structural_defect:
                break
    if structural_defect is None and any(dtri >= tc for dtri, _, _ in door_portals):
        structural_defect = "kOutOfBoundsDoorTriangle"
    if structural_defect is None:
        if grid_div == 0:
            structural_defect = "kMissingMeshGrid"
        elif not point_ok((minx, miny, minz)) or not point_ok((maxx, maxy, maxz)) or minx > maxx or miny > maxy or minz > maxz:
            structural_defect = "kInvalidGridBounds"
        elif (
            not math.isfinite(col_len)
            or col_len < 0.0
            or col_len > MAX_COORD_MAG
            or not math.isfinite(row_len)
            or row_len < 0.0
            or row_len > MAX_COORD_MAG
        ):
            structural_defect = "kInvalidGridSectionLength"
        elif grid_div > 4096:
            structural_defect = "kExcessiveGridSize"
        elif len(grid_cells) != grid_div * grid_div:
            structural_defect = "kMeshGridCellCountMismatch"
    if structural_defect is None:
        for cell_tris in grid_cells:
            if any(ti >= tc for ti in cell_tris):
                structural_defect = "kOutOfBoundsGridTriangle"
                break
    if structural_defect is None and any(ct >= tc for ct in cover_tris):
        structural_defect = "kOutOfBoundsCoverTriangle"

    return {
        "wrld": wrld,
        "arg": arg,
        "verts": verts,
        "tris": tris,
        "extra_edges": extra_edges,
        "door_portals": door_portals,
        "cover_tris": cover_tris,
        "grid_div": grid_div,
        "bounds": ((minx, miny, minz), (maxx, maxy, maxz)),
        "approx": approx,
        "info_destroyed": info_destroyed,
        "structural_defect": structural_defect,
    }


def scan_esm_formids(wanted: set[int]) -> dict[int, bytes]:
    found: dict[int, bytes] = {}
    with open(ESM_PATH, "rb") as f:
        data = f.read()
    ds0 = struct.unpack_from("<I", data, 4)[0]
    pos = 24 + ds0
    n = len(data)
    while pos + 24 <= n and len(found) < len(wanted):
        tag = data[pos:pos + 4]
        if tag == b"GRUP":
            pos += 24
        else:
            dsize, _flags, fid, _v1, _v2 = struct.unpack_from("<IIIHH", data, pos + 4)
            if fid in wanted:
                found[fid] = tag
            pos += 24 + dsize
    return found


def main() -> int:
    blob = ESP_PATH.read_bytes()

    assert not re.search(rb"(?i)([a-z]:\\|/Users/|/home/|Users\\)", blob), "Privacy violation: path token in ESP"
    for secret in {os.environ.get("USERNAME", ""), pathlib.Path.home().name}:
        if len(secret) >= 3 and secret.lower() not in {"user", "admin", "runner"}:
            assert secret.encode("utf-8").lower() not in blob.lower(), "Privacy violation: username token in ESP"

    assert ZIP_PATH.exists(), f"Missing ZIP package: {ZIP_PATH}"
    with zipfile.ZipFile(ZIP_PATH, "r") as zf:
        names = zf.namelist()
        assert names == [ESP_PATH.name], f"Unexpected ZIP entries: {names}"
        zip_bytes = zf.read(ESP_PATH.name)
        assert zip_bytes == blob, "ZIP ESP payload diverges from test_room ESP file"

    assert blob[:4] == b"TES4"
    tes4_ds = struct.unpack_from("<I", blob, 4)[0]
    tes4_subs = dict(iter_subrecords(blob[24:24 + tes4_ds]))
    hedr_ver, hedr_count, hedr_next = struct.unpack("<fII", tes4_subs[b"HEDR"])
    assert abs(hedr_ver - 1.70) < 1e-5
    assert tes4_subs[b"MAST"] == b"Skyrim.esm\x00"

    local_records: dict[int, tuple[bytes, int, dict[bytes, bytes]]] = {}
    referenced_fids: set[int] = set()
    cells_edids: list[str] = []
    navms: list[tuple[int, str, int, dict]] = []
    obstacles: list[tuple[int, str, tuple[float, float, float]]] = []
    node_count = 0

    def walk(start: int, end: int, cell_blk_path: tuple[int | None, int | None] = (None, None)) -> None:
        nonlocal node_count
        p = start
        while p + 24 <= end:
            node_count += 1
            tag = blob[p:p + 4]
            if tag == b"GRUP":
                gsize = struct.unpack_from("<I", blob, p + 4)[0]
                label = struct.unpack_from("<I", blob, p + 8)[0]
                gtype = struct.unpack_from("<I", blob, p + 12)[0]
                assert p + gsize <= end
                next_path = cell_blk_path
                if gtype == 2:
                    next_path = (label, cell_blk_path[1])
                elif gtype == 3:
                    next_path = (cell_blk_path[0], label)
                walk(p + 24, p + gsize, next_path)
                p += gsize
            else:
                dsize, fl, fid, _v1, _v2 = struct.unpack_from("<IIIHH", blob, p + 4)
                assert fid != 0 and (fid >> 24) == 0x01, f"Bad local FormID 0x{fid:08X}"
                assert fid not in local_records, f"Duplicate local FormID 0x{fid:08X}"
                subs = dict(iter_subrecords(blob[p + 24:p + 24 + dsize]))
                local_records[fid] = (tag, fl, subs)

                edid = subs.get(b"EDID", b"").rstrip(b"\x00").decode("utf-8", "replace")
                if tag == b"CELL" and edid:
                    cells_edids.append(edid)
                    data_flags = struct.unpack_from("<H", subs[b"DATA"], 0)[0]
                    if (data_flags & 0x0001) != 0:
                        local_idx = fid & 0x00FFFFFF
                        assert cell_blk_path == (local_idx % 10, (local_idx // 10) % 10), (
                            f"Interior CELL 0x{fid:08X} ({edid}) placed in GRUP block/subblock {cell_blk_path}"
                        )

                if tag == b"NAVM":
                    nv = parse_nvnm(subs[b"NVNM"])
                    navms.append((fid, edid, fl, nv))
                    if nv["wrld"] != 0:
                        referenced_fids.add(nv["wrld"])
                    else:
                        referenced_fids.add(nv["arg"])
                    for _etype, target_fid, _target_tri in nv["extra_edges"]:
                        if target_fid != 0:
                            referenced_fids.add(target_fid)
                elif tag in (b"REFR", b"ACHR"):
                    base = struct.unpack("<I", subs[b"NAME"])[0]
                    referenced_fids.add(base)
                    x, y, z = struct.unpack_from("<3f", subs[b"DATA"], 0)
                    if base in (0x000EA299, 0x000C78A3):
                        obstacles.append((fid, edid, (x, y, z)))
                    if b"XTEL" in subs:
                        referenced_fids.add(struct.unpack_from("<I", subs[b"XTEL"], 0)[0])
                elif tag == b"NPC_":
                    for k in (b"TPLT", b"RNAM", b"PKID"):
                        if k in subs:
                            referenced_fids.add(struct.unpack("<I", subs[k])[0])
                elif tag == b"CELL":
                    for k in (b"LTMP", b"XCIM"):
                        if k in subs:
                            val = struct.unpack("<I", subs[k])[0]
                            if val != 0:
                                referenced_fids.add(val)

                p += 24 + dsize
        assert p == end

    walk(24 + tes4_ds, len(blob))
    assert node_count == hedr_count, f"HEDR count {hedr_count} != actual {node_count}"
    assert max(local_records.keys()) & 0x00FFFFFF < hedr_next

    missing_local = [f for f in referenced_fids if (f >> 24) == 0x01 and f not in local_records]
    assert not missing_local, f"Dangling local FormIDs: {[hex(x) for x in missing_local]}"

    vanilla_refs = {f for f in referenced_fids if (f >> 24) == 0x00}
    if ESM_PATH is not None and ESM_PATH.exists():
        esm_types = scan_esm_formids(vanilla_refs)
        missing_vanilla = vanilla_refs - set(esm_types.keys())
        assert not missing_vanilla, f"Missing Skyrim.esm FormIDs: {[hex(x) for x in missing_vanilla]}"
        print(f"Vanilla FormIDs   : {len(esm_types)}/{len(vanilla_refs)} verified in Skyrim.esm")
    else:
        print(f"Vanilla FormIDs   : {len(vanilla_refs)} referenced (Skyrim.esm not present on this host; skipped master scan)")

    deleted_navms = [n for n in navms if (n[2] & 0x00000020) != 0]
    active_navms = [n for n in navms if (n[2] & 0x00000020) == 0]
    null_info = [n for n in active_navms if n[3]["info_destroyed"]]
    structural = [n for n in active_navms if not n[3]["info_destroyed"] and n[3]["structural_defect"] is not None]
    portal_hosts = [n for n in active_navms if not n[3]["info_destroyed"] and n[3]["structural_defect"] is None and n[3]["extra_edges"]]
    valid_anchors = [n for n in active_navms if not n[3]["info_destroyed"] and n[3]["structural_defect"] is None and not n[3]["extra_edges"]]

    assert len(deleted_navms) == 1, f"Expected 1 deleted target NAVM, got {len(deleted_navms)}"
    assert len(valid_anchors) == 4, f"Expected 4 valid anchor navmeshes (IntWest, IntEast, SubCell, Ext), got {len(valid_anchors)}"
    assert len(null_info) == 9, f"Expected 9 null-BSNavmeshInfo navmeshes, got {len(null_info)}"
    assert len(structural) == 15, f"Expected 15 structural-defect navmeshes, got {len(structural)}"
    assert len(portal_hosts) == 5, f"Expected 5 portal-repair host navmeshes, got {len(portal_hosts)}"

    expected_defects = {
        "kTooFewVertices",
        "kEmptyTriangles",
        "kInvalidVertexCoordinate",
        "kOutOfBoundsVertexIndex",
        "kOutOfBoundsNeighborTriangle",
        "kOutOfBoundsEdgeLink",
        "kOutOfBoundsDoorTriangle",
        "kOutOfBoundsCoverTriangle",
        "kMissingMeshGrid",
        "kInvalidGridBounds",
        "kInvalidGridSectionLength",
        "kOutOfBoundsGridTriangle",
    }
    observed_defects = {nv["structural_defect"] for _fid, _edid, _fl, nv in structural}
    assert observed_defects == expected_defects, f"Defect mismatch: {observed_defects} vs {expected_defects}"

    # Verify both NaN and finite-extreme (>1e14) kInvalidVertexCoordinate variants exist
    inv_coord_verts = [nv["verts"][3][2] for _fid, _edid, _fl, nv in structural if nv["structural_defect"] == "kInvalidVertexCoordinate"]
    assert any(math.isnan(z) for z in inv_coord_verts), "Missing NaN variant for kInvalidVertexCoordinate"
    assert any(math.isfinite(z) and abs(z) > MAX_COORD_MAG for z in inv_coord_verts), "Missing extreme >1e14 variant for kInvalidVertexCoordinate"

    # Mirror SanitizeNavmeshPortalEdges + classifyPortalTarget across all 5 hosts
    quarantined_fids = {fid for fid, _edid, _fl, _nv in null_info} | {fid for fid, _edid, _fl, _nv in structural}
    deleted_fids = {fid for fid, _edid, _fl, _nv in deleted_navms}
    tri_counts = {fid: len(nv["tris"]) for fid, _edid, _fl, nv in active_navms}

    portal_repairs: list[tuple[str, int, int, int, int, str]] = []
    preserved_controls: list[tuple[str, int, int, int]] = []
    for fid, edid, _fl, nv in portal_hosts:
        for tri_idx, (_vs, edges_nb, tf, _tr) in enumerate(nv["tris"]):
            for e_idx in range(3):
                if (tf & (1 << e_idx)) == 0:
                    continue
                extra_idx = edges_nb[e_idx] & 0xFFFF
                assert extra_idx < len(nv["extra_edges"])
                etype, target_fid, target_tri = nv["extra_edges"][extra_idx]
                if etype not in (0, 3):
                    preserved_controls.append((edid, etype, target_fid, target_tri))
                    continue
                reason = None
                if target_fid == 0:
                    reason = "null target FormID"
                elif target_fid in quarantined_fids:
                    reason = "quarantined target NavMesh"
                elif target_fid in deleted_fids:
                    reason = "deleted target NavMesh"
                elif target_fid not in local_records or local_records[target_fid][0] != b"NAVM":
                    reason = "target FormID is not a NavMesh"
                elif target_fid in tri_counts and target_tri >= tri_counts[target_fid]:
                    reason = "out-of-bounds target portal triangle"
                if reason:
                    portal_repairs.append((edid, etype, target_fid, target_tri, tri_idx, reason))
                else:
                    preserved_controls.append((edid, etype, target_fid, target_tri))

    expected_reasons = {
        "null target FormID",
        "quarantined target NavMesh",
        "deleted target NavMesh",
        "target FormID is not a NavMesh",
        "out-of-bounds target portal triangle",
    }
    observed_reasons = {r[5] for r in portal_repairs}
    assert observed_reasons == expected_reasons, f"Portal reason mismatch: {observed_reasons} vs {expected_reasons}"
    assert {r[1] for r in portal_repairs} == {0, 3}, "Expected broken portals across both type=0 and type=3"
    assert {c[1] for c in preserved_controls} == {0, 1, 2}, "Expected preserved controls for kPortal(0), kLedgeUp(1), kLedgeDown(2)"
    assert len(portal_repairs) == 16, f"Expected 16 repaired portal edges, got {len(portal_repairs)}"
    assert len(preserved_controls) == 6, f"Expected 6 preserved control edges, got {len(preserved_controls)}"

    # Verify obstacle placements overlap broken/quarantined NAVM footprints
    guard_navms = null_info + structural
    for ofid, oedid, (ox, oy, _oz) in obstacles:
        hits = [
            nedid
            for _nfid, nedid, _fl, nv in guard_navms
            if nv["bounds"][0][0] <= ox <= nv["bounds"][1][0]
            and nv["bounds"][0][1] <= oy <= nv["bounds"][1][1]
        ]
        assert hits, f"Obstacle 0x{ofid:08X} ({oedid}) at ({ox},{oy}) misses all guarded NAVM AABBs"

    print(f"ESP size          : {len(blob)} bytes (ZIP {ZIP_PATH.stat().st_size} bytes)")
    print(f"HEDR version/next : {hedr_ver:.2f}, nextObjectID=0x{hedr_next:X}, nodes={node_count}")
    print(f"COC Cells         : {cells_edids}")
    print(f"Valid Anchors     : {len(valid_anchors)}")
    print(f"Deleted Targets   : {len(deleted_navms)}")
    print(f"Null-Info NAVMs   : {len(null_info)}")
    print(f"Structural NAVMs  : {len(structural)} ({len(observed_defects)} distinct NavmeshDefectKinds)")
    for fid, edid, _fl, nv in structural:
        print(f"  0x{fid:08X} {edid:30s} defect={nv['structural_defect']}")
    print(f"Portal-Host NAVMs : {len(portal_hosts)} (repaired={len(portal_repairs)}, preservedControls={len(preserved_controls)})")
    print("ALL STATIC/BINARY/ENGINE CHECKS PASSED")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
