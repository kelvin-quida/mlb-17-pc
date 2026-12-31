#!/usr/bin/env python3
"""Download AMD FidelityFX SDK v2.4.0 amd_fidelityfx_upscaler_vk.dll and extract
the FSR 4.1.2 Lite (INT8, 12-pass / 8 model passes) SPIR-V shaders and weights.

All offsets, sizes, SHA-256, and SPIR-V transforms match
FireBurn/UniversalScalers-Vulkan (MIT, tools/setup/fsr4.cpp + fsr412_places.inc).
Every unique extracted .spv is validated with `spirv-val --target-env vulkan1.3`.
"""

from __future__ import annotations

import hashlib
import os
import pathlib
import shutil
import struct
import subprocess
import sys
import urllib.request
import zlib

DLL_URL = (
    "https://raw.githubusercontent.com/GPUOpen-LibrariesAndSDKs/FidelityFX-SDK/"
    "v2.4.0/Kits/FidelityFX/signedbin/amd_fidelityfx_upscaler_vk.dll"
)
DLL_SIZE = 36135696
DLL_SHA256 = "4a7e895af6e0b615d40a84d59eb8c2b1054ad91cdd0c739567940270d51bdab7"

# Offsets/sizes from FireBurn/UniversalScalers-Vulkan tools/setup/fsr412_places.inc
LITE_I8_WEIGHTS = {
    "default": (6782352, 27392),
    "ultraperf": (6891968, 27392),
}
LITE_I8_SHADERS = {
    ("default", "1080"): [
        (2509120, 14522), (2507920, 1190), (3617744, 26867), (3551168, 1202),
        (2123040, 1328), (5450432, 31885), (3644976, 1315), (6179856, 9702),
        (3765728, 1210), (4140992, 24529),
    ],
    ("default", "2160"): [
        (4779040, 14526), (1684320, 1192), (6353312, 26869), (4585088, 1204),
        (3450544, 1329), (6712064, 31883), (2438448, 1314), (3154496, 9706),
        (2164912, 1211), (3552592, 24528),
    ],
    ("ultraperf", "1080"): [
        (2509120, 14522), (2507920, 1190), (6152864, 26877), (3551168, 1202),
        (2123040, 1328), (2065936, 31851), (3644976, 1315), (6301824, 9717),
        (3765728, 1210), (5725088, 24642),
    ],
    ("ultraperf", "2160"): [
        (4779040, 14526), (1684320, 1192), (2480912, 26882), (4585088, 1204),
        (3450544, 1329), (5365648, 31849), (2438448, 1314), (5862048, 9723),
        (2164912, 1211), (5482512, 24644),
    ],
}
RCAS_PLACE = (6953696, 5109)
AUTO_EXPOSURE_PLACE = (6974464, 8574)

PRESETS = ["native", "quality", "balanced", "performance", "drs", "ultraperf"]
TIERS = ["1080", "2160"]

# SPIR-V opcodes & constants
OP_ENTRY_POINT = 15
OP_TYPE_FLOAT = 22
OP_TYPE_VECTOR = 23
OP_TYPE_IMAGE = 25
OP_TYPE_SAMPLED_IMAGE = 27
OP_TYPE_POINTER = 32
OP_TYPE_FUNCTION = 33
OP_CONSTANT = 43
OP_FUNCTION = 54
OP_DECORATE = 71
OP_COMPOSITE_CONSTRUCT = 80
OP_COMPOSITE_EXTRACT = 81
OP_IMAGE_SAMPLE_IMPLICIT_LOD = 87
OP_IMAGE_READ = 98
OP_IMAGE_WRITE = 99
OP_FCONVERT = 115
OP_NAME = 5
DEC_BINDING = 33

OPS_WITHOUT_RESULT = {
    0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 14, 15, 16, 17, 19, 20, 21, 22, 23, 24,
    25, 26, 27, 28, 29, 30, 31, 32, 33, 34, 35, 36, 37, 38, 39, 48, 55, 56, 60,
    62, 63, 71, 72, 73, 74, 75, 99, 224, 225, 245, 246, 247, 248, 249, 250,
    252, 253, 254, 255,
}


def make_ins(opcode: int, operands: list[int]) -> list[int]:
    return [((len(operands) + 1) << 16) | opcode] + operands


def parse_spirv(data: bytes) -> tuple[list[int], list[list[int]]]:
    if len(data) < 20 or len(data) % 4 != 0:
        raise ValueError("Invalid SPIR-V byte length")
    words = list(struct.unpack(f"<{len(data) // 4}I", data))
    if words[0] != 0x07230203:
        raise ValueError(f"Bad SPIR-V magic: 0x{words[0]:08x}")
    header = words[:5]
    code: list[list[int]] = []
    i = 5
    n = len(words)
    while i < n:
        length = words[i] >> 16
        if length == 0 or i + length > n:
            raise ValueError("Damaged SPIR-V instruction stream")
        code.append(words[i : i + length])
        i += length
    return header, code


