# Sony-A7R3-RAW-Video
### Pure-RAM `2.6K 12-bit RAW` Video + `48 kHz WAV` Sync Architecture & Clean-Room SDK for Sony α7R III (`ILCE-7RM3 v3.10`)

**[中文完整文档 -> README.md](README.md)** · **[Disclaimer / 免责声明 -> DISCLAIMER.md](DISCLAIMER.md)**

> [!CAUTION]
> **Verification Boundary & Hardware Risk Notice**: All code in this repository has been verified in **offline host simulations (`Test 1..37`, ASan/UBSan/TSan clean, incl. 27-pool DMM fallback/stitching, `SPY_ONLY` read-only telemetry, hardware `En/Run/FIFO` Fail-Closed DMA quarantine & PAL/NTSC descriptor adaptation), bare-metal ARMv7 ELF/ABI audits, and native QEMU ARMv7 Linux (`armv7l`, GCC 14.2.0)** tests (`stage2_shm_loopback`, `offline_tab7_host`, and `hil_camera_bench --arm-regression`), and **has NOT yet been tested on physical Sony ILCE-7RM3 hardware**. This repository contains **zero** jailbreak exploits, Service Mode bypasses, `ptrace` injectors, or Sony firmware assets. Never perform first-time bring-up on a production camera — read **[DISCLAIMER.md](DISCLAIMER.md)** and **[docs/11](docs/11-R3-3.10-Spare-Unit-Bringup-and-Fuse-Checklist.md)** first.

> **Gen-2 Overview**:
> Following our Phase-1 proof that BIONZ X ("Astra") real-time video scalers (`RCH`/`RCV`) physically lack 10-bit DCE silicon, this standalone Gen-2 repository delivers the **Clean-Room Pure-RAM `2.6K 12-bit cRAW` + `48 kHz WAV` synchronous recording architecture, C11 core & `v3.10` HAL adapters (`include/a7r3_craw_protocol.h`), QEMU ARMv7 verification harness, Virtual Camera Studio, and `100+ fps` batch CinemaDNG SDK**:
> - **Pure-RAM Design & Explicit Unverified Boundaries**: Designed to touch **zero NAND partitions (`/dev/nflasha*`)** and **zero `.text` instructions** (writable `.got`/`vtable` pointers and volatile `/tmp_bt` RAM only). Physical memory ownership for `PA 0x047EC000`, platform `LIRO` loader interface, hardware cache maintenance, sustained DMA throughput, and long-take A/V drift remain to be validated on a **spare `ILCE-7RM3 v3.10` unit** before any daily-driver use.
> - **Desktop Experience & QEMU ARMv7 Loopback Ready Today**: Launch the interactive browser-based Virtual Camera Studio with your own `.ARW` photos, batch-unpack multi-segment clips to `.cinemadng`, or boot Alpine ARMv7 Linux under QEMU on macOS to verify the dual-process Stage 2 protocol loopback and `dlopen` Tab 7 **Page 4** teardown sequence.

---

## How Gen-2 (`Sony-A7R3-RAW-Video`) Differs from Flash Mods & Phase-1 Research

