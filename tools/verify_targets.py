#!/usr/bin/env python3
"""Verify all DX11, DX12, and GameCore_XP2 binary targets of civ6-perf-linux-patch
against installed Sid Meier's Civilization VI binaries (read-only).

Usage:
  python3 tools/verify_targets.py --game "/path/to/Sid Meier's Civilization VI"
"""

import argparse
import pathlib
import re
import struct
import sys


REPO_ROOT = pathlib.Path(__file__).resolve().parent.parent


def fnv1a64(data: bytes) -> int:
    h = 0xCBF29CE484222325
    for b in data:
        h = ((h ^ b) * 0x100000001B3) & 0xFFFFFFFFFFFFFFFF
    return h


class PEImage:
    def __init__(self, path: pathlib.Path):
        self.path = path
        self.data = path.read_bytes()
        pe_off = struct.unpack_from("<I", self.data, 0x3C)[0]
        nsec = struct.unpack_from("<H", self.data, pe_off + 6)[0]
        opt_sz = struct.unpack_from("<H", self.data, pe_off + 20)[0]
        self.secs = []
        off = pe_off + 24 + opt_sz
        for _ in range(nsec):
            vs, va, rs, ra = struct.unpack_from("<IIII", self.data, off + 8)
            self.secs.append((va, max(vs, rs), ra))
            off += 40

    def rd(self, rva: int, n: int) -> bytes:
        for va, sz, ra in self.secs:
            if va <= rva and rva + n <= va + sz:
                return self.data[ra + (rva - va): ra + (rva - va) + n]
        raise ValueError(f"RVA 0x{rva:x}+{n} outside sections of {self.path.name}")


def verify_fnv_header(pe: PEImage, hdr: pathlib.Path, variant: str) -> tuple[int, list[str]]:
    text = hdr.read_text(encoding="utf-8")
    m = re.search(rf"kTargets{variant}(?:\[\])?\s*=\s*\{{(.*?)\n\}};", text, re.S)
    if not m:
        return 0, [f"missing kTargets{variant}"]
    entries = re.findall(
        r'\{\s*"([^"]+)"\s*,\s*(0x[0-9a-fA-F]+)\s*,\s*(0x[0-9a-fA-F]+|\d+)\s*,\s*(0x[0-9a-fA-F]+)ull\s*\}',
        m.group(1),
    )
    failed = []
    for name, rva_s, len_s, fnv_s in entries:
        rva = int(rva_s, 0)
        ln = int(len_s, 0)
        want = int(fnv_s, 16)
        got = fnv1a64(pe.rd(rva, ln))
        if got != want:
            failed.append(f"{name}@0x{rva:x}")
    return len(entries), failed


def verify_engine(pe: PEImage, hdr: pathlib.Path, variant: str) -> tuple[int, list[str]]:
    text = hdr.read_text(encoding="utf-8")
    m = re.search(rf"kTargets{variant}\s*=\s*\{{(.*?)\}};", text, re.S)
    if not m:
        return 0, [f"missing kTargets{variant}"]
    nums = [int(x, 0) for x in re.findall(r"0x[0-9a-fA-F]+", m.group(1))]
    tick_rva, tick_span, eos_rva, tbb_rva = nums[0], nums[1], nums[2], nums[3]

    def parse_arr(name: str) -> bytes:
        am = re.search(rf"{name}\[\d+\]\s*=\s*\{{(.*?)\}};", text, re.S)
        return bytes(int(x, 16) for x in re.findall(r"0x[0-9a-fA-F]{2}", am.group(1)))

    tick_pro = parse_arr("kTickPrologue")
    eos_bytes = parse_arr("kEosThunkBytes")
    eos_mask = parse_arr("kEosThunkMask")
    nbr_bytes = parse_arr("kEosNeighborBytes")
    tbb_pro = parse_arr("kTbbWorkerPrologue")

    failed = []
    tick_data = pe.rd(tick_rva, tick_span)
    if tick_data[:len(tick_pro)] != tick_pro:
        failed.append(f"Tick@0x{tick_rva:x}")
    else:
        called = False
        for i in range(len(tick_data) - 4):
            if tick_data[i] == 0xE8:
                rel = struct.unpack_from("<i", tick_data, i + 1)[0]
                if tick_rva + i + 5 + rel == eos_rva:
                    called = True
                    break
        if not called:
            failed.append(f"Tick->EOS@0x{tick_rva:x}")

    eos_data = pe.rd(eos_rva, len(eos_bytes))
    if any((eos_data[i] & eos_mask[i]) != (eos_bytes[i] & eos_mask[i]) for i in range(len(eos_bytes))):
        failed.append(f"EosThunk@0x{eos_rva:x}")
    if pe.rd(eos_rva + 0x20, len(nbr_bytes)) != nbr_bytes:
        failed.append(f"EosNeighbor@0x{eos_rva + 0x20:x}")
    if pe.rd(tbb_rva, len(tbb_pro)) != tbb_pro:
        failed.append(f"TbbWorker@0x{tbb_rva:x}")
    return 4, failed