def serialize_spirv(header: list[int], code: list[list[int]]) -> bytes:
    words = list(header)
    for ins in code:
        words.extend(ins)
    return struct.pack(f"<{len(words)}I", *words)


def widen_half_images(header: list[int], code: list[list[int]]) -> tuple[list[int], list[list[int]]]:
    halves: set[int] = set()
    real = 0
    for ins in code:
        if (ins[0] & 0xFFFF) == OP_TYPE_FLOAT and len(ins) == 3:
            if ins[2] == 16:
                halves.add(ins[1])
            elif ins[2] == 32:
                real = ins[1]

    used = any(
        (ins[0] & 0xFFFF) == OP_TYPE_IMAGE and len(ins) >= 9 and ins[2] in halves
        for ins in code
    )
    if not used or not real:
        return header, code

    nxt = header[3]
    added: list[list[int]] = []
    wide: dict[int, int] = {h: real for h in halves}
    vectors: dict[int, int] = {}
    value_types: dict[int, int] = {}
    aliases: dict[int, int] = {}

    for ins in code:
        if (ins[0] & 0xFFFF) == OP_TYPE_VECTOR and ins[2] == real:
            vectors.setdefault(ins[3], ins[1])
    for ins in code:
        if (ins[0] & 0xFFFF) == OP_TYPE_VECTOR and ins[2] in halves:
            if ins[3] not in vectors:
                vectors[ins[3]] = nxt
                added.append(make_ins(OP_TYPE_VECTOR, [nxt, real, ins[3]]))
                nxt += 1
            wide[ins[1]] = vectors[ins[3]]
    for ins in code:
        op = ins[0] & 0xFFFF
        if op not in OPS_WITHOUT_RESULT and len(ins) >= 3 and ins[1] in wide:
            value_types[ins[2]] = ins[1]

    def resolve(id_: int) -> int:
        return aliases.get(id_, id_)

    kept: list[list[int]] = []
    for ins in code:
        op = ins[0] & 0xFFFF
        if op == OP_TYPE_IMAGE and len(ins) >= 9:
            if ins[2] in halves:
                ins[2] = real
        elif op == OP_TYPE_SAMPLED_IMAGE:
            ins[2] = resolve(ins[2])
        elif op == OP_TYPE_POINTER:
            ins[3] = resolve(ins[3])
        else:
            continue
        match = None
        for other in kept:
            if other[0] == ins[0] and other[2:] == ins[2:]:
                match = other
                break
        if match is not None:
            aliases[ins[1]] = match[1]
        else:
            kept.append(ins)

    for ins in code:
        op = ins[0] & 0xFFFF
        if op not in OPS_WITHOUT_RESULT and len(ins) >= 3:
            ins[1] = resolve(ins[1])
        if op in (OP_NAME, OP_DECORATE) and len(ins) >= 3:
            ins[1] = resolve(ins[1])
        if op == OP_TYPE_FUNCTION:
            for k in range(2, len(ins)):
                ins[k] = resolve(ins[k])

    out: list[list[int]] = []
    declared = False
    for ins in code:
        op = ins[0] & 0xFFFF
        if op in (OP_TYPE_IMAGE, OP_TYPE_SAMPLED_IMAGE, OP_TYPE_POINTER) and ins[1] in aliases:
            continue
        if op == OP_FUNCTION and not declared:
            out.extend(added)
            declared = True
        if OP_IMAGE_SAMPLE_IMPLICIT_LOD <= op <= OP_IMAGE_READ and len(ins) >= 4 and ins[1] in wide:
            ty = ins[1]
            result = ins[2]
            value = nxt
            nxt += 1
            ins[1] = wide[ty]
            ins[2] = value
            out.append(ins)
            out.append(make_ins(OP_FCONVERT, [ty, result, value]))
            continue
        if op == OP_IMAGE_WRITE and len(ins) >= 4 and ins[3] in value_types:
            value = nxt
            nxt += 1
            out.append(make_ins(OP_FCONVERT, [wide[value_types[ins[3]]], value, ins[3]]))
            ins[3] = value
        out.append(ins)

    header[3] = nxt
    return header, out


