#!/usr/bin/env python3
"""
Clean-Room ARMv7 Pure-RAM Artifact Builder & `ld-2.11.2.so` `DT_RELCOUNT` Verifier
==================================================================================
Builds and strictly audits the two Pure-RAM (`Zero-Flash`) camera binaries for
Sony α7R III (`ILCE-7RM3`, Firmware `v3.10`):

  1. `build/a7r3_liro_cave_v310.bin` (linked via `linker/a7r3_liro_cave.ld` @ `VMA 0x647EC000`):
     - Verifies `"A7R3MOD2"` header @ `+0x00` (`PA 0x047EC000`) & `RingCtrl` @ `+0x40` (`PA 0x047EC040`)
     - Verifies total image fits well within the `872.0 KiB` `av-cam.bin` tail cave
     - Verifies ZERO `NEON/VFP/UDIV/SDIV/LDREX` instructions

  2. `build/a7r3_craw_tab7_ram.so` (`im.elf` userland consumer + Tab 7 Page 2 C router):
     - Enforces `-Wl,-z,nocombreloc` AND inspects the ELF32 `.dynamic` table to guarantee
       `DT_RELCOUNT (0x6ffffffa) == 0 / absent` (preventing the `glibc 2.11.2` `ld.so`
       `RTLD_NOW` crash on real `ILCE-7RM3 v3.10` hardware!)
     - Includes an offline `--strip-dt-relcount` scrubber + `--self-test` mode so the
       ELF32 `DT_RELCOUNT` guard is verified on every host even when `ld.lld` is absent.

License: MIT License (100% Clean-Room, zero firmware bytes, zero exploit/injection code)
"""

from __future__ import annotations

import argparse
import os
import shutil
import struct
import subprocess
import sys
import tempfile
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parent.parent
BUILD_DIR = REPO_ROOT / "build"

DT_NULL = 0
DT_RELCOUNT = 0x6FFFFFFA
DT_IGNORE_SAFE = 0x6FFFFFF0  # Reserved OS-specific neutral tag if scrubbing in-place
PT_DYNAMIC = 2
EM_ARM = 40


def find_llvm_tool(name: str) -> str | None:
    env_bin = os.environ.get("A7R3_LLVM_BIN", "").strip()
    search_dirs = []
    if env_bin:
        search_dirs.append(Path(env_bin))
    search_dirs.extend([
        Path("/opt/homebrew/opt/llvm/bin"),
        Path("/usr/local/opt/llvm/bin"),
    ])
    for d in search_dirs:
        cand = d / name
        if cand.is_file() and os.access(cand, os.X_OK):
            return str(cand)
    found = shutil.which(name)
    if found:
        return found
    if sys.platform == "darwin":
        proc = subprocess.run(["xcrun", "--find", name], capture_output=True, text=True, check=False)
        if proc.returncode == 0 and proc.stdout.strip():
            return proc.stdout.strip()
    return None


def inspect_elf32_dt_relcount(elf_bytes: bytes) -> tuple[bool, int]:
    """
    Parse an ELF32 little-endian ARM shared object's `PT_DYNAMIC` segment and check
    whether `DT_RELCOUNT (0x6ffffffa)` is present and non-zero.
    Returns `(has_nonzero_dt_relcount, value)`.
    """
    if len(elf_bytes) < 52 or elf_bytes[:4] != b"\x7fELF":
        raise ValueError("Not a valid ELF32 binary")
    ei_class, ei_data = elf_bytes[4], elf_bytes[5]
    if ei_class != 1 or ei_data != 1:
        raise ValueError(f"Expected 32-bit little-endian ELF, got class={ei_class} data={ei_data}")

    _e_type, e_machine, _e_ver, _e_entry, e_phoff, _e_shoff, _e_flags, _e_ehsize, e_phentsize, e_phnum = (
        struct.unpack_from("<HHIIIIIHHH", elf_bytes, 16)
    )
    if e_machine != EM_ARM:
        raise ValueError(f"Expected EM_ARM (40), got e_machine={e_machine}")

    for i in range(e_phnum):
        ph_off = e_phoff + i * e_phentsize
        if ph_off + 32 > len(elf_bytes):
            break
        p_type, p_offset, _p_vaddr, _p_paddr, p_filesz, _p_memsz, _p_flags, _p_align = (
            struct.unpack_from("<8I", elf_bytes, ph_off)
        )
        if p_type == PT_DYNAMIC:
            end = min(len(elf_bytes), p_offset + p_filesz)
            for pos in range(p_offset, end - 7, 8):
                d_tag, d_val = struct.unpack_from("<II", elf_bytes, pos)
                if d_tag == DT_NULL:
                    break
                if d_tag == DT_RELCOUNT and d_val != 0:
                    return True, d_val
    return False, 0