| Dimension | NAND Flash Patching (`av-cam.bin`) | Phase-1 Archive (`v1 Research`) | 🔥 Gen-2 (`Sony-A7R3-RAW-Video`) |
| :--- | :--- | :--- | :--- |
| **Safety & Reversibility** | Flashes `/dev/nflasha3`; collides with `WBI` hibernation (`warm.mode=2`) | Static feasibility notes only | **100% Pure-RAM + Zero-`.text`-Patch** (`.got` & `vtable` only); power-cycle resets |
| **Cross-Core Architecture** | Assumed isolated external RTOS chip | Kernel modules unanalyzed | **Disassembled `/kmod/liro.ko` (`Linux ITRON`) + `875.7 KiB` static `"ORIL"` tail gap** (runtime ownership, `RWX`, `PL310`, and `I-cache` pending spare-unit proof; see [`docs/10`](docs/10-R3-3.10-LIRO-Memory-Ownership-and-Cache-Audit.md)) |
| **SD Write Throughput** | Linux userland (non-NEON Cortex-A5 + slow IPC) bottlenecks far below 98 MB/s | Located `FileWriteDirect` symbol | **Lock-free SPSC (`64` ring / `8` batch)**: `64 % 8 == 0` avoids wrap-split DMA writes; ADMA2 sustained throughput pending spare hardware test |
| **Synchronous Audio** | Silent RAW frames | Unmapped | **Taps `CODEC A` `48 kHz 16-bit 2ch` LPCM (`192 KB/s`) -> `MOV00001.WAV`**, auto-married in `.cinemadng` |
| **Developer SDK** | Scattered disassembly notes | 7 early reports + video-only unpacker | **Clean-Room C11 ABI (`include/a7r3_craw_protocol.h`) + `SPY_ONLY` telemetry + QEMU ARMv7 suite + `100+ fps` WAV+CinemaDNG tool + all 11 audit/RE/fuse reports** |

---

## Five Core Gen-2 Architectural Breakthroughs

1. **`/kmod/liro.ko` Static Analysis & `875.7 KiB` Layout Hypothesis ([Report 07](docs/07-R3-3.10-Linux-LIRO-IPC-Memory-Bridge.md) & [Report 10](docs/10-R3-3.10-LIRO-Memory-Ownership-and-Cache-Audit.md))**:
   - `AV-CAM.BIN` runs inside bound Linux `kernel_thread`s (`kliro_%d`) under `/kmod/liro.ko` (`Linux 3.0.27 SMP`), not on an external chip.
   - `"ORIL"` & `kemco.txt` show a static gap of `875.7 KiB` (`PA 0x047eb104 – 0x048c5ffc`) alongside `kemco.txt` `:uc` pools (`632M@0x18800000:uc`, `14M@0x80000000:uc`, `242M@0x80e00000:uc`). **Exact runtime ownership, page `RWX` permissions, outer `PL310` completion semantics, `I-cache` visibility, and `WBI` overlap remain explicitly marked unverified in [`docs/10`](docs/10-R3-3.10-LIRO-Memory-Ownership-and-Cache-Audit.md).**
2. **Zero-`.text`-Patch & Zero-IRQ Start/Stop Control ([Report 08](docs/08-R3-3.10-Sequence-Movie-and-WAV-Sync-Closure.md) & [09](docs/09-R3-3.10-Target-HAL-ABI-and-Linker-Closure.md))**:
   - Maps `DFECore::CamAif` (`vtable @ VMA 0x64691fd0`: `+0x00 = 0x63cd0371` enables IRQ & sets `[+0x14]=1`; `+0x08 = 0x63cd02af` enables SubDma `CTRL[0]` `En=1`; `+0x04 = 0x63cd031f` stops `CamRdc0`+`SubDma`, clears `En=0`, waits `STATUS[31]` `Run==0`, and masks IRQ; `+0x14 = 0x63cd02cb` `IsEnabled` & `+0x18 = 0x63cd02e9` `IsRunning` provide hardware quiescence verification), polls hardware `AifSubDma::GetCurAddr` (`0x63ccf4ab`) lock-free with zero CPU interrupt hooks, and enforces a read-only `ILCE-7RM3 v3.10` preflight fuse before touching any state.