def write_four_components(header: list[int], code: list[list[int]]) -> tuple[list[int], list[list[int]]]:
    if not any((ins[0] & 0xFFFF) == OP_IMAGE_WRITE for ins in code):
        return header, code
    real = next((ins[1] for ins in code if (ins[0] & 0xFFFF) == OP_TYPE_FLOAT and ins[2] == 32), None)
    if real is None:
        return header, code
    three = next(
        (ins[1] for ins in code if (ins[0] & 0xFFFF) == OP_TYPE_VECTOR and ins[2] == real and ins[3] == 3),
        None,
    )
    if three is None:
        return header, code

    nxt = header[3]
    added: list[list[int]] = []
    four = next(
        (ins[1] for ins in code if (ins[0] & 0xFFFF) == OP_TYPE_VECTOR and ins[2] == real and ins[3] == 4),
        None,
    )
    if four is None:
        four = nxt
        nxt += 1
        added.append(make_ins(OP_TYPE_VECTOR, [four, real, 4]))

    one = next(
        (
            ins[2]
            for ins in code
            if (ins[0] & 0xFFFF) == OP_CONSTANT and ins[1] == real and ins[3] == 0x3F800000
        ),
        None,
    )
    if one is None:
        one = nxt
        nxt += 1
        added.append(make_ins(OP_CONSTANT, [real, one, 0x3F800000]))

    types: dict[int, int] = {}
    for ins in code:
        op = ins[0] & 0xFFFF
        if op not in OPS_WITHOUT_RESULT and len(ins) >= 3:
            types[ins[2]] = ins[1]

    out: list[list[int]] = []
    declared = False
    for ins in code:
        op = ins[0] & 0xFFFF
        if op == OP_FUNCTION and not declared:
            out.extend(added)
            declared = True
        if op == OP_IMAGE_WRITE and len(ins) >= 4 and types.get(ins[3]) == three:
            c0, c1, c2, c4 = nxt, nxt + 1, nxt + 2, nxt + 3
            nxt += 4
            out.append(make_ins(OP_COMPOSITE_EXTRACT, [real, c0, ins[3], 0]))
            out.append(make_ins(OP_COMPOSITE_EXTRACT, [real, c1, ins[3], 1]))
            out.append(make_ins(OP_COMPOSITE_EXTRACT, [real, c2, ins[3], 2]))
            out.append(make_ins(OP_COMPOSITE_CONSTRUCT, [four, c4, c0, c1, c2, one]))
            ins[3] = c4
        out.append(ins)

    header[3] = nxt
    return header, out


def rename_entry_point(code: list[list[int]]) -> None:
    for idx, ins in enumerate(code):
        if (ins[0] & 0xFFFF) != OP_ENTRY_POINT or len(ins) < 4:
            continue
        end = 3
        while end < len(ins):
            w = ins[end]
            end += 1
            if not (w & 0xFF) or not (w & 0xFF00) or not (w & 0xFF0000) or not (w & 0xFF000000):
                break
        renamed = [0, ins[1], ins[2], 0x6E69616D, 0] + ins[end:]  # "main\0"
        renamed[0] = (len(renamed) << 16) | OP_ENTRY_POINT
        code[idx] = renamed


def moved_binding(binding: int, kind: str) -> int:
    output = 128 <= binding <= 140
    if kind == "model":
        if binding == 21:
            return 1
        if binding == 141:
            return 2
        if binding == 256:
            return 4
        return binding
    if kind in ("pre", "post"):
        if binding == 17:
            return 6
        if binding == 21:
            return 33
        if binding == 141:
            return 32
        if output:
            return binding - 128 + 21
        if binding in (256, 257):
            return 43
        if binding == 320:
            return 35
        return binding
    if kind == "exposure":
        if output:
            return binding - 128 + 21
        if binding == 256:
            return 43
        return binding
    if kind == "rcas":
        if binding == 17:
            return 6
        if binding == 11:
            return 32
        if binding == 0:
            return 43
        return binding
    raise ValueError(f"Unknown kind: {kind}")


def transform_shader(dll_bytes: bytes, offset: int, size: int, kind: str) -> bytes:
    chunk = dll_bytes[offset : offset + size]
    if len(chunk) != size:
        raise ValueError(f"Out-of-bounds slice: offset={offset} size={size}")
    if len(chunk) >= 8 and chunk[:4] == b"FXZF":
        expected_len = struct.unpack_from("<I", chunk, 4)[0]
        chunk = zlib.decompress(chunk[8:])
        if len(chunk) != expected_len:
            raise ValueError(f"FXZF size mismatch: got {len(chunk)}, expected {expected_len}")

    header, code = parse_spirv(chunk)
    header, code = widen_half_images(header, code)
    header, code = write_four_components(header, code)
    rename_entry_point(code)
    for ins in code:
        op = ins[0] & 0xFFFF
        if op == OP_DECORATE and len(ins) == 4 and ins[2] == DEC_BINDING:
            ins[3] = moved_binding(ins[3], kind)
        # Recurrent state image: Rgba32f (1) -> Rgba8 (4) for pre/post
        if kind in ("pre", "post") and op == OP_TYPE_IMAGE and len(ins) >= 9 and ins[7] == 2 and ins[8] == 1:
            ins[8] = 4
    return serialize_spirv(header, code)