def verify_gamecore(pe: PEImage, hdr: pathlib.Path) -> tuple[int, list[str]]:
    text = hdr.read_text(encoding="utf-8")
    hexes = lambda s: [int(x, 16) for x in re.findall(r"0x[0-9a-fA-F]+", s)]
    failed = []
    total = 0

    for m in re.finditer(r'^\s*P\((\w+),\s*"[^"]*",\s*(0x[0-9a-fA-F]+),\s*([^)]*)\)', text, re.M):
        total += 1
        pid, rva, want = m.group(1), int(m.group(2), 16), bytes(hexes(m.group(3)))
        if pe.rd(rva, len(want)) != want:
            failed.append(f"P:{pid}@0x{rva:x}")

    for m in re.finditer(r'^\s*S\((\w+),\s*(0x[0-9a-fA-F]+),\s*([^)]*)\)', text, re.M):
        total += 1
        sid, rva, want = m.group(1), int(m.group(2), 16), bytes(hexes(m.group(3)))
        if pe.rd(rva, len(want)) != want:
            failed.append(f"S:{sid}@0x{rva:x}")

    for m in re.finditer(r'^\s*R\((\w+),\s*(0x[0-9a-fA-F]+),\s*(\d+),\s*(\d+),\s*(0x[0-9a-fA-F]+)\)', text, re.M):
        total += 1
        rid = m.group(1)
        rva = int(m.group(2), 16)
        off = int(m.group(3))
        ln = int(m.group(4))
        target = int(m.group(5), 16)
        disp = struct.unpack("<i", pe.rd(rva + off, 4))[0]
        if rva + ln + disp != target:
            failed.append(f"R:{rid}@0x{rva:x}")

    return total, failed


def verify_profiler_probes(pe: PEImage, hdr: pathlib.Path) -> tuple[int, list[str]]:
    text = hdr.read_text(encoding="utf-8")
    hexes = lambda s: [int(x, 16) for x in re.findall(r"0x[0-9a-fA-F]+", s)]
    failed = []
    total = 0
    for m in re.finditer(r'X\(\d+,\s*"([^"]+)",\s*"[^"]+",\s*(0x[0-9a-fA-F]+),\s*\w+,\s*([^)]*)\)', text):
        total += 1
        name, rva, want = m.group(1), int(m.group(2), 16), bytes(hexes(m.group(3)))
        if pe.rd(rva, len(want)) != want:
            failed.append(f"Probe:{name}@0x{rva:x}")
    return total, failed


