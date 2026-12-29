#!/usr/bin/env python3
"""
MLB The Show 17 PC — Multi-Layer Profiling Analyzer & Basic-Block CFG Extractor.

Reads:
  <dir>/cpu_samples.json
  <dir>/cpu_stacks.folded
  <dir>/bbgpu_profile.json
  <dir>/bbgpu_bridge_stats.json
  <dir>/diag_report.json
  <dir>/run.log (optional)

Writes:
  <dir>/profile_analysis.md
  <dir>/profile_analysis.json
"""

from __future__ import annotations

import argparse
import bisect
import collections
import json
import os
import re
import struct
import subprocess
import sys
from pathlib import Path
from typing import Any, Dict, List, Optional, Tuple

LLVM_SYM_CANDIDATES = [
    r"C:\msys64\clang64\bin\llvm-symbolizer.exe",
    r"C:\Program Files\LLVM\bin\llvm-symbolizer.exe",
    "llvm-symbolizer",
]
LLVM_OBJDUMP_CANDIDATES = [
    r"C:\msys64\clang64\bin\llvm-objdump.exe",
    r"C:\Program Files\LLVM\bin\llvm-objdump.exe",
    "llvm-objdump",
]

WAIT_FUNC_PATTERNS = (
    "NtWaitFor",
    "NtDelayExecution",
    "NtRemoveIoCompletion",
    "ZwWaitFor",
    "WaitForSingleObject",
    "WaitForMultipleObjects",
    "SleepConditionVariable",
    "RtlSleepConditionVariable",
    "MsgWaitForMultipleObjects",
    "NtUserGetMessage",
    "NtUserWaitMessage",
    "NtYieldExecution",
)

BRANCH_MNEMONICS = {
    "jmp", "jmpq", "jo", "jno", "jb", "jnb", "jae", "jc", "jnc", "je", "jz",
    "jne", "jnz", "jbe", "jna", "ja", "jnbe", "js", "jns", "jp", "jpe", "jnp",
    "jpo", "jl", "jnge", "jge", "jnl", "jle", "jng", "jg", "jnle", "jrcxz",
    "jecxz", "jcxz", "loop", "loope", "loopne", "ret", "retq", "retn", "ud2",
    "int3", "call", "callq",
}
COND_BRANCH_MNEMONICS = {
    "jo", "jno", "jb", "jnb", "jae", "jc", "jnc", "je", "jz", "jne", "jnz",
    "jbe", "jna", "ja", "jnbe", "js", "jns", "jp", "jpe", "jnp", "jpo", "jl",
    "jnge", "jge", "jnl", "jle", "jng", "jg", "jnle", "jrcxz", "jecxz", "jcxz",
    "loop", "loope", "loopne",
}


