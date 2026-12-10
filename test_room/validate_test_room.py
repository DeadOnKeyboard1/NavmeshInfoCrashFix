#!/usr/bin/env python3
"""
Strict offline validator for NavmeshInfoCrashFix_TestRoom.esp:
1. Parses every GRUP & record & subrecord cleanly (verifying bounds & HEDR.numRecords).
2. Verifies zero duplicate FormIDs and zero non-master vanilla FormID omissions against Skyrim.esm
   (when Skyrim.esm is present on the host).
3. Parses every NVNM subrecord exactly like BSNavmesh::LoadNVNM / BSNavmeshGrid::Load and
   classifies each NAVM as valid anchor, null-BSNavmeshInfo, structural defect, or portal-repair host.
4. Checks the generated ESP for any private/machine path substrings.
"""

from __future__ import annotations

import math
import pathlib
import struct
import sys


SCRIPT_DIR = pathlib.Path(__file__).resolve().parent
ESP_PATH = SCRIPT_DIR / "NavmeshInfoCrashFix_TestRoom.esp"
ESM_PATH = pathlib.Path(r"E:\SteamLibrary\steamapps\common\Skyrim Special Edition\Data\Skyrim.esm")
APPROX_Z_LIMIT = 100000000376832.0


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
    pos += dc * 16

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
    assert grid_div >= 1

    grid_cells = []
    for _ in range(grid_div * grid_div):
        gcnt = struct.unpack_from("<I", nv, pos)[0]
        pos += 4
        cell_tris = []
        for _ in range(gcnt):
            cell_tris.append(struct.unpack_from("<H", nv, pos)[0])
            pos += 2
        grid_cells.append(cell_tris)

    assert pos == len(nv), f"NVNM parsed {pos} != len {len(nv)}"

    approx_x = sum(v[0] for v in verts) / vc
    approx_y = sum(v[1] for v in verts) / vc
    approx_z = sum(v[2] for v in verts) / vc

    # Mirror NavmeshGuard::ValidateNavmeshStructureFull
    structural_defect = None
    for v0, v1, v2 in (t[0] for t in tris):
        if v0 >= vc or v1 >= vc or v2 >= vc:
            structural_defect = "kOutOfBoundsVertexIndex"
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
    if structural_defect is None:
        if minx > maxx or miny > maxy or minz > maxz:
            structural_defect = "kInvalidGridBounds"
        elif not math.isfinite(col_len) or col_len < 0.0 or not math.isfinite(row_len) or row_len < 0.0:
            structural_defect = "kInvalidGridSectionLength"
    if structural_defect is None:
        for cell_tris in grid_cells:
            if any(ti >= tc for ti in cell_tris):
                structural_defect = "kOutOfBoundsGridTriangle"
                break
    if structural_defect is None:
        if any(ct >= tc for ct in cover_tris):
            structural_defect = "kOutOfBoundsCoverTriangle"

    return {
        "wrld": wrld,
        "arg": arg,
        "verts": verts,
        "tris": tris,
        "extra_edges": extra_edges,
        "cover_tris": cover_tris,
        "bounds": ((minx, miny, minz), (maxx, maxy, maxz)),
        "approx": (approx_x, approx_y, approx_z),
        "info_destroyed": abs(approx_z) > APPROX_Z_LIMIT,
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

    for forbidden in (b"DeadOnKeyboard", b"C:\\", b"E:\\", b"F:\\", b"Users\\"):
        assert forbidden.lower() not in blob.lower(), f"Privacy violation: {forbidden!r}"

    assert blob[:4] == b"TES4"
    tes4_ds = struct.unpack_from("<I", blob, 4)[0]
    tes4_subs = dict(iter_subrecords(blob[24:24 + tes4_ds]))
    hedr_ver, hedr_count, hedr_next = struct.unpack("<fII", tes4_subs[b"HEDR"])
    assert abs(hedr_ver - 1.70) < 1e-5
    assert tes4_subs[b"MAST"] == b"Skyrim.esm\x00"

    local_records: dict[int, tuple[bytes, dict[bytes, bytes]]] = {}
    referenced_fids: set[int] = set()
    cells_edids: list[str] = []
    navms: list[tuple[int, str, dict]] = []
    obstacles: list[tuple[int, str, tuple[float, float, float]]] = []
    node_count = 0

    def walk(start: int, end: int) -> None:
        nonlocal node_count
        p = start
        while p + 24 <= end:
            node_count += 1
            tag = blob[p:p + 4]
            if tag == b"GRUP":
                gsize = struct.unpack_from("<I", blob, p + 4)[0]
                assert p + gsize <= end
                walk(p + 24, p + gsize)
                p += gsize
            else:
                dsize, _fl, fid, _v1, _v2 = struct.unpack_from("<IIIHH", blob, p + 4)
                assert fid != 0 and (fid >> 24) == 0x01, f"Bad local FormID 0x{fid:08X}"
                assert fid not in local_records, f"Duplicate local FormID 0x{fid:08X}"
                subs = dict(iter_subrecords(blob[p + 24:p + 24 + dsize]))
                local_records[fid] = (tag, subs)

                edid = subs.get(b"EDID", b"").rstrip(b"\x00").decode("utf-8", "replace")
                if tag == b"CELL" and edid:
                    cells_edids.append(edid)

                if tag == b"NAVM":
                    nv = parse_nvnm(subs[b"NVNM"])
                    navms.append((fid, edid, nv))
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
    if ESM_PATH.exists():
        esm_types = scan_esm_formids(vanilla_refs)
        missing_vanilla = vanilla_refs - set(esm_types.keys())
        assert not missing_vanilla, f"Missing Skyrim.esm FormIDs: {[hex(x) for x in missing_vanilla]}"
        print(f"Vanilla FormIDs   : {len(esm_types)}/{len(vanilla_refs)} verified in Skyrim.esm")
    else:
        print(f"Vanilla FormIDs   : {len(vanilla_refs)} referenced (Skyrim.esm not present on this host; skipped master scan)")

    null_info = [n for n in navms if n[2]["info_destroyed"]]
    structural = [n for n in navms if not n[2]["info_destroyed"] and n[2]["structural_defect"] is not None]
    portal_hosts = [n for n in navms if not n[2]["info_destroyed"] and n[2]["structural_defect"] is None and n[2]["extra_edges"]]
    valid_anchors = [n for n in navms if not n[2]["info_destroyed"] and n[2]["structural_defect"] is None and not n[2]["extra_edges"]]

    assert len(valid_anchors) == 2, f"Expected 2 valid anchor navmeshes (Int+Ext), got {len(valid_anchors)}"
    assert len(null_info) == 8, f"Expected 8 null-BSNavmeshInfo navmeshes, got {len(null_info)}"
    assert len(structural) == 7, f"Expected 7 structural-defect navmeshes, got {len(structural)}"
    assert len(portal_hosts) == 1, f"Expected 1 portal-repair host navmesh, got {len(portal_hosts)}"
    assert len(portal_hosts[0][2]["extra_edges"]) == 3

    for ofid, oedid, (ox, oy, _oz) in obstacles:
        hits = [
            nedid
            for _nfid, nedid, nv in null_info
            if nv["bounds"][0][0] <= ox <= nv["bounds"][1][0]
            and nv["bounds"][0][1] <= oy <= nv["bounds"][1][1]
        ]
        assert hits, f"Obstacle 0x{ofid:08X} ({oedid}) at ({ox},{oy}) misses all broken NAVM AABBs"

    print(f"ESP size          : {len(blob)} bytes")
    print(f"HEDR version/next : {hedr_ver:.2f}, nextObjectID=0x{hedr_next:X}, nodes={node_count}")
    print(f"COC Cells         : {cells_edids}")
    print(f"Valid Anchors     : {len(valid_anchors)}")
    print(f"Null-Info NAVMs   : {len(null_info)}")
    print(f"Structural NAVMs  : {len(structural)}")
    for fid, edid, nv in structural:
        print(f"  0x{fid:08X} {edid:28s} defect={nv['structural_defect']}")
    print(f"Portal-Host NAVMs : {len(portal_hosts)} (edges={len(portal_hosts[0][2]['extra_edges'])})")
    print("ALL STATIC/BINARY/ENGINE CHECKS PASSED")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