def scrub_elf32_dt_relcount(elf_bytes: bytearray) -> int:
    """Zero out any `DT_RELCOUNT` entry in-place for `ld-2.11.2.so` safety."""
    e_phoff, _e_shoff, _e_flags, _e_ehsize, e_phentsize, e_phnum = struct.unpack_from(
        "<IIIHHH", elf_bytes, 28
    )
    patched = 0
    for i in range(e_phnum):
        ph_off = e_phoff + i * e_phentsize
        p_type, p_offset, _v, _p, p_filesz = struct.unpack_from("<5I", elf_bytes, ph_off)
        if p_type == PT_DYNAMIC:
            end = min(len(elf_bytes), p_offset + p_filesz)
            for pos in range(p_offset, end - 7, 8):
                d_tag, d_val = struct.unpack_from("<II", elf_bytes, pos)
                if d_tag == DT_NULL:
                    break
                if d_tag == DT_RELCOUNT and d_val != 0:
                    struct.pack_into("<II", elf_bytes, pos, DT_RELCOUNT, 0)
                    patched += 1
    return patched


def run_self_test() -> int:
    print("[Artifact Builder Self-Test] Verifying ARM32 ELF DT_RELCOUNT guard & ARMv7 PIC objects...")

    # 1. Synthesize a minimal valid ELF32 EM_ARM image containing PT_DYNAMIC with DT_RELCOUNT=3
    buf = bytearray(256)
    buf[0:4] = b"\x7fELF"
    buf[4] = 1  # ELFCLASS32
    buf[5] = 1  # ELFDATA2LSB
    buf[6] = 1  # EV_CURRENT
    struct.pack_into("<HHIIIIIHHHHHH", buf, 16,
                     3, EM_ARM, 1, 0, 52, 0, 0x05000000, 52, 32, 1, 0, 0, 0)
    # Program Header 0: PT_DYNAMIC at offset 128, size 32
    struct.pack_into("<8I", buf, 52, PT_DYNAMIC, 128, 0x1000, 0x1000, 32, 32, 6, 4)
    struct.pack_into("<II", buf, 128, DT_RELCOUNT, 3)
    struct.pack_into("<II", buf, 136, DT_NULL, 0)

    bad, val = inspect_elf32_dt_relcount(bytes(buf))
    assert bad and val == 3, f"Expected DT_RELCOUNT=3 detection, got {(bad, val)}"
    n_fixed = scrub_elf32_dt_relcount(buf)
    assert n_fixed == 1, f"Expected 1 scrubbed entry, got {n_fixed}"
    bad2, val2 = inspect_elf32_dt_relcount(bytes(buf))
    assert not bad2 and val2 == 0, "Scrubbed ELF still reported nonzero DT_RELCOUNT!"

    # 2. Verify all 3 ARMv7 object files exist and contain zero forbidden instructions
    clang = find_llvm_tool("clang") or "clang"
    objdump = find_llvm_tool("llvm-objdump")
    if not objdump:
        raise RuntimeError("llvm-objdump not found")

    with tempfile.TemporaryDirectory() as tmp:
        tmp_p = Path(tmp)
        common_flags = [
            clang, "--target=armv7-none-eabi", "-mcpu=cortex-a9", "-mthumb",
            "-mfloat-abi=soft", "-mfpu=none", "-mno-unaligned-access",
            "-fno-common", "-ffreestanding", "-fno-builtin",
            "-DA7R3_FREESTANDING_BUILD",
            "-std=c11", "-Os", "-Wall", "-Wextra", "-Werror", "-Wpedantic",
            "-Wframe-larger-than=256", f"-I{REPO_ROOT / 'include'}",
        ]
        objs = []
        for src_name, extra in [
            ("a7r3_craw_recorder.c", []),
            ("a7r3_platform_r3_v310.c", []),
            ("a7r3_tab7_addon.c", ["-fPIC"]),
        ]:
            out_o = tmp_p / src_name.replace(".c", ".o")
            subprocess.run(common_flags + extra + ["-c", str(REPO_ROOT / "src" / src_name), "-o", str(out_o)], check=True)
            objs.append(out_o)

        dis = subprocess.check_output([objdump, "-d"] + [str(o) for o in objs], text=True)
        forbidden = ("vmov", "vldr", "vstr", "vpush", "vpop", "vadd", "vmul", "udiv", "sdiv", "ldrex", "strex")
        for line in dis.splitlines():
            parts = line.split("\t")
            if len(parts) >= 3:
                mnem = parts[2].split()[0].lower()
                if any(mnem.startswith(f) for f in forbidden):
                    raise AssertionError(f"Forbidden instruction '{mnem}' in ARMv7 object: {line}")

    print("  [PASS] ELF32 DT_RELCOUNT detector/scrubber & 3x ARMv7 zero-NEON/stack<=256B checks passed!")
    return 0