def store_shared(paths: list[pathlib.Path], data: bytes) -> None:
    first = paths[0]
    first.write_bytes(data)
    for p in paths[1:]:
        if p.exists():
            p.unlink()
        try:
            os.link(first, p)
        except OSError:
            shutil.copy2(first, p)


def main() -> int:
    repo_root = pathlib.Path(__file__).resolve().parent.parent
    out_dir = (
        pathlib.Path(sys.argv[1])
        if len(sys.argv) > 1
        else repo_root / "third_party" / "bbgpu_src" / "fsr4_lite_shaders"
    )
    cache_dir = pathlib.Path(os.environ.get("TEMP", str(repo_root / "build"))) / "fsr412_cache"
    cache_dir.mkdir(parents=True, exist_ok=True)
    dll_path = cache_dir / "amd_fidelityfx_upscaler_vk.dll"

    if not dll_path.is_file() or dll_path.stat().st_size != DLL_SIZE:
        print(f"Downloading {DLL_URL} ...")
        req = urllib.request.Request(DLL_URL, headers={"User-Agent": "mlb17-pc-build"})
        with urllib.request.urlopen(req, timeout=120) as resp:
            data = resp.read()
        dll_path.write_bytes(data)
    else:
        data = dll_path.read_bytes()

    if len(data) != DLL_SIZE:
        print(f"ERROR: size mismatch: got {len(data)}, expected {DLL_SIZE}", file=sys.stderr)
        return 1
    digest = hashlib.sha256(data).hexdigest()
    if digest != DLL_SHA256:
        print(f"ERROR: SHA-256 mismatch: got {digest}, expected {DLL_SHA256}", file=sys.stderr)
        return 1
    print(f"Verified amd_fidelityfx_upscaler_vk.dll ({len(data)} bytes, SHA-256 OK)")

    out_dir.mkdir(parents=True, exist_ok=True)

    # Group identical shader blobs so we transform & validate each unique blob once.
    jobs: dict[tuple[int, int, str], list[pathlib.Path]] = {}
    weight_jobs: dict[tuple[int, int], list[pathlib.Path]] = {}

    for preset in PRESETS:
        key = "ultraperf" if preset == "ultraperf" else "default"
        prefix = f"fsr4_model_412_lite_i8_{preset}_"
        weight_jobs.setdefault(LITE_I8_WEIGHTS[key], []).append(out_dir / f"{prefix}initializers.bin")
        for tier in TIERS:
            places = LITE_I8_SHADERS[(key, tier)]
            for idx, (off, sz) in enumerate(places):
                if idx == 0:
                    kind, name = "pre", "pre"
                elif idx == len(places) - 1:
                    kind, name = "post", "post"
                else:
                    kind, name = "model", f"pass{idx}"
                jobs.setdefault((off, sz, kind), []).append(out_dir / f"{prefix}{tier}_{name}.spv")

    jobs.setdefault((*RCAS_PLACE, "rcas"), []).append(out_dir / "rcas_412.spv")
    jobs.setdefault((*AUTO_EXPOSURE_PLACE, "exposure"), []).append(out_dir / "spd_auto_exposure_412.spv")

    for (off, sz), paths in weight_jobs.items():
        wbytes = data[off : off + sz]
        if len(wbytes) != sz:
            raise ValueError(f"Weight slice out of bounds: {off} {sz}")
        store_shared(paths, wbytes)
        print(f"Extracted weights: {paths[0].name} ({len(wbytes)} bytes, {len(paths)} links)")

    spirv_val = shutil.which("spirv-val")
    if not spirv_val:
        raise RuntimeError("spirv-val not found on PATH")

    for (off, sz, kind), paths in sorted(jobs.items()):
        spv_bytes = transform_shader(data, off, sz, kind)
        store_shared(paths, spv_bytes)
        if kind == "post":
            # Eliminate Function-scope constant array spills on AMD proprietary Windows driver.
            from optimize_fsr4_pass11 import optimize_spv
            status = optimize_spv(paths[0])
            print(f"Post spill fix ({paths[0].name}): {status}")
            opt_bytes = paths[0].read_bytes()
            store_shared(paths, opt_bytes)
        proc = subprocess.run(
            [spirv_val, "--target-env", "vulkan1.3", str(paths[0])],
            capture_output=True,
            text=True,
        )
        if proc.returncode != 0:
            print(f"ERROR: spirv-val failed on {paths[0].name}:\n{proc.stdout}{proc.stderr}", file=sys.stderr)
            return 1

    total_files = sum(len(v) for v in jobs.values()) + sum(len(v) for v in weight_jobs.values())
    print(
        f"FSR 4.1.2 Lite extraction complete: {len(jobs)} unique SPIR-V shaders validated, "
        f"{total_files} total files in {out_dir}"
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