3. **Zero-Split Lock-Free SPSC Ring & Crash-Resilient `A7R3CRAW` Container ([Report 06](docs/06-R3-3.10-2.6K-cRAW-Pipeline-Blueprint.md) & [08](docs/08-R3-3.10-Sequence-Movie-and-WAV-Sync-Closure.md))**:
   - Each active `2656 × 1536` `encType=2` frame is **`4,079,616 B` (`996 × 4096 B`, `97.81 MB/s` @ `23.98p`, `101.99 MB/s` @ `25p`)**, while the Split-OS hardware path records full 4KB-aligned VSYNC sensor slots of **`4,096,000 B` (`1000 × 4096 B`, `98.21 MB/s` @ `23.98p`, `102.40 MB/s` @ `25p`, plus `0.19 MB/s` WAV)**. With a 32/64-frame ring and 8-frame (`31.25 MiB`) `FileWriteDirect` (`0x639149c8`) batches, `ring_frames % 8 == 0` ensures every write starts on an 8-slot boundary with **zero ring-boundary wrap splits**, while the `4096 B` `A7R3CRAW` header (`frame_bytes`, `raw_lines`, `crop_y_lines`) preserves recoverability even on abrupt power loss.
4. **Frame-Exact `48 kHz 16-bit 2ch .WAV` Audio Tap ([Report 08](docs/08-R3-3.10-Sequence-Movie-and-WAV-Sync-Closure.md))**:
   - `CODEC A` (`0x63679a50`) exposes interleaved stereo `48 kHz` LPCM (`192,000 B/s`) at `[start_param + 0x04]` (`audio_lpcm_start`), flushed alongside video into `MOV00001.WAV` and auto-bundled into `.cinemadng`.
5. **Bonus Silicon Finding — `8-bit 4:2:2` (`Profile 122`) Exists in Hardware**:
   - Auditing `Imola`'s 90-row H.264 table (`VMA 0x63e24ed0`) proves that while 10-bit is absent in silicon and 4K60p exceeds H.264 `Level 5.1` (`249 MP/s`), **`8-bit 4:2:2` (`Profile = 122`) IS natively supported in silicon** (gated in software at `CODEC V`), offering a lightweight companion track alongside `2.6K 24p/60p` and `3.7K` 12-bit cRAW!

---

## Quick Start: Test `100+ fps` CinemaDNG + `48 kHz WAV` Auto-Sync in DaVinci Resolve

Zero external Python packages required (`clang`/`gcc -O3` compiles the native C ARW2 decoder on the fly):

```bash
# 🔥 Interactive Web UI: Launch the 1:1 Sony α7R III Virtual Camera Studio (http://127.0.0.1:8773)
#    (Drag & drop any Sony .ARW photo for live EVF, 64-slot DMA ring X-ray, SD throttle & 1-click CinemaDNG!)
python3 tools/a7r3_virtual_camera_studio.py

# 1A. Build freestanding ARMv7 binaries, host HIL (Tests 1..37), dual-process Stage 2 SHM loopback & offline dlopen host
make all test
./build/hil_camera_bench \
  --donor-arw /path/to/DSC00001.ARW \
  --out-dir ./hil_out --frames 24

# 1B. Boot real 32-bit Alpine ARMv7 Linux (`armv7l`, GCC 14.2) under QEMU and run Stage 2 + dlopen host tests
make qemu-arm-test

# 2. Inspect a clip directory or unpack MOV00001.CRW + .C01..C99 + MOV00001.WAV into CinemaDNG (~100+ fps)
python3 tools/a7r3_26k_craw_unpacker.py inspect --input ./hil_out
python3 tools/a7r3_26k_craw_unpacker.py unpack \
  --input ./hil_out/MOV00001.CRW \
  --output-dir ./MOV00001.cinemadng
python3 tools/a7r3_26k_craw_unpacker.py batch --input ./hil_out --output-root ./cinemadng_out
```

Drag the **`MOV00001.cinemadng` folder** straight into DaVinci Resolve's Media Pool — Resolve automatically marries the stereo `.wav` track with full Camera RAW controls (`ColorMatrix1/2`, `AsShotNeutral`, `BlackLevel = 512`, `WhiteLevel = 16383`).

---

## Repository Structure