def find_tool(candidates: List[str]) -> Optional[str]:
    for c in candidates:
        if os.path.isabs(c) and os.path.exists(c):
            return c
        if not os.path.isabs(c):
            try:
                r = subprocess.run([c, "--version"], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
                if r.returncode == 0:
                    return c
            except OSError:
                pass
    return None


def read_pe_image_base(path: str) -> Optional[int]:
    try:
        with open(path, "rb") as f:
            mz = f.read(64)
            if len(mz) < 64 or mz[:2] != b"MZ":
                return None
            pe_off = struct.unpack_from("<I", mz, 0x3C)[0]
            f.seek(pe_off)
            sig = f.read(4)
            if sig != b"PE\x00\x00":
                return None
            coff = f.read(20)
            if len(coff) < 20:
                return None
            opt_size = struct.unpack_from("<H", coff, 16)[0]
            opt = f.read(opt_size)
            if len(opt) < 32:
                return None
            magic = struct.unpack_from("<H", opt, 0)[0]
            if magic == 0x20B:  # PE32+
                return struct.unpack_from("<Q", opt, 24)[0]
            if magic == 0x10B:  # PE32
                return struct.unpack_from("<I", opt, 28)[0]
    except OSError:
        return None
    return None


def read_elf_load0_offset(path: str) -> Optional[Tuple[int, int, int]]:
    """Return (file_offset, vaddr, filesz) of executable PT_LOAD[0] in PS4 FSELF/ELF."""
    try:
        with open(path, "rb") as f:
            data = f.read(0x4000)
        # FSELF magic: 4F 15 3D 1D; ELF starts at embedded offset
        elf_off = data.find(b"\x7fELF")
        if elf_off < 0:
            return None
        e = data[elf_off:]
        if len(e) < 64:
            return None
        phoff = struct.unpack_from("<Q", e, 32)[0]
        phentsize = struct.unpack_from("<H", e, 54)[0]
        phnum = struct.unpack_from("<H", e, 56)[0]
        for i in range(phnum):
            off = phoff + i * phentsize
            if off + 56 > len(e):
                break
            p_type, p_flags, p_offset, p_vaddr, _p_paddr, p_filesz, _p_memsz, _p_align = (
                struct.unpack_from("<IIQQQQQQ", e, off)
            )
            if p_type == 1 and (p_flags & 1):  # PT_LOAD & PF_X
                return (elf_off + p_offset, p_vaddr, p_filesz)
    except OSError:
        return None
    return None


def load_json(path: Path) -> Optional[Dict[str, Any]]:
    if not path.exists():
        return None
    try:
        with path.open("r", encoding="utf-8", errors="replace") as f:
            return json.load(f)
    except Exception as exc:
        print(f"[WARN] Failed to load {path}: {exc}", file=sys.stderr)
        return None


def find_module(mods: List[Dict[str, Any]], addr: int) -> Optional[Dict[str, Any]]:
    for m in mods:
        base = m["_base_int"]
        if base <= addr < base + m["size"]:
            return m
    return None


def symbolize_batch(sym_tool: str, binary_path: str, file_vas: List[int]) -> Dict[int, Dict[str, Any]]:
    """Symbolize a batch of virtual addresses against binary_path using llvm-symbolizer."""
    out: Dict[int, Dict[str, Any]] = {}
    if not file_vas or not os.path.exists(binary_path):
        return out
    unique_vas = sorted(set(file_vas))
    inp = "\n".join(f"0x{va:x}" for va in unique_vas) + "\n"
    try:
        proc = subprocess.run(
            [sym_tool, "--output-style=JSON", "--inlining=true", "--demangle", "-e", binary_path],
            input=inp,
            text=True,
            capture_output=True,
            timeout=120,
        )
    except Exception as exc:
        print(f"[WARN] llvm-symbolizer failed on {binary_path}: {exc}", file=sys.stderr)
        return out
    if proc.returncode != 0 and not proc.stdout.strip():
        return out
    for line in proc.stdout.splitlines():
        line = line.strip()
        if not line:
            continue
        try:
            obj = json.loads(line)
        except json.JSONDecodeError:
            continue
        addr_s = obj.get("Address", "")
        try:
            addr = int(addr_s, 16)
        except ValueError:
            continue
        syms = obj.get("Symbol") or []
        if not syms:
            continue
        # Leaf frame is first when inlining=true
        leaf = syms[0]
        outer = syms[-1]
        out[addr] = {
            "func": leaf.get("FunctionName") or "",
            "outer_func": outer.get("FunctionName") or "",
            "file": leaf.get("FileName") or "",
            "line": leaf.get("Line") or 0,
            "start_addr": outer.get("StartAddress") or "",
            "start_size": outer.get("StartSize") or 0,
            "inlined_depth": len(syms),
        }
    return out


def get_pe_exports_fallback(objdump: str, binary_path: str) -> List[Tuple[int, str]]:
    """Parse export directory via llvm-objdump -p as fallback symbol names for system DLLs."""
    try:
        proc = subprocess.run([objdump, "-p", binary_path], text=True, capture_output=True, timeout=20)
    except Exception:
        return []
    exports: List[Tuple[int, str]] = []
    in_table = False
    for line in proc.stdout.splitlines():
        if "Export Table:" in line:
            in_table = True
            continue
        if in_table:
            if line.strip() == "" and exports:
                break
            m = re.match(r"^\s*\d+\s+([0-9a-fA-F]+)\s+(\S+)", line)
            if m:
                rva = int(m.group(1), 16)
                name = m.group(2)
                exports.append((rva, name))
    exports.sort()
    return exports


def lookup_export(exports: List[Tuple[int, str]], rva: int) -> Optional[Tuple[str, int]]:
    if not exports:
        return None
    idx = bisect.bisect_right(exports, (rva, "\xff" * 8)) - 1
    if idx >= 0:
        er, name = exports[idx]
        if rva - er < 0x10000:
            return (name, er)
    return None


def disassemble_and_split_bbs(
    objdump: str,
    binary_path: str,
    start_va: int,
    stop_va: int,
    sample_counts_by_va: Dict[int, int],
    sym_map: Dict[int, Dict[str, Any]],
) -> List[Dict[str, Any]]:
    try:
        proc = subprocess.run(
            [
                objdump, "-d", "-M", "intel",
                f"--start-address=0x{start_va:x}",
                f"--stop-address=0x{stop_va:x}",
                binary_path,
            ],
            text=True,
            capture_output=True,
            timeout=30,
        )
    except Exception:
        return []
    insns: List[Tuple[int, str, str, Optional[int]]] = []
    insn_re = re.compile(r"^\s*([0-9a-fA-F]+):\s+(?:[0-9a-fA-F]{2}\s+)+([a-zA-Z0-9_.]+)(?:\s+(.*))?$")
    target_re = re.compile(r"0x([0-9a-fA-F]+)")
    for line in proc.stdout.splitlines():
        m = insn_re.match(line)
        if not m:
            continue
        addr = int(m.group(1), 16)
        mnem = m.group(2).lower()
        ops = (m.group(3) or "").strip()
        target = None
        if mnem in COND_BRANCH_MNEMONICS or mnem in ("jmp", "jmpq"):
            tm = target_re.search(ops)
            if tm:
                target = int(tm.group(1), 16)
        insns.append((addr, mnem, ops, target))
    if not insns:
        return []

    addrs = [a for a, _, _, _ in insns]
    addr_set = set(addrs)
    leaders = {insns[0][0]}
    back_edge_targets = set()
    for i, (addr, mnem, _ops, target) in enumerate(insns):
        if mnem in BRANCH_MNEMONICS:
            if target is not None and target in addr_set:
                leaders.add(target)
                if target <= addr:
                    back_edge_targets.add(target)
            if i + 1 < len(insns):
                leaders.add(insns[i + 1][0])

    sorted_leaders = sorted(leaders)
    bbs: List[Dict[str, Any]] = []
    leader_idx = 0
    cur_insns: List[Tuple[int, str, str, Optional[int]]] = []
    for item in insns:
        addr = item[0]
        if cur_insns and leader_idx + 1 < len(sorted_leaders) and addr >= sorted_leaders[leader_idx + 1]:
            bbs.append(_finalize_bb(cur_insns, sample_counts_by_va, sym_map, back_edge_targets))
            cur_insns = []
            while leader_idx + 1 < len(sorted_leaders) and addr >= sorted_leaders[leader_idx + 1]:
                leader_idx += 1
        cur_insns.append(item)
    if cur_insns:
        bbs.append(_finalize_bb(cur_insns, sample_counts_by_va, sym_map, back_edge_targets))
    bbs.sort(key=lambda b: b["samples"], reverse=True)
    return bbs


def _finalize_bb(
    insns: List[Tuple[int, str, str, Optional[int]]],
    sample_counts_by_va: Dict[int, int],
    sym_map: Dict[int, Dict[str, Any]],
    back_edge_targets: set,
) -> Dict[str, Any]:
    start = insns[0][0]
    end = insns[-1][0]
    samples = 0
    hot_insns: List[Dict[str, Any]] = []
    for addr, mnem, ops, _t in insns:
        cnt = sample_counts_by_va.get(addr, 0)
        samples += cnt
        sym = sym_map.get(addr)
        loc = ""
        if sym and sym.get("file") and sym.get("line"):
            loc = f"{os.path.basename(sym['file'])}:{sym['line']}"
        hot_insns.append({
            "addr": f"0x{addr:x}",
            "text": f"{mnem} {ops}".strip(),
            "samples": cnt,
            "loc": loc,
        })
    return {
        "start": f"0x{start:x}",
        "end": f"0x{end:x}",
        "insn_count": len(insns),
        "is_loop_header": start in back_edge_targets,
        "samples": samples,
        "insns": hot_insns,
    }


def is_wait_symbol(name: str) -> bool:
    return any(p in name for p in WAIT_FUNC_PATTERNS)


def parse_wpr_pmc_csv(csv_path: Path) -> Optional[Dict[str, Any]]:
    """Aggregate WPR/ETW PMC counter values exported by tracerpt for mlb17-run.exe."""
    counters: Dict[str, int] = collections.Counter()
    target_names = (
        "TotalCycles", "InstructionRetired", "BranchInstructions",
        "BranchMispredictions", "DcacheMisses", "CacheMisses",
    )
    try:
        with csv_path.open("r", encoding="utf-8", errors="replace") as f:
            for line in f:
                if "mlb17-run" not in line.lower() and "Pmc" not in line and "PMC" not in line:
                    continue
                if "mlb17-run" not in line.lower():
                    continue
                for cname in target_names:
                    m = re.search(rf"{cname}\s*[:=,\s]\s*(?:0x[0-9a-fA-F]+|(\d+))", line)
                    if m and m.group(1):
                        counters[cname] += int(m.group(1))
    except OSError:
        return None
    if not counters:
        return None
    out: Dict[str, Any] = dict(counters)
    cyc = counters.get("TotalCycles", 0)
    ins = counters.get("InstructionRetired", 0)
    br = counters.get("BranchInstructions", 0)
    brm = counters.get("BranchMispredictions", 0)
    l1m = counters.get("DcacheMisses", 0)
    llcm = counters.get("CacheMisses", 0)
    out["ipc"] = (cyc and ins) and (ins / cyc) or 0.0
    out["branch_miss_pct"] = (br and (100.0 * brm / br)) or 0.0
    out["l1d_mpki"] = (ins and (1000.0 * l1m / ins)) or 0.0
    out["llc_mpki"] = (ins and (1000.0 * llcm / ins)) or 0.0
    out["cycles_per_llc_miss"] = (llcm and (cyc / llcm)) or 0.0
    return out


def analyze(profile_dir: Path, game_dir: Optional[Path]) -> Tuple[Dict[str, Any], str]:
    cpu = load_json(profile_dir / "cpu_samples.json")
    bbgpu = load_json(profile_dir / "bbgpu_profile.json")
    bridge = load_json(profile_dir / "bbgpu_bridge_stats.json")
    diag = load_json(profile_dir / "diag_report.json")
    run_log_path = profile_dir / "run.log"
    run_log_text = ""
    if run_log_path.exists():
        raw_log = run_log_path.read_bytes()
        if raw_log[:2] in (b"\xff\xfe", b"\xfe\xff"):
            run_log_text = raw_log.decode("utf-16", errors="replace")
        elif b"\x00" in raw_log[:200]:
            run_log_text = raw_log.decode("utf-16le", errors="replace")
        else:
            run_log_text = raw_log.decode("utf-8", errors="replace")

    sym_tool = find_tool(LLVM_SYM_CANDIDATES)
    objdump_tool = find_tool(LLVM_OBJDUMP_CANDIDATES)

    result: Dict[str, Any] = {
        "profile_dir": str(profile_dir),
        "symbolizer": sym_tool,
        "objdump": objdump_tool,
    }
    md: List[str] = []
    md.append(f"# Profile Analysis — `{profile_dir.name}`\n")

    if cpu:
        mods = cpu.get("modules", [])
        for m in mods:
            m["_base_int"] = int(m["base"], 16)
            m["_image_base"] = None
            if not m.get("is_guest") and os.path.exists(m.get("path", "")):
                m["_image_base"] = read_pe_image_base(m["path"])

        threads = cpu.get("threads", [])
        thread_by_tid = {t["tid"]: t for t in threads}

        # Group RIP samples by module for batch symbolization
        mod_vas: Dict[str, List[int]] = collections.defaultdict(list)
        mod_path_by_name: Dict[str, str] = {}
        mod_imgbase: Dict[str, int] = {}
        addr_to_mod_rva: Dict[int, Tuple[Dict[str, Any], int, int]] = {}

        def resolve_addr(addr: int) -> Tuple[Optional[Dict[str, Any]], int, int]:
            if addr in addr_to_mod_rva:
                return addr_to_mod_rva[addr]
            m = find_module(mods, addr)
            if not m:
                return (None, 0, addr)
            rva = addr - m["_base_int"]
            ib = m["_image_base"] if m["_image_base"] is not None else 0
            fva = ib + rva
            addr_to_mod_rva[addr] = (m, rva, fva)
            return (m, rva, fva)

        all_rips = [int(r["rip"], 16) for r in cpu.get("rip_samples", [])]
        for s in cpu.get("stack_samples", []):
            for fr in s.get("frames", []):
                all_rips.append(int(fr, 16))
        for addr in set(all_rips):
            m, rva, fva = resolve_addr(addr)
            if m and not m.get("is_guest") and m.get("path"):
                name_l = m["name"].lower()
                if name_l in ("bbgpu.dll", "mlb17-run.exe"):
                    mod_vas[m["name"]].append(fva)
                    mod_path_by_name[m["name"]] = m["path"]
                    mod_imgbase[m["name"]] = m["_image_base"] or 0

        sym_by_mod: Dict[str, Dict[int, Dict[str, Any]]] = {}
        if sym_tool:
            for mname, vas in mod_vas.items():
                sym_by_mod[mname] = symbolize_batch(sym_tool, mod_path_by_name[mname], vas)

        # Fallback export table resolution for system DLLs
        sys_exports: Dict[str, List[Tuple[int, str]]] = {}
        if objdump_tool:
            sys_needed = set()
            for r in cpu.get("rip_samples", []):
                m, _rva, _fva = resolve_addr(int(r["rip"], 16))
                if m and not m.get("is_guest") and m["name"].lower() not in ("bbgpu.dll", "mlb17-run.exe"):
                    sys_needed.add((m["name"], m.get("path", "")))
            for mname, mpath in sys_needed:
                if mpath and os.path.exists(mpath):
                    ex = get_pe_exports_fallback(objdump_tool, mpath)
                    if ex:
                        sys_exports[mname] = ex

        def sym_label(addr: int) -> Tuple[str, str, Optional[Dict[str, Any]]]:
            m, rva, fva = resolve_addr(addr)
            if not m:
                return ("<unknown>", f"0x{addr:x}", None)
            mname = m["name"]
            sm = sym_by_mod.get(mname, {}).get(fva)
            if sm and sm.get("func") and sm["func"] != "??":
                return (mname, sm["func"], sm)
            ex = sys_exports.get(mname)
            if ex:
                hit = lookup_export(ex, rva)
                if hit:
                    return (mname, hit[0], None)
            return (mname, f"{mname}+0x{rva:x}", None)

        # Compute module/function self counts (excluding obvious OS wait syscalls for "active")
        mod_active = collections.Counter()
        mod_all = collections.Counter()
        func_active = collections.Counter()
        func_meta: Dict[Tuple[str, str], Dict[str, Any]] = {}
        func_per_thread: Dict[int, collections.Counter] = collections.defaultdict(collections.Counter)
        func_va_samples: Dict[Tuple[str, str], Dict[int, int]] = collections.defaultdict(lambda: collections.defaultdict(int))
        total_active_samples = 0
        total_samples = int(cpu.get("total_samples", 0))

        for r in cpu.get("rip_samples", []):
            tid = r["tid"]
            cnt = int(r["count"])
            addr = int(r["rip"], 16)
            m, rva, fva = resolve_addr(addr)
            mname, fname, sm = sym_label(addr)
            mod_all[mname] += cnt
            if is_wait_symbol(fname):
                continue
            total_active_samples += cnt
            mod_active[mname] += cnt
            key = (mname, fname)
            func_active[key] += cnt
            func_per_thread[tid][key] += cnt
            func_va_samples[key][fva] += cnt
            if key not in func_meta:
                func_meta[key] = {
                    "module": mname,
                    "path": m.get("path", "") if m else "",
                    "is_guest": bool(m.get("is_guest")) if m else False,
                    "func": fname,
                    "file": sm.get("file", "") if sm else "",
                    "line": sm.get("line", 0) if sm else 0,
                    "outer_start": sm.get("start_addr", "") if sm else "",
                    "outer_size": sm.get("start_size", 0) if sm else 0,
                    "min_fva": fva,
                    "max_fva": fva,
                }
            else:
                func_meta[key]["min_fva"] = min(func_meta[key]["min_fva"], fva)
                func_meta[key]["max_fva"] = max(func_meta[key]["max_fva"], fva)

        # Inclusive stack counts
        func_incl = collections.Counter()
        for s in cpu.get("stack_samples", []):
            cnt = int(s["count"])
            seen = set()
            frames = s.get("frames", [])
            if not frames:
                continue
            _lm, leaf_fn, _lsm = sym_label(int(frames[0], 16))
            if is_wait_symbol(leaf_fn):
                continue
            for fr in frames:
                mname, fname, _sm = sym_label(int(fr, 16))
                k = (mname, fname)
                if k not in seen:
                    seen.add(k)
                    func_incl[k] += cnt

        # Summary header
        md.append(f"- Elapsed: `{cpu.get('elapsed_ms', 0):.1f} ms` | Rate: `{cpu.get('sample_hz')} Hz` | "
                  f"Ticks: `{cpu.get('total_ticks')}` | Total samples: `{total_samples}` | "
                  f"Active (non-wait) samples: `{total_active_samples}` | "
                  f"Unique RIPs: `{cpu.get('unique_rips')}` | Unique stacks: `{cpu.get('unique_stacks')}`\n")

        # Threads table
        md.append("## Threads (OS CPU Time, Hardware Cycles & Samples)\n")
        md.append("| TID | Name | User ms | Kernel ms | Total CPU ms | Cycles | Eff GHz | Samples |")
        md.append("| ---: | --- | ---: | ---: | ---: | ---: | ---: | ---: |")
        sorted_threads = sorted(threads, key=lambda t: t["user_ms"] + t["kernel_ms"], reverse=True)
        for t in sorted_threads[:35]:
            tot = t["user_ms"] + t["kernel_ms"]
            cyc = int(t.get("cycles", 0))
            ghz = float(t.get("effective_ghz", 0.0))
            md.append(f"| {t['tid']} | `{t['name']}` | {t['user_ms']:.1f} | {t['kernel_ms']:.1f} | {tot:.1f} | {cyc:,} | {ghz:.2f} | {t['samples']} |")
        md.append("")

        # CPU PMU Hardware Counters (optional ETW/WPR CSV)
        pmc_csv = profile_dir / "cpu_pmc_events.csv"
        if pmc_csv.exists():
            pmc_totals = parse_wpr_pmc_csv(pmc_csv)
            if pmc_totals:
                result["cpu_pmc"] = pmc_totals
                md.append("## CPU Hardware Counters (WPR/ETW PMU — `mlb17-run.exe`)\n")
                md.append(f"- Cycles: `{pmc_totals.get('TotalCycles', 0):,}` | Instructions Retired: `{pmc_totals.get('InstructionRetired', 0):,}` | **IPC: `{pmc_totals.get('ipc', 0):.3f}`**")
                md.append(f"- Branches: `{pmc_totals.get('BranchInstructions', 0):,}` | Branch Misses: `{pmc_totals.get('BranchMispredictions', 0):,}` | **Branch Miss Rate: `{pmc_totals.get('branch_miss_pct', 0):.2f}%`**")
                md.append(f"- L1D Misses (`DcacheMisses`): `{pmc_totals.get('DcacheMisses', 0):,}` (`{pmc_totals.get('l1d_mpki', 0):.2f}` MPKI) | LLC/Cache Misses (`CacheMisses`): `{pmc_totals.get('CacheMisses', 0):,}` (`{pmc_totals.get('llc_mpki', 0):.2f}` MPKI)")
                md.append(f"- Memory Stall Proxy (cycles per LLC miss): `{pmc_totals.get('cycles_per_llc_miss', 0):.1f}`\n")

        # Process memory & host heap allocation summary
        pmem = cpu.get("process_memory")
        hheap = cpu.get("host_heap")
        if pmem or hheap:
            md.append("## Host Process Memory & Heap Allocation Profiling\n")
            if pmem:
                md.append(f"- Page faults (delta): `{pmem.get('page_faults_delta', 0):,}` | Working Set: `{pmem.get('working_set_mib', 0):.1f} MiB` (peak `{pmem.get('peak_working_set_mib', 0):.1f} MiB`) | Private: `{pmem.get('private_bytes_mib', 0):.1f} MiB` | Pagefile peak: `{pmem.get('pagefile_peak_mib', 0):.1f} MiB`")
            if hheap:
                hb = hheap.get("buckets", {})
                md.append(f"- Host Heaps: `{hheap.get('heap_count', 0)}` | Live blocks: `{hheap.get('live_blocks', 0):,}` | Live: `{hheap.get('live_bytes', 0)/1048576:.2f} MiB` | Overhead: `{hheap.get('overhead_bytes', 0)/1048576:.2f} MiB` | Committed: `{hheap.get('committed_bytes', 0)/1048576:.2f} MiB` (truncated=`{hheap.get('truncated', False)}`)")
                md.append(f"- Size buckets: `<=64B={hb.get('le64',0):,}`, `<=256B={hb.get('le256',0):,}`, `<=1K={hb.get('le1k',0):,}`, `<=16K={hb.get('le16k',0):,}`, `<=256K={hb.get('le256k',0):,}`, `>256K={hb.get('gt256k',0):,}`")
            md.append("")

        # PDH GPU engine & process VRAM telemetry
        pdh = cpu.get("gpu_pdh_telemetry")
        if pdh:
            md.append("## GPU Hardware Telemetry (Windows PDH)\n")
            md.append(f"- Samples: `{pdh.get('samples', 0)}` | 3D avg/max: `{pdh.get('eng_3d_avg_pct', 0):.1f}%` / `{pdh.get('eng_3d_max_pct', 0):.1f}%` | Compute avg/max: `{pdh.get('eng_compute_avg_pct', 0):.1f}%` / `{pdh.get('eng_compute_max_pct', 0):.1f}%` | Copy avg/max: `{pdh.get('eng_copy_avg_pct', 0):.1f}%` / `{pdh.get('eng_copy_max_pct', 0):.1f}%` | Video avg/max: `{pdh.get('eng_video_avg_pct', 0):.1f}%` / `{pdh.get('eng_video_max_pct', 0):.1f}%`")
            md.append(f"- Dedicated VRAM avg/max: `{pdh.get('ded_vram_avg_mib', 0):.1f}` / `{pdh.get('ded_vram_max_mib', 0):.1f} MiB` (max delta `{pdh.get('ded_delta_mib_s_max', 0):.1f} MiB/s`) | Shared VRAM avg/max: `{pdh.get('shared_vram_avg_mib', 0):.1f}` / `{pdh.get('shared_vram_max_mib', 0):.1f} MiB` (max delta `{pdh.get('shared_delta_mib_s_max', 0):.1f} MiB/s`)\n")

        # Module distribution
        md.append("## Module Distribution (Active Non-Wait Samples)\n")
        md.append("| Module | Active Samples | % Active | All Samples |")
        md.append("| --- | ---: | ---: | ---: |")
        for mname, cnt in mod_active.most_common(15):
            pct = (100.0 * cnt / total_active_samples) if total_active_samples else 0.0
            md.append(f"| `{mname}` | {cnt} | {pct:.2f}% | {mod_all[mname]} |")
        md.append("")

        # Top self functions
        md.append("## Top Functions (Self % of Active Samples)\n")
        md.append("| # | % Self | % Incl | Self | Module | Function | Location |")
        md.append("| ---: | ---: | ---: | ---: | --- | --- | --- |")
        top_funcs = func_active.most_common(35)
        for idx, (k, cnt) in enumerate(top_funcs, 1):
            meta = func_meta[k]
            pct = (100.0 * cnt / total_active_samples) if total_active_samples else 0.0
            ipct = (100.0 * func_incl[k] / total_active_samples) if total_active_samples else 0.0
            loc = f"{os.path.basename(meta['file'])}:{meta['line']}" if meta["file"] and meta["line"] else ""
            md.append(f"| {idx} | {pct:.2f}% | {ipct:.2f}% | {cnt} | `{meta['module']}` | `{meta['func'][:90]}` | `{loc}` |")
        md.append("")

        # Per-thread hotspots for top CPU threads
        md.append("## Per-Thread Top Functions\n")
        for t in sorted_threads[:10]:
            tid = t["tid"]
            tot_cpu = t["user_ms"] + t["kernel_ms"]
            if tot_cpu < 10.0 and sum(func_per_thread[tid].values()) < 20:
                continue
            tf = func_per_thread[tid]
            tsum = sum(tf.values())
            md.append(f"### `{t['name']}` (TID {tid}, CPU={tot_cpu:.1f} ms, active_samples={tsum})\n")
            for k, cnt in tf.most_common(8):
                pct = (100.0 * cnt / tsum) if tsum else 0.0
                md.append(f"- **{pct:5.1f}%** ({cnt:4d}) `{k[0]}` :: `{k[1][:100]}`")
            md.append("")

        # Basic-block analysis for top hot functions in bbgpu.dll, mlb17-run.exe, and eboot.bin
        bb_results = []
        if objdump_tool:
            md.append("## Basic-Block Level Analysis (Top Hot Functions)\n")
            eboot_path = str(game_dir / "eboot.bin") if game_dir else ""
            eboot_load0 = read_elf_load0_offset(eboot_path) if eboot_path and os.path.exists(eboot_path) else None

            bb_candidates = 0
            for k, cnt in top_funcs:
                if bb_candidates >= 12:
                    break
                meta = func_meta[k]
                mname_l = meta["module"].lower()
                if mname_l in ("bbgpu.dll", "mlb17-run.exe") and os.path.exists(meta["path"]):
                    # Narrow window around sampled RVAs (fast & accurate)
                    lo = max(0, meta["min_fva"] - 0x40)
                    hi = meta["max_fva"] + 0x80
                    if meta["outer_start"] and meta["outer_size"]:
                        try:
                            s_va = int(meta["outer_start"], 16)
                            s_sz = int(meta["outer_size"])
                            if 0 < s_sz <= 0x4000 and s_va <= meta["min_fva"] and meta["max_fva"] < s_va + s_sz:
                                lo, hi = s_va, s_va + s_sz
                        except ValueError:
                            pass
                    bbs = disassemble_and_split_bbs(
                        objdump_tool, meta["path"], lo, hi,
                        func_va_samples[k], sym_by_mod.get(meta["module"], {}),
                    )
                    if bbs and bbs[0]["samples"] > 0:
                        bb_candidates += 1
                        bb_results.append({"module": meta["module"], "func": meta["func"], "samples": cnt, "bbs": bbs[:5]})
                        md.append(f"### `{meta['module']}` :: `{meta['func'][:90]}` ({cnt} samples)\n")
                        for bi, bb in enumerate(bbs[:3], 1):
                            if bb["samples"] == 0:
                                break
                            bpct = 100.0 * bb["samples"] / cnt
                            loop_tag = " [LOOP HEADER]" if bb["is_loop_header"] else ""
                            md.append(f"- **BB #{bi}** `{bb['start']}..{bb['end']}` ({bb['insn_count']} insns, **{bpct:.1f}%** of func, {bb['samples']} samples){loop_tag}:")
                            md.append("  ```asm")
                            for ins in bb["insns"][:18]:
                                mark = f" ; <== {ins['samples']}" if ins["samples"] else ""
                                loc = f" [{ins['loc']}]" if ins["loc"] else ""
                                md.append(f"  {ins['addr']}: {ins['text']}{mark}{loc}")
                            if len(bb["insns"]) > 18:
                                md.append(f"  ... ({len(bb['insns']) - 18} more insns)")
                            md.append("  ```")
                        md.append("")
                elif meta["is_guest"] and eboot_load0 and mname_l == "eboot":
                    # Raw file slice dump isn't ELF-addressed directly via objdump -d; note RVA range
                    rva_lo = meta["min_fva"]
                    rva_hi = meta["max_fva"]
                    bb_candidates += 1
                    md.append(f"### `eboot` :: `{meta['func']}` ({cnt} samples, RVA `0x{rva_lo:x}..0x{rva_hi:x}`)\n")

        result["cpu"] = {
            "total_samples": total_samples,
            "total_active_samples": total_active_samples,
            "modules_active": dict(mod_active.most_common(20)),
            "top_functions": [
                {
                    "module": k[0],
                    "func": k[1],
                    "self_samples": cnt,
                    "self_pct": round(100.0 * cnt / total_active_samples, 3) if total_active_samples else 0.0,
                    "incl_samples": func_incl[k],
                    "file": func_meta[k]["file"],
                    "line": func_meta[k]["line"],
                }
                for k, cnt in top_funcs
            ],
            "hot_basic_blocks": bb_results,
        }

    if bbgpu:
        result["bbgpu"] = bbgpu
        fr = bbgpu.get("frame", {})
        md.append("## bbgpu Frame-Level Summary\n")
        md.append(f"- Elapsed: `{bbgpu.get('elapsed_s', 0):.2f} s` | Frames: `{fr.get('total_frames', 0)}` | "
                  f"Avg FPS: `{fr.get('avg_fps', 0):.2f}` | Stutters >33ms: `{fr.get('stutters_gt33ms', 0)}` | >50ms: `{fr.get('stutters_gt50ms', 0)}`")
        md.append(f"- Frame ms: mean=`{fr.get('mean_ms', 0):.2f}` std=`{fr.get('stddev_ms', 0):.2f}` "
                  f"p50=`{fr.get('p50_ms', 0):.2f}` p95=`{fr.get('p95_ms', 0):.2f}` p99=`{fr.get('p99_ms', 0):.2f}` "
                  f"p99.9=`{fr.get('p999_ms', 0):.2f}` max=`{fr.get('max_ms', 0):.2f}`")
        md.append(f"- Draws: `{fr.get('total_draws', 0)}` | Dispatches: `{fr.get('total_dispatches', 0)}` | "
                  f"Submissions: `{fr.get('total_submissions', 0)}` | GPU thread: user=`{fr.get('gpu_thread_user_ms', 0):.1f} ms` "
                  f"sys=`{fr.get('gpu_thread_sys_ms', 0):.1f} ms` (`{fr.get('gpu_thread_us_per_draw', 0):.2f} us/draw`)")
        md.append(f"- Waits (ms): idle=`{fr.get('gpu_idle_ms', 0):.1f}` recorder=`{fr.get('sync_recording_ms', 0):.1f}` "
                  f"host_copies=`{fr.get('host_copies_wait_ms', 0):.1f}` ({fr.get('host_copy_waits', 0)} calls) "
                  f"copy_threads=`{fr.get('copy_threads_wait_ms', 0):.1f}` gpu_ticks=`{fr.get('tick_wait_ms', 0):.1f}`\n")

        gp = bbgpu.get("gpu_passes")
        if gp and gp.get("passes"):
            md.append(f"## GPU Passes (`BB_GPU_PROFILE=1`: {gp.get('total_ms_per_frame', 0):.2f} ms/frame over {gp.get('frames', 0)} frames, {gp.get('label_count', 0)} labels)\n")
            md.append("| ms/frame | calls/frame | total ms | Label |")
            md.append("| ---: | ---: | ---: | --- |")
            for p in gp["passes"][:30]:
                md.append(f"| {p['ms_per_frame']:.3f} | {p['calls_per_frame']:.2f} | {p['total_ms']:.1f} | `{p['label']}` |")
            md.append("")

        dp = bbgpu.get("draw_phases")
        if dp:
            md.append("## DrawPhases (Stage B Recording Thread)\n")
            for k in dp.get("kinds", []):
                if k["count"]:
                    md.append(f"- Kind `{k['name']}`: `{k['count']}` pkts, `{k['total_ms']:.1f} ms`, `{k['us_per_packet']:.2f} us/pkt`")
            md.append("")
            md.append("| Phase | Total ms |")
            md.append("| --- | ---: |")
            for ph in sorted(dp.get("phases", []), key=lambda x: x["total_ms"], reverse=True):
                if ph["total_ms"] > 0.1:
                    md.append(f"| `{ph['name']}` | {ph['total_ms']:.1f} |")
            md.append("")
            md.append("| ObtainBuffer Sub-phase | Calls | Total ms |")
            md.append("| --- | ---: | ---: |")
            for ob in dp.get("obtain_buffer", []):
                md.append(f"| `{ob['name']}` | {ob['calls']} | {ob['total_ms']:.1f} |")
            md.append("")

        sh = bbgpu.get("shaders", {})
        if sh:
            md.append("## Shaders & Runtime Translation\n")
            md.append(f"- Translated: `{sh.get('translated', 0)}` (worker=`{sh.get('worker_compiles', 0)}`, gpu_thread=`{sh.get('gpu_thread_compiles', 0)}`) | "
                      f"Shader cache hit/miss: `{sh.get('shader_cache_hits', 0)}` / `{sh.get('shader_cache_misses', 0)}`")
            md.append(f"- Pipelines created: gfx=`{sh.get('gfx_pipelines_created', 0)}` (hit/miss `{sh.get('pipe_gfx_hits', 0)}`/`{sh.get('pipe_gfx_misses', 0)}`), "
                      f"cs=`{sh.get('cs_pipelines_created', 0)}` (hit/miss `{sh.get('pipe_cs_hits', 0)}`/`{sh.get('pipe_cs_misses', 0)}`)")
            pt = sh.get("pass_times_ms", {})
            md.append("- Pass times (ms): " + ", ".join(f"{k}=`{v:.2f}`" for k, v in pt.items()))
            if sh.get("by_stage"):
                md.append("\n| Stage | Count | GCN insns | GCN BBs | IR BBs | IR insns | SPIR-V words | Total ms |")
                md.append("| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |")
                for st in sh["by_stage"]:
                    md.append(f"| `{st['stage']}` | {st['count']} | {st['gcn_insns']} | {st['gcn_bbs']} | {st['ir_bbs']} | {st['ir_insns']} | {st['spirv_words']} | {st['total_ms']:.2f} |")
            md.append("")

        # GPU Pipeline Hardware Stats (VK_KHR_pipeline_executable_properties)
        hw_pipes = bbgpu.get("gpu_hw_pipelines") or []
        if hw_pipes:
            md.append("## GPU Pipeline Hardware Stats (`VK_KHR_pipeline_executable_properties`)\n")
            md.append("| Type | Stage | VS / CS-PS Hash | Wave | VGPR | SGPR | LDS (B) | Scratch (B) | ISA | Theo CU Occ % |")
            md.append("| --- | --- | --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |")
            for hp in hw_pipes[:40]:
                typ = "CS" if hp.get("is_compute") else "GFX"
                hstr = hp.get("ps_or_cs_hash", "") if hp.get("is_compute") else f"{hp.get('vs_hash', '')[-8:]} / {hp.get('ps_or_cs_hash', '')[-8:]}"
                md.append(f"| {typ} | `{hp.get('stage', '')}` | `{hstr}` | {hp.get('subgroup', 0)} | {hp.get('vgprs', 0)} | {hp.get('sgprs', 0)} | {hp.get('lds_bytes', 0)} | {hp.get('scratch_bytes', 0)} | {hp.get('isa_bytes', 0)} | {hp.get('occupancy_pct', 0):.1f}% |")
            md.append("")

        # Critical Path per Frame
        cp = bbgpu.get("critical_path")
        if cp and cp.get("frames", 0):
            md.append(f"## Per-Frame Critical Path ({cp.get('frames', 0)} frames)\n")
            md.append("| Stage | Mean ms | Total ms | Critical Hits | % Frames |")
            md.append("| --- | ---: | ---: | ---: | ---: |")
            cfr = max(1, int(cp.get("frames", 1)))
            for st in cp.get("stages", []):
                pct = 100.0 * st.get("critical_hits", 0) / cfr
                md.append(f"| `{st.get('stage', '')}` | {st.get('mean_ms', 0):.3f} | {st.get('total_ms', 0):.1f} | {st.get('critical_hits', 0)} | {pct:.1f}% |")
            sf = cp.get("slowest_frames", [])
            if sf:
                md.append("\n### Top 15 Slowest Frames\n")
                md.append("| Frame | Total ms | Dominant | StgA Drain | StgB Busy | BindTex | GPU Act | VkWait | HostCopy | Fault | ShComp | Draws | Evict |")
                md.append("| ---: | ---: | --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |")
                for f in sf[:15]:
                    md.append(f"| {f.get('frame', 0)} | {f.get('frame_ms', 0):.2f} | `{f.get('dominant', '')}` | {f.get('stage_a_drain_ms', 0):.2f} | {f.get('stage_b_busy_ms', 0):.2f} | {f.get('bind_tex_ms', 0):.2f} | {f.get('gpu_active_ms', 0):.2f} | {f.get('vk_wait_ms', 0):.2f} | {f.get('host_copy_ms', 0):.2f} | {f.get('fault_wait_ms', 0):.2f} | {f.get('shader_compile_ms', 0):.2f} | {f.get('draws', 0)} | {f.get('evictions', 0)} |")
            md.append("")

        # Internal bbgpu Lock Profiling
        locks = bbgpu.get("locks") or []
        if locks:
            tname_map = {t["tid"]: t["name"] for t in (cpu.get("threads", []) if cpu else [])}
            md.append("## Lock Profiling (`bbgpu.dll` Internal)\n")
            md.append("| Lock | Acquires | Contentions | Cont % | Wait ms | Max Wait ms | Hold ms | Max Hold ms | Top Owner | Top Waiter |")
            md.append("| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | --- | --- |")
            for lk in sorted(locks, key=lambda x: x.get("wait_ms", 0), reverse=True):
                acq = lk.get("acquires", 0)
                cnt = lk.get("contentions", 0)
                cpct = (100.0 * cnt / acq) if acq else 0.0
                ot = lk.get("top_owner_tid", 0)
                wt = lk.get("top_waiter_tid", 0)
                ostr = f"`{tname_map.get(ot, ot)}`" if ot else "-"
                wstr = f"`{tname_map.get(wt, wt)}`" if wt else "-"
                md.append(f"| `{lk.get('name', '')}` | {acq:,} | {cnt:,} | {cpct:.2f}% | {lk.get('wait_ms', 0):.3f} | {lk.get('max_wait_ms', 0):.3f} | {lk.get('hold_ms', 0):.3f} | {lk.get('max_hold_ms', 0):.3f} | {ostr} | {wstr} |")
            md.append("")

        # GPU / VMA / Staging Allocation Profiling
        allocs = bbgpu.get("allocations")
        if allocs:
            md.append("## GPU Allocation Profiling (`bbgpu.dll` VMA & Staging)\n")
            im = allocs.get("images", {})
            bf = allocs.get("buffers", {})
            stg = allocs.get("staging", {})
            sb = allocs.get("size_buckets", {})
            md.append(f"- Images: allocs=`{im.get('allocs',0):,}` (`{im.get('alloc_mib',0):.1f} MiB`), frees=`{im.get('frees',0):,}` (`{im.get('free_mib',0):.1f} MiB`), live=`{im.get('live_mib',0):.1f} MiB`, peak=`{im.get('peak_mib',0):.1f} MiB`")
            md.append(f"- Buffers: allocs=`{bf.get('allocs',0):,}` (`{bf.get('alloc_mib',0):.1f} MiB`), frees=`{bf.get('frees',0):,}` (`{bf.get('free_mib',0):.1f} MiB`), live=`{bf.get('live_mib',0):.1f} MiB`, peak=`{bf.get('peak_mib',0):.1f} MiB`")
            md.append(f"- StagingPool requests: `{stg.get('requests',0):,}` (`{stg.get('bytes_mib',0):.1f} MiB`)")
            md.append(f"- Size buckets: `<=4K={sb.get('le4k',0):,}`, `<=64K={sb.get('le64k',0):,}`, `<=1M={sb.get('le1m',0):,}`, `<=16M={sb.get('le16m',0):,}`, `>16M={sb.get('gt16m',0):,}`")
            tims = allocs.get("top_images") or []
            if tims:
                md.append("\n| W×H | vkFormat | Guest MiB | Host VRAM MiB | Amp Ratio |")
                md.append("| --- | ---: | ---: | ---: | ---: |")
                for ti in tims[:20]:
                    md.append(f"| {ti.get('w',0)}×{ti.get('h',0)} | {ti.get('vk_fmt',0)} | {ti.get('guest_mib',0):.2f} | {ti.get('vram_mib',0):.2f} | {ti.get('amp_ratio',0):.2f}× |")
            md.append("")

        vr = bbgpu.get("vram")
        if vr:
            md.append("## GPU Memory (VRAM)\n")
            md.append(f"- Device memory: `{vr.get('device_memory_mib', 0):.1f} MiB` | Process usage: `{vr.get('process_usage_mib', 0):.1f} MiB` | Driver budget: `{vr.get('driver_budget_mib', 0):.1f} MiB`")
            md.append(f"- VMA: blocks=`{vr.get('vma_block_count', 0)}` (`{vr.get('vma_block_mib', 0):.1f} MiB`), allocs=`{vr.get('vma_alloc_count', 0)}` (`{vr.get('vma_alloc_mib', 0):.1f} MiB`), frag=`{vr.get('vma_frag_mib', 0):.1f} MiB`")
            md.append(f"- Owners: images=`{vr.get('image_count', 0)}` (`{vr.get('image_mib', 0):.1f} MiB`), arenas=`{vr.get('arena_count', 0)}` (`{vr.get('arena_mib', 0):.1f} MiB`, host=`{vr.get('arena_host_mib', 0):.1f} MiB`), buffers=`{vr.get('buffer_mib', 0):.1f} MiB`")
            md.append(f"- Failures/Fallbacks: failed=`{vr.get('failed_allocs', 0)}`, recovered=`{vr.get('recovered_allocs', 0)}`, host_fallbacks=`{vr.get('host_fallbacks', 0)}`\n")

        ds = bbgpu.get("dma_sync", {})
        if ds:
            md.append("## DMA & CPU<->GPU<->RAM Synchronization\n")
            md.append(f"- Uploads: images=`{ds.get('image_upload_bytes', 0)/1048576:.2f} MiB`, buffers=`{ds.get('buffer_upload_bytes', 0)/1048576:.2f} MiB`, registered_images=`{ds.get('images_registered', 0)}`")
            md.append(f"- Downloads: buf=`{ds.get('download_buffer_count', 0)}` (`{ds.get('download_buffer_bytes', 0)/1048576:.2f} MiB`), img=`{ds.get('download_image_count', 0)}` (`{ds.get('download_image_bytes', 0)/1048576:.2f} MiB`)")
            md.append(f"- PM4 DMA: copy=`{ds.get('dma_copy_count', 0)}` (`{ds.get('dma_copy_bytes', 0)/1048576:.2f} MiB`), fill=`{ds.get('dma_fill_count', 0)}` (`{ds.get('dma_fill_bytes', 0)/1048576:.2f} MiB`), gds=`{ds.get('dma_gds_count', 0)}`, prefetch=`{ds.get('dma_prefetch_count', 0)}`, write_data=`{ds.get('write_data_count', 0)}` (`{ds.get('write_data_bytes', 0)} B`), eop=`{ds.get('eop_count', 0)}`, eos=`{ds.get('eos_count', 0)}`")
            md.append(f"- Page tracker: faults=`{ds.get('tracker_faults', 0)}`, merges=`{ds.get('gpu_merges', 0)}`, read_backs=`{ds.get('gpu_read_backs', 0)}`, side_dl=`{ds.get('gpu_side_downloads', 0)}` (`{ds.get('gpu_side_download_ms', 0):.2f} ms`), dead_drops=`{ds.get('dead_gpu_drops', 0)}`")
            md.append(f"- Protect: calls=`{ds.get('protect_calls', 0)}` (`{ds.get('protect_pages', 0)}` pages), revoke=`{ds.get('protect_revoke_calls', 0)}` (`{ds.get('protect_revoke_pages', 0)}` pages)")
            md.append(f"- Vulkan: submits=`{ds.get('vk_queue_submits', 0)}`, timeline_waits=`{ds.get('vk_timeline_waits', 0)}` (`{ds.get('vk_timeline_wait_ms', 0):.2f} ms`), barrier_flushes=`{ds.get('vk_barrier_flushes', 0)}` (mem=`{ds.get('vk_barriers_mem', 0)}`, img=`{ds.get('vk_barriers_img', 0)}`, copy=`{ds.get('vk_copy_barriers', 0)}`)")
            fb = ds.get("fault_buckets_us", {})
            md.append(f"- Fault latency histogram (us): `<10={fb.get('lt10',0)}`, `<100={fb.get('lt100',0)}`, `<1ms={fb.get('lt1000',0)}`, `<5ms={fb.get('lt5000',0)}`, `<20ms={fb.get('lt20000',0)}`, `>=20ms={fb.get('ge20000',0)}`, max=`{fb.get('longest_us',0)} us`\n")

    if bridge:
        result["bridge"] = bridge
        br = bridge.get("bridge", {})
        vm = bridge.get("vmem", {})
        md.append("## bbgpu Bridge & VMem Coherency Overhead\n")
        for k, v in br.items():
            md.append(f"- `bridge.{k}` = `{v}`")
        for k, v in vm.items():
            md.append(f"- `vmem.{k}` = `{v}`")
        md.append("")

    if run_log_text:
        # Summarize notable warnings/stats from run.log
        sanitize_warns = run_log_text.count("SanitizeCopyLayers")
        pressure_lines = [ln.strip() for ln in run_log_text.splitlines() if "memory pressure" in ln]
        if sanitize_warns or pressure_lines:
            md.append("## Log Highlights\n")
            if sanitize_warns:
                md.append(f"- `SanitizeCopyLayers` warnings: `{sanitize_warns}`")
            if pressure_lines:
                md.append(f"- `Texture cache: memory pressure` reports: `{len(pressure_lines)}` (last: `{pressure_lines[-1]}`)")
            md.append("")

    if diag:
        result["diag"] = diag
        dsync = diag.get("sync", {})
        top_objs = dsync.get("top_objects") or []
        if top_objs:
            md.append("## Lock Profiling (HLE / Host Sync Objects)\n")
            md.append("| Kind | Name / ID | Acquires | Cont | Wait ms | Max Wait ms | Hold ms | Max Hold ms | Top Owner(s) | Last Waiter |")
            md.append("| --- | --- | ---: | ---: | ---: | ---: | ---: | ---: | --- | --- |")
            for o in top_objs[:25]:
                label = o.get("name") or o.get("obj_id", "")
                owners = ", ".join(f"{ow.get('name') or ow.get('tid')}({ow.get('count')})" for ow in (o.get("top_owners") or [])) or "-"
                lw = o.get("last_waiter_name") or (str(o.get("last_waiter_tid")) if o.get("last_waiter_tid") else "-")
                md.append(f"| `{o.get('kind','')}` | `{label}` | {o.get('acquires',0):,} | {o.get('contentions',0):,} | {o.get('wait_ms',0):.3f} | {o.get('max_wait_ms',0):.3f} | {o.get('hold_ms',0):.3f} | {o.get('max_hold_ms',0):.3f} | {owners} | {lw} |")
            md.append("")
        dalloc = diag.get("allocations")
        if dalloc:
            md.append("## Guest VMem Allocation Profiling (`diag_report.json`)\n")
            md.append(f"- Direct allocs: `{dalloc.get('vmem_direct_allocs',0):,}` (`{dalloc.get('vmem_direct_alloc_bytes',0)/1048576:.1f} MiB`) | releases: `{dalloc.get('vmem_direct_releases',0):,}` (`{dalloc.get('vmem_direct_release_bytes',0)/1048576:.1f} MiB`)")
            md.append(f"- Flex maps: `{dalloc.get('vmem_flex_maps',0):,}` (`{dalloc.get('vmem_flex_map_bytes',0)/1048576:.1f} MiB`) | Pool commit: `{dalloc.get('vmem_pool_commit_bytes',0)/1048576:.1f} MiB` | Unmaps: `{dalloc.get('vmem_unmaps',0):,}` | mprotects: `{dalloc.get('vmem_mprotects',0):,}`\n")

    return result, "\n".join(md)


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("profile_dir", help="Directory containing cpu_samples.json / bbgpu_profile.json / diag_report.json")
    ap.add_argument("--game-dir", default=r"D:\mlb17\CUSA06387", help="Optional game directory for guest eboot info")
    ap.add_argument("--out", default="", help="Optional output markdown path")
    args = ap.parse_args()

    pdir = Path(args.profile_dir)
    if not pdir.is_dir():
        print(f"[ERROR] Directory not found: {pdir}", file=sys.stderr)
        return 1
    gdir = Path(args.game_dir) if args.game_dir else None
    result, md = analyze(pdir, gdir)

    out_md = Path(args.out) if args.out else (pdir / "profile_analysis.md")
    out_json = pdir / "profile_analysis.json"
    out_md.write_text(md, encoding="utf-8")
    out_json.write_text(json.dumps(result, indent=2), encoding="utf-8")
    print(f"Wrote {out_md} and {out_json}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