def main() -> int:
    ap = argparse.ArgumentParser(description="Verify civ6-perf-linux-patch targets against Civ 6 binaries.")
    ap.add_argument("--game", required=True, type=pathlib.Path, help="Path to Sid Meier's Civilization VI directory")
    args = ap.parse_args()

    ok = True
    bin_dir = args.game / "Base/Binaries/Win64Steam"
    fnv_targets = [
        ("SyncFix",  REPO_ROOT / "modules/global/sync_fix/SyncFixTargets.h"),
        ("SaveList", REPO_ROOT / "modules/global/save_list/SaveListTargets.h"),
        ("ModQuery", REPO_ROOT / "modules/global/mod_query/ModQueryTargets.h"),
        ("FastIO",   REPO_ROOT / "modules/global/fast_io/FastIOTargets.h"),
        ("LoadFast", REPO_ROOT / "modules/global/load_fast/LoadFastTargets.h"),
        ("FtsFast",  REPO_ROOT / "modules/global/fts_fast/FtsFastTargets.h"),
        ("StringInternFast", REPO_ROOT / "modules/global/string_intern/StringInternTargets.h"),
        ("SaveFast", REPO_ROOT / "modules/global/save_fast/SaveFastTargets.h"),
        ("RenderPoolFast", REPO_ROOT / "modules/global/render_pool/RenderPoolTargets.h"),
    ]
    eng_hdr = REPO_ROOT / "modules/global/engine/EngineTargets.h"

    for variant, exe_name in (("DX11", "CivilizationVI.exe"), ("DX12", "CivilizationVI_DX12.exe")):
        exe_path = bin_dir / exe_name
        if not exe_path.is_file():
            print(f"SKIP: {exe_path} not found")
            continue
        pe = PEImage(exe_path)
        for label, hdr in fnv_targets:
            cnt, fail = verify_fnv_header(pe, hdr, variant)
            if fail or cnt == 0:
                ok = False
                print(f"FAIL: {label} vs {exe_name}: {fail}")
            else:
                print(f"PASS: {label} vs {exe_name} ({cnt}/{cnt} hashes match)")
        cnt, fail = verify_engine(pe, eng_hdr, variant)
        if fail or cnt == 0:
            ok = False
            print(f"FAIL: Engine vs {exe_name}: {fail}")
        else:
            print(f"PASS: Engine vs {exe_name} ({cnt}/{cnt} signatures match)")

    db_path = bin_dir / "DatabaseDLL_FinalRelease.dll"
    if db_path.is_file():
        pe = PEImage(db_path)
        for label, hdr in (
            ("SqliteFast", REPO_ROOT / "modules/global/sqlite_fast/SqliteFastTargets.h"),
            ("FtsFast",    REPO_ROOT / "modules/global/fts_fast/FtsFastTargets.h"),
        ):
            cnt, fail = verify_fnv_header(pe, hdr, "DatabaseDll")
            if fail or cnt == 0:
                ok = False
                print(f"FAIL: {label} vs {db_path.name}: {fail}")
            else:
                print(f"PASS: {label} vs {db_path.name} ({cnt}/{cnt} hashes match)")
    else:
        print(f"SKIP: {db_path} not found")

    gc_path = args.game / "DLC/Expansion2/Binaries/Win64/GameCore_XP2_FinalRelease.dll"
    if gc_path.is_file():
        pe = PEImage(gc_path)
        cnt, fail = verify_gamecore(pe, REPO_ROOT / "modules/gamecore/GameCoreTargets.h")
        if fail or cnt != 196:
            ok = False
            print(f"FAIL: GameCore vs {gc_path.name} ({cnt} checked): {fail}")
        else:
            print(f"PASS: GameCore vs {gc_path.name} ({cnt}/{cnt} prologues/sites/rels match)")
        pcnt, pfail = verify_profiler_probes(pe, REPO_ROOT / "modules/gamecore/profiler/ProfilerTargets.h")
        if pfail or pcnt != 44:
            ok = False
            print(f"FAIL: Profiler vs {gc_path.name} ({pcnt} checked): {pfail}")
        else:
            print(f"PASS: Profiler vs {gc_path.name} ({pcnt}/{pcnt} probe prologues match)")
    else:
        print(f"SKIP: {gc_path} not found")

    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