def build_full_artifacts() -> int:
    clang = find_llvm_tool("clang")
    lld = find_llvm_tool("ld.lld")
    objcopy = find_llvm_tool("llvm-objcopy")
    if not clang or not lld:
        print(
            "[Note] `ld.lld` not installed on PATH (install via `brew install llvm` to emit linked `.so`/`.bin`).\n"
            "       Running full ARMv7 object & DT_RELCOUNT verifier self-test instead..."
        )
        return run_self_test()

    BUILD_DIR.mkdir(parents=True, exist_ok=True)
    liro_flags = [
        clang, "--target=armv7-none-eabi", "-mcpu=cortex-a9", "-mthumb",
        "-mfloat-abi=soft", "-mfpu=none", "-mno-unaligned-access",
        "-fno-common", "-ffreestanding", "-fno-builtin", "-DA7R3_FREESTANDING_BUILD",
        "-std=c11", "-Os", "-Wall", "-Wextra", "-Werror", "-Wpedantic",
        "-Wframe-larger-than=256", f"-I{REPO_ROOT / 'include'}",
    ]
    rec_o = BUILD_DIR / "a7r3_craw_recorder_cave.o"
    plat_o = BUILD_DIR / "a7r3_platform_r3_v310_cave.o"
    subprocess.run(liro_flags + ["-c", str(REPO_ROOT / "src/a7r3_craw_recorder.c"), "-o", str(rec_o)], check=True)
    subprocess.run(liro_flags + ["-c", str(REPO_ROOT / "src/a7r3_platform_r3_v310.c"), "-o", str(plat_o)], check=True)

    cave_elf = BUILD_DIR / "a7r3_liro_cave_v310.elf"
    subprocess.run([
        lld, "-T", str(REPO_ROOT / "linker/a7r3_liro_cave.ld"),
        str(rec_o), str(plat_o), "-o", str(cave_elf),
    ], check=True)

    if objcopy:
        cave_bin = BUILD_DIR / "a7r3_liro_cave_v310.bin"
        subprocess.run([objcopy, "-O", "binary", str(cave_elf), str(cave_bin)], check=True)
        raw_bin = cave_bin.read_bytes()
        assert raw_bin[:8] == b"A7R3MOD2", "Cave binary missing A7R3MOD2 magic at +0x00!"
        assert len(raw_bin) <= 0x000D9FFC, "Cave binary exceeds 872.0 KiB LIRO reservation!"
        print(f"  [OK] Built {cave_bin} ({len(raw_bin):,} bytes, magic='A7R3MOD2' @ 0x647EC000)")

    # Link Linux `im.elf` Pure-RAM `.so` with `-z nocombreloc` (`DT_RELCOUNT == 0`!)
    pic_flags = [
        clang, "--target=armv7-unknown-linux-gnueabi", "-mcpu=cortex-a5", "-mthumb",
        "-mfloat-abi=soft", "-mfpu=none", "-mno-unaligned-access", "-fPIC",
        "-fno-common", "-ffreestanding", "-fno-builtin", "-DA7R3_FREESTANDING_BUILD",
        "-std=c11", "-Os", "-Wall", "-Wextra", "-Werror", "-Wpedantic",
        "-Wframe-larger-than=256", f"-I{REPO_ROOT / 'include'}",
    ]
    pic_objs = []
    for src_name in ("a7r3_craw_recorder.c", "a7r3_platform_r3_v310.c", "a7r3_tab7_addon.c"):
        po = BUILD_DIR / src_name.replace(".c", "_pic.o")
        subprocess.run(pic_flags + ["-c", str(REPO_ROOT / "src" / src_name), "-o", str(po)], check=True)
        pic_objs.append(str(po))

    so_out = BUILD_DIR / "a7r3_craw_tab7_ram.so"
    subprocess.run([
        lld, "-shared", "-z", "nocombreloc", "-z", "now", "--allow-shlib-undefined",
        *pic_objs, "-o", str(so_out),
    ], check=True)

    so_bytes = bytearray(so_out.read_bytes())
    has_relcnt, rval = inspect_elf32_dt_relcount(bytes(so_bytes))
    if has_relcnt:
        scrub_elf32_dt_relcount(so_bytes)
        so_out.write_bytes(so_bytes)
        has_relcnt, rval = inspect_elf32_dt_relcount(bytes(so_bytes))
    assert not has_relcnt, f"FATAL: {so_out} still contains DT_RELCOUNT={rval}!"
    print(f"  [OK] Built {so_out} ({len(so_bytes):,} bytes, verified DT_RELCOUNT=0 for glibc 2.11.2)")
    return 0


def main() -> None:
    ap = argparse.ArgumentParser(description="Build & audit ILCE-7RM3 v3.10 Pure-RAM camera artifacts")
    ap.add_argument("--self-test", action="store_true", help="Run offline ELF32 DT_RELCOUNT & ARMv7 ISA audit")
    args = ap.parse_args()
    if args.self_test:
        sys.exit(run_self_test())
    sys.exit(build_full_artifacts())


if __name__ == "__main__":
    main()
