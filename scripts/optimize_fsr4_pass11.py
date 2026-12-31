#!/usr/bin/env python3
"""Eliminate per-thread scratch spills in FSR 4 v07 *_pass11.spv shaders.

In the original v07 INT8 pass 11 shaders, read-only constant weight/offset
arrays (including uint[512] = 2048 B and uint[576] = 2304 B) are allocated as
Function-scope OpVariables and re-stored via OpStore (with one OpStore inside
the inner loop, which also lacks Unroll). On AMD's proprietary Windows Vulkan
driver (AMDVLK/LLPC), this causes scratchMemUsageInBytes=4608 (~12 ms at 4K).

This script promotes those read-only Function arrays to module-scope Private
variables with constant initializers (listed in OpEntryPoint), marks
OpLoopMerge ... None as Unroll, runs `spirv-opt --loop-unroll -O`, and
validates with `spirv-val --target-env vulkan1.3`. Output is bit-exact.
"""

from __future__ import annotations

import pathlib
import re
import subprocess
import sys
import tempfile


def optimize_spv(spv_path: pathlib.Path) -> str:
    with tempfile.TemporaryDirectory(prefix="fsr4_p11_") as tmp_dir:
        tmp = pathlib.Path(tmp_dir)
        asm_in = tmp / "in.spvasm"
        asm_out = tmp / "out.spvasm"
        spv_mid = tmp / "mid.spv"
        spv_out = tmp / "out.spv"

        subprocess.run(
            ["spirv-dis", str(spv_path), "-o", str(asm_in)],
            check=True,
        )
        lines = asm_in.read_text(encoding="utf-8").splitlines()

        func_vars: dict[str, str] = {}
        ptr_types: dict[str, tuple[str, str]] = {}
        for line in lines:
            m = re.match(r"\s*(%\S+)\s*=\s*OpTypePointer\s+(\S+)\s+(%\S+)", line)
            if m:
                ptr_types[m.group(1)] = (m.group(2), m.group(3))
                continue
            m = re.match(r"\s*(%\S+)\s*=\s*OpVariable\s+(%\S+)\s+Function$", line)
            if m:
                func_vars[m.group(1)] = m.group(2)

        stores: dict[str, set[str]] = {}
        ac_to_var: dict[str, str] = {}
        written_ac: set[str] = set()
        for line in lines:
            m = re.match(r"\s*(%\S+)\s*=\s*OpAccessChain\s+(%\S+)\s+(%\S+)\s+.*", line)
            if m and m.group(3) in func_vars:
                ac_to_var[m.group(1)] = m.group(3)
                continue
            m = re.match(r"\s*OpStore\s+(%\S+)\s+(%\S+)", line)
            if m:
                dst, val = m.group(1), m.group(2)
                if dst in func_vars:
                    stores.setdefault(dst, set()).add(val)
                elif dst in ac_to_var:
                    written_ac.add(ac_to_var[dst])

        # Only promote Function variables initialized exclusively by a single
        # constant OpStore and never written through any OpAccessChain.
        promote: dict[str, tuple[str, str]] = {}
        for var, ptr_ty in func_vars.items():
            vals = stores.get(var)
            if vals and len(vals) == 1 and var not in written_ac:
                promote[var] = (ptr_ty, next(iter(vals)))

        if not promote:
            return "skipped (already optimized)"

        existing_priv_ptrs = {
            elem: name for name, (storage, elem) in ptr_types.items() if storage == "Private"
        }
        needed_priv_ptrs: dict[str, str] = {}

        def get_priv_ptr(elem: str) -> str:
            if elem in existing_priv_ptrs:
                return existing_priv_ptrs[elem]
            if elem not in needed_priv_ptrs:
                idx = 0
                while True:
                    cand = f"%_ptr_Private_opt_{idx}"
                    if cand not in ptr_types and cand not in needed_priv_ptrs.values():
                        needed_priv_ptrs[elem] = cand
                        break
                    idx += 1
            return needed_priv_ptrs[elem]

        # Check all OpAccessChain results derived from promoted variables.
        ac_elem_map: dict[str, str] = {}
        for line in lines:
            m = re.match(r"\s*(%\S+)\s*=\s*OpAccessChain\s+(%\S+)\s+(%\S+)\s+.*", line)
            if m and m.group(3) in promote:
                _, elem_ty = ptr_types[m.group(2)]
                ac_elem_map[m.group(1)] = get_priv_ptr(elem_ty)

        for _, (ptr_ty, _) in promote.items():
            _, arr_ty = ptr_types[ptr_ty]
            get_priv_ptr(arr_ty)

        out_lines: list[str] = []
        inserted = False
        unrolled_count = 0
        for line in lines:
            if not inserted and "= OpFunction " in line:
                for elem_ty, pname in needed_priv_ptrs.items():
                    out_lines.append(f"{pname} = OpTypePointer Private {elem_ty}")
                for var, (ptr_ty, init_val) in promote.items():
                    _, arr_ty = ptr_types[ptr_ty]
                    out_lines.append(f"{var} = OpVariable {get_priv_ptr(arr_ty)} Private {init_val}")
                inserted = True

            m = re.match(r"\s*(%\S+)\s*=\s*OpVariable\s+(%\S+)\s+Function$", line)
            if m and m.group(1) in promote:
                continue

            m = re.match(r"\s*OpStore\s+(%\S+)\s+(%\S+)", line)
            if m and m.group(1) in promote:
                continue

            m = re.match(r"(\s*)(%\S+)(\s*=\s*OpAccessChain\s+)(%\S+)(\s+%\S+\s+.*)", line)
            if m and m.group(2) in ac_elem_map:
                line = f"{m.group(1)}{m.group(2)}{m.group(3)}{ac_elem_map[m.group(2)]}{m.group(5)}"

            new_line, n = re.subn(r"(OpLoopMerge\s+%\S+\s+%\S+\s+)None\b", r"\1Unroll", line)
            if n:
                unrolled_count += n
                line = new_line

            out_lines.append(line)

        text = "\n".join(out_lines) + "\n"
        priv_vars = list(promote.keys())
        text, ep_hits = re.subn(
            r"^(\s*OpEntryPoint\s+GLCompute\s+.*)$",
            lambda m: m.group(1) + " " + " ".join(priv_vars),
            text,
            count=1,
            flags=re.M,
        )
        if ep_hits != 1:
            raise RuntimeError(f"Expected 1 OpEntryPoint GLCompute line, found {ep_hits}")

        asm_out.write_text(text, encoding="utf-8")

        subprocess.run(
            ["spirv-as", "--target-env", "vulkan1.3", str(asm_out), "-o", str(spv_mid)],
            check=True,
        )
        subprocess.run(
            [
                "spirv-opt",
                "--target-env=vulkan1.3",
                "--loop-unroll",
                "-O",
                str(spv_mid),
                "-o",
                str(spv_out),
            ],
            check=True,
        )
        val_proc = subprocess.run(
            ["spirv-val", "--target-env", "vulkan1.3", str(spv_out)],
            capture_output=True,
            text=True,
        )
        if val_proc.returncode != 0:
            raise RuntimeError(
                f"spirv-val failed for {spv_path.name}:\n{val_proc.stdout}{val_proc.stderr}"
            )

        # Atomic replace inside the target directory.
        tmp_dest = spv_path.with_suffix(".spv.tmp")
        tmp_dest.write_bytes(spv_out.read_bytes())
        tmp_dest.replace(spv_path)
        return (
            f"optimized (promoted={len(promote)}, unrolled={unrolled_count}, "
            f"bytes={spv_path.stat().st_size})"
        )


def main() -> int:
    default_dir = pathlib.Path(__file__).resolve().parent.parent / "third_party" / "bbgpu_src" / "fsr4_shaders"
    target_dir = pathlib.Path(sys.argv[1]) if len(sys.argv) > 1 else default_dir
    if not target_dir.is_dir():
        print(f"ERROR: directory not found: {target_dir}", file=sys.stderr)
        return 1

    files = sorted(target_dir.glob("fsr4_model_v07_i8_*_pass11.spv"))
    if not files:
        print(f"ERROR: no fsr4_model_v07_i8_*_pass11.spv files found in {target_dir}", file=sys.stderr)
        return 1

    for spv in files:
        status = optimize_spv(spv)
        print(f"{spv.name}: {status}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