- **[`tools/a7r3_virtual_camera_studio.py`](tools/a7r3_virtual_camera_studio.py), [`tools/studio_ui.html`](tools/studio_ui.html) & [`src/a7r3_studio_bridge.c`](src/a7r3_studio_bridge.c)** — Interactive 1:1 Sony α7R III Virtual Camera Studio with real-time `.ARW` Bayer demosaic EVF, Tab 7 menu, live 64-slot `DDR1` ring-buffer X-ray, virtual SD speed throttle, and 1-click CinemaDNG export.
- **[`src/a7r3_craw_recorder.c`](src/a7r3_craw_recorder.c) & [`include/a7r3_craw_recorder.h`](include/a7r3_craw_recorder.h)** — Freestanding C11 (`-ffreestanding -fno-builtin`, zero libc and zero `libgcc` dependencies) in-camera recorder state machine, HAL (`A7R3PlatformOps`), and Tab 7 menu controller API.
- **[`src/a7r3_platform_r3_v310.c`](src/a7r3_platform_r3_v310.c), [`include/a7r3_platform_r3_v310.h`](include/a7r3_platform_r3_v310.h) & [`linker/a7r3_liro_cave.ld`](linker/a7r3_liro_cave.ld)** — Instruction-verified `ILCE-7RM3 v3.10` Split-OS hardware adapter isolating the `LIRO` kernel producer (`a7r3_liro_producer_tick`, read-only `v3.10` preflight fuse, non-blocking `TMO_POL=0` `DmmAlloc` across all 27 verified `DmmConfig.bin` `:uc` pools `240 -> 32 MiB`, `64->32->16->8f` auto step-down, 8-area scatter-gather multi-pool stitcher, `SPY_ONLY` read-only telemetry mode + 4KB seqlock snapshot at `PA 0x047ED000`, Fail-Closed `QUARANTINED` DMA stop witness, `INACT` standby reset, and post-PL310 L1 `DCIMVAC` + outer cache sync) from the `im.elf` userland consumer (dynamic `'A:'..'Z:'` `Fsys_GetDriveLetter` lookup + strict `8.3` `MOVxxxxx.CRW` zero-copy physical ADMA2 writes + `/tmp` NAND flash guard), page-aligned at `VMA 0x647EC000` (`PA 0x047EC000`, `RingCtrl @ PA 0x047EC040`, `SpySnapshot @ PA 0x047ED000`).
- **[`src/a7r3_tab7_addon.c`](src/a7r3_tab7_addon.c), [`include/a7r3_tab7_addon.h`](include/a7r3_tab7_addon.h), [`tools/build_camera_artifacts.py`](tools/build_camera_artifacts.py) & [`tools/verify_v310_firmware.py`](tools/verify_v310_firmware.py)** — Clean-Room `im.elf` worker, dedicated Tab 7 **Page 4** (`A7R3_TAB7_CRAW_PAGE_INDEX = 4`, `proc_id 0x7F07..0x7F0A` `A7R3Tab7ItemSpec`, preserving existing Pages 1–3 items and `0x7E57..0x7E61` slots for single-`.so` merges), `Stage 0–Stage 3` hardware bring-up self-tests, userland `SPY_ONLY` telemetry exports (`8192 B` `/dev/mem` map), target-pointer-fused `ProcMsgSendYcPin::Execute` (`0x6467B0D8 -> 0x63BFE933`) zero-`.text` hook, standalone deterministic ARMv7 ELF32 linker (`a7r3_liro_cave_v310.bin` 46,841 B / 48 KiB RAM, `a7r3_craw_tab7_ram.so` 73,076 B with 117 exports, `DT_RELCOUNT == 0`, zero `TEXTREL`), and read-only `ILCE-7RM3 v3.10` firmware cross-verifier.
- **[`tests/hil_camera_bench.c`](tests/hil_camera_bench.c), [`tests/stage2_shm_loopback.c`](tests/stage2_shm_loopback.c), [`tests/offline_tab7_host.c`](tests/offline_tab7_host.c), [`tools/run_qemu_arm_tests.py`](tools/run_qemu_arm_tests.py) & [`Makefile`](Makefile)** — Offline + ARMv7 Linux verification suite: Host HIL `Test 1..37`, dual-process shared-memory Stage 2 protocol loopback (7 scenarios incl. stale rejection, bad length, peer exit timeout-to-IDLE, dup-start idempotency, and cache/DMA fault injection), offline `dlopen` Page 4 + `SPY_ONLY` seqlock host with no-`dlclose()` teardown check, and automated **QEMU ARMv7 Linux (`armv7l`, GCC 14.2.0)** runner (incl. `Test 21.2 / 36 / 37`).
- **[`include/a7r3_craw_protocol.h`](include/a7r3_craw_protocol.h)** — Clean-Room C11 hardware addresses, 27 `:uc` `DmmConfig` pool constants, `A7R3CrawHeaderV1` (4096B), `A7R3WavHeader44` (44B), `A7R3FsysDirectArea`, lock-free `A7R3CrawRingCtrl` (128B), and `A7R3SpyTelemetrySnapshot` (4096B) ABI (`_Static_assert` verified).
- **[`tools/a7r3_26k_craw_unpacker.py`](tools/a7r3_26k_craw_unpacker.py)** — Cross-platform C-accelerated `A7R3CRAW` simulator, SD card `inspect` scanner, and resumable `batch` CinemaDNG + WAV unpacker (supports `.C01..C99` spanning & abrupt power-loss WAV salvage, `100+ fps` on Apple Silicon).
- **Gen-2 Architecture Blueprints**: [`docs/06`](docs/06-R3-3.10-2.6K-cRAW-Pipeline-Blueprint.md) (2.6K cRAW & 3D Ring DMA), [`docs/07`](docs/07-R3-3.10-Linux-LIRO-IPC-Memory-Bridge.md) (`LIRO` SMP Kernel & Memory Map), [`docs/08`](docs/08-R3-3.10-Sequence-Movie-and-WAV-Sync-Closure.md) (`Sequence_Movie` `.got`, `CamAif` Vtable & 48kHz WAV Sync), [`docs/09`](docs/09-R3-3.10-Target-HAL-ABI-and-Linker-Closure.md) (Target AAPCS Signatures, `libInfraFsys.so` `/dev/mmca` ADMA2 Direct Write & Linker Closure), [`docs/10`](docs/10-R3-3.10-LIRO-Memory-Ownership-and-Cache-Audit.md) (Static Memory Ownership, Lifecycle, Page Permissions, L1/`PL310`/`I-cache`, 27-Pool DMM Audit & Evidence Ledger), [`docs/11`](docs/11-R3-3.10-Spare-Unit-Bringup-and-Fuse-Checklist.md) (Quantitative Spare-Unit Bring-Up Stages & Hard Fuse Checklist).
- **Phase-1 Silicon Audit Archive**: [`docs/01`](docs/01-R3-3.10-REC-0x36-closure.md) through [`docs/05`](docs/05-R3-3.10-Bonobo-DFE-and-RCCT-10bit-DCE.md) (Full instruction-level proof of BIONZ X 8-bit video scaler limits).

---

## Legal, Safety & Verification Notice

100% Clean-Room documentation and original MIT-licensed code ([LICENSE](LICENSE)) — **zero proprietary Sony firmware binaries, keys, Service Mode bypasses, `ptrace` injectors, or non-MIT third-party code**. Verified offline via Host HIL (`Test 1..37`, ASan/UBSan/TSan) and native QEMU ARMv7 Linux (`armv7l`) tests; **not yet verified on physical `ILCE-7RM3` hardware**. Read **[DISCLAIMER.md](DISCLAIMER.md)** and **[docs/11](docs/11-R3-3.10-Spare-Unit-Bringup-and-Fuse-Checklist.md)** before any real-camera experimentation.
