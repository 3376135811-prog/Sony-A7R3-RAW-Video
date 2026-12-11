#!/usr/bin/env python3
"""
inspect_spy_snapshot.py — Offline Decoder & Stage 3 Fuse Evaluator for PA 0x047ED000
Target: Sony α7R III (ILCE-7RM3 v3.10) SPY_ONLY 4096-byte A7R3SpyTelemetrySnapshot
License: MIT License (100% Clean-Room, zero external Python dependencies)

Usage:
  python3 tools/inspect_spy_snapshot.py --input spy_snap_4k.bin
  python3 tools/inspect_spy_snapshot.py --input spy_snap_4k.bin --json
  python3 tools/inspect_spy_snapshot.py --self-test
"""

import argparse
import json
import struct
import sys
from pathlib import Path

SPY_SNAP_MAGIC = 0x53505931
SPY_SNAP_VERSION = 1
SPY_SNAP_BYTES = 4096
DMM_CANDIDATE_COUNT = 27

CAMAIF_VTABLE = 0x64691FD0
CAMAIF_PORT5_ID = 5
REC_STATE_NAMES = {
    0: "IDLE",
    1: "ARMED",
    2: "STARTING",
    3: "RUNNING",
    4: "STOPPING",
    5: "ERROR",
    6: "QUARANTINED",
    7: "SPY_ONLY",
}
PRESET_NAMES = {
    0: "2.6K 16:9 23.98p (2656x1536)",
    1: "2.6K 16:9 25.00p (2656x1536)",
    2: "2.6K Scope 59.94p (2656x1024)",
    3: "3.7K Scope 23.98p (3680x1536)",
    4: "3.2K 16:9 23.98p (3200x1792)",
    5: "2.5K Scope 119.88p (2560x1016)",
    6: "UNSUPPORTED",
}
VALID_SENSOR_GEOMS = {
    (2656, 1542): 4096000,
    (2656, 1022): 2715648,
    (4032, 2277): 9183232,
}
PORT5_DESC_MODES = {
    0x63E02DDC: "0x17 NTSC 2.6K (2656x1542, 23.98/29.97/59.94p)",
    0x63E0569C: "0x18 PAL  2.6K (2656x1542, 25/50p)",
    0x63E07C78: "0x26 HFR  2.6K (2656x1022, 59.94/119.88p)",
    0x63E0C518: "0x00 4K   Full (4032x2277, 23.98/25/29.97p)",
}

HAS_FLAGS = (
    (0, "PREFLIGHT"),
    (1, "CAMAIF"),
    (2, "SUBDMA"),
    (3, "CAMRDC0"),
    (4, "DFECORE"),
    (5, "LPCM"),
    (6, "DFE_INT"),
    (7, "DMM_STATIC"),
    (8, "DMM_PROBE"),
)

RING_TIERS = (
    ("2.6K 32f", 32 * 4096000),
    ("2.6K 16f", 16 * 4096000),
    ("2.6K 8f (emergency)", 8 * 4096000),
    ("3.7K/3.2K 16f", 16 * 9183232),
    ("3.7K/3.2K 8f (emergency)", 8 * 9183232),
)


def parse_snapshot(raw: bytes) -> dict:
    if len(raw) != SPY_SNAP_BYTES:
        raise ValueError(f"Expected exact {SPY_SNAP_BYTES} bytes, got {len(raw)}")

    (
        magic,
        struct_bytes,
        version,
        seq_begin,
        sample_count,
        sample_flags,
        last_err,
        preflight_ok,
        rejected_write_cmds,
        dfe_int_status,
        dfe_int_cpu_en,
        dfe_int_event_en,
        dmm_probe_seq,
        ctrl_state_mirror,
    ) = struct.unpack_from("<6Ii7I", raw, 0x000)

    (
        camaif_this_vma,
        camaif_vptr,
        camaif_port_id,
        camaif_started_flag,
        subdma_this_vma,
        subdma_mmio_base,
        subdma_ch_idx,
        subdma_cur_pa,
        subdma_ch_ctrl,
        subdma_ch_status,
        subdma_start_pa,
        subdma_line_bytes,
        subdma_lines_minus_1,
        subdma_frame_step_bytes,
        subdma_ring_frames_minus_1,
        subdma_outer_repeat_minus_1,
    ) = struct.unpack_from("<16I", raw, 0x040)

    (
        camrdc0_this_vma,
        camrdc0_vptr,
        camrdc0_mmio_base,
        camrdc0_enc_mode,
        camrdc0_curve_ctrl,
        camrdc0_block_cnt_m1,
        camrdc0_size_reg,
        camrdc0_ctrl_mode,
        c0,
        c1,
        c2,
        c3,
    ) = struct.unpack_from("<12I", raw, 0x080)

    (
        dfe_core_inst_vma,
        dfe_mode_row_vma,
        port5_desc_vma,
        sensor_w,
        sensor_h,
        recommended_preset_id,
        hw_slot_bytes,
        lpcm_mgr_vma,
        lpcm_mgr_state,
        lpcm_valid,
        lpcm_phys_base,
        lpcm_ring_bytes,
        lpcm_write_off,
    ) = struct.unpack_from("<3I2H8I", raw, 0x0C0)

    (
        dmm_probed,
        dmm_candidate_count,
        dmm_usable_count,
        dmm_best_pool_id,
        dmm_largest_uc_bytes,
        dmm_total_uc_bytes,
    ) = struct.unpack_from("<6I", raw, 0x100)

    pools = []
    for i in range(DMM_CANDIDATE_COUNT):
        pid, is_uc, alloc_err, static_b, pa, alloc_b = struct.unpack_from(
            "<HHi3I", raw, 0x120 + i * 20
        )
        pools.append(
            {
                "index": i,
                "pool_id": pid,
                "is_uc_valid": bool(is_uc),
                "alloc_err": alloc_err,
                "static_bytes": static_b,
                "phys_addr": pa,
                "alloc_bytes": alloc_b,
            }
        )

    seq_end, tail_magic = struct.unpack_from("<2I", raw, 0xFF8)
    flag_names = [name for bit, name in HAS_FLAGS if (sample_flags & (1 << bit)) != 0]

    return {
        "header": {
            "magic": magic,
            "struct_bytes": struct_bytes,
            "version": version,
            "seq_begin": seq_begin,
            "seq_end": seq_end,
            "tail_magic": tail_magic,
            "sample_count": sample_count,
            "sample_flags": sample_flags,
            "sample_flag_names": flag_names,
            "last_err": last_err,
            "preflight_ok": bool(preflight_ok),
            "rejected_write_cmds": rejected_write_cmds,
            "dmm_probe_seq": dmm_probe_seq,
            "ctrl_state": ctrl_state_mirror,
            "ctrl_state_name": REC_STATE_NAMES.get(ctrl_state_mirror, f"UNKNOWN({ctrl_state_mirror})"),
        },
        "dfe_int": {
            "status_0x20": dfe_int_status,
            "cpu_en_0x24": dfe_int_cpu_en,
            "event_en_0x14": dfe_int_event_en,
        },
        "camaif_subdma": {
            "camaif_this_vma": camaif_this_vma,
            "camaif_vptr": camaif_vptr,
            "camaif_port_id": camaif_port_id,
            "camaif_started_flag": camaif_started_flag,
            "subdma_this_vma": subdma_this_vma,
            "subdma_mmio_base": subdma_mmio_base,
            "subdma_ch_idx": subdma_ch_idx,
            "subdma_cur_pa": subdma_cur_pa,
            "subdma_ch_ctrl": subdma_ch_ctrl,
            "subdma_ch_status": subdma_ch_status,
            "subdma_start_pa": subdma_start_pa,
            "subdma_line_bytes": subdma_line_bytes,
            "subdma_lines_minus_1": subdma_lines_minus_1,
            "subdma_frame_step_bytes": subdma_frame_step_bytes,
            "subdma_ring_frames_minus_1": subdma_ring_frames_minus_1,
            "subdma_outer_repeat_minus_1": subdma_outer_repeat_minus_1,
        },
        "camrdc0": {
            "this_vma": camrdc0_this_vma,
            "vptr": camrdc0_vptr,
            "mmio_base": camrdc0_mmio_base,
            "enc_mode": camrdc0_enc_mode,
            "curve_ctrl": camrdc0_curve_ctrl,
            "block_cnt_m1": camrdc0_block_cnt_m1,
            "size_reg": camrdc0_size_reg,
            "ctrl_mode": camrdc0_ctrl_mode,
            "curve_regs": [c0, c1, c2, c3],
        },
        "dfecore_lpcm": {
            "dfe_core_inst_vma": dfe_core_inst_vma,
            "dfe_mode_row_vma": dfe_mode_row_vma,
            "port5_desc_vma": port5_desc_vma,
            "port5_desc_mode": PORT5_DESC_MODES.get(port5_desc_vma, "UNKNOWN/HOST"),
            "sensor_w": sensor_w,
            "sensor_h": sensor_h,
            "recommended_preset_id": recommended_preset_id,
            "recommended_preset_name": PRESET_NAMES.get(recommended_preset_id, "UNSUPPORTED"),
            "hw_slot_bytes": hw_slot_bytes,
            "lpcm_mgr_vma": lpcm_mgr_vma,
            "lpcm_mgr_state": lpcm_mgr_state,
            "lpcm_valid": bool(lpcm_valid),
            "lpcm_phys_base": lpcm_phys_base,
            "lpcm_ring_bytes": lpcm_ring_bytes,
            "lpcm_write_off": lpcm_write_off,
        },
        "dmm": {
            "probed": bool(dmm_probed),
            "candidate_count": dmm_candidate_count,
            "usable_count": dmm_usable_count,
            "best_pool_id": dmm_best_pool_id,
            "largest_uc_bytes": dmm_largest_uc_bytes,
            "total_uc_bytes": dmm_total_uc_bytes,
            "pools": pools,
        },
    }


def evaluate_stage3_fuses(snap: dict) -> dict:
    """Evaluate docs/11 Stage 3 hard fuse gates against a parsed 4KB SPY_ONLY snapshot."""
    fuses = []
    warnings = []
    hdr = snap["header"]
    aif = snap["camaif_subdma"]
    dl = snap["dfecore_lpcm"]
    dmm = snap["dmm"]

    if hdr["magic"] != SPY_SNAP_MAGIC or hdr["tail_magic"] != SPY_SNAP_MAGIC:
        fuses.append(
            f"FUSE_BAD_MAGIC: magic=0x{hdr['magic']:08X} tail=0x{hdr['tail_magic']:08X}"
        )
    if hdr["struct_bytes"] != SPY_SNAP_BYTES or hdr["version"] != SPY_SNAP_VERSION:
        fuses.append(
            f"FUSE_BAD_ABI: struct_bytes={hdr['struct_bytes']} version={hdr['version']}"
        )
    if (
        hdr["seq_begin"] == 0
        or (hdr["seq_begin"] & 1) != 0
        or hdr["seq_begin"] != hdr["seq_end"]
    ):
        fuses.append(
            f"FUSE_TORN_SEQLOCK: seq_begin={hdr['seq_begin']} seq_end={hdr['seq_end']}"
        )
    if not hdr["preflight_ok"] or hdr["last_err"] != 0:
        fuses.append(
            f"FUSE_PREFLIGHT_FAIL: preflight_ok={hdr['preflight_ok']} last_err={hdr['last_err']}"
        )
    if hdr["ctrl_state"] != 7:
        warnings.append(f"WARN_NOT_SPY_STATE: ctrl_state={hdr['ctrl_state_name']}")

    if aif["camaif_vptr"] != 0 and (
        aif["camaif_vptr"] != CAMAIF_VTABLE or aif["camaif_port_id"] != CAMAIF_PORT5_ID
    ):
        fuses.append(
            f"FUSE_CAMAIF_MISMATCH: vptr=0x{aif['camaif_vptr']:08X} port={aif['camaif_port_id']}"
        )

    if (hdr["sample_flags"] & (1 << 4)) != 0:
        geom = (dl["sensor_w"], dl["sensor_h"])
        rec_p = dl["recommended_preset_id"]
        desc_vma = dl["port5_desc_vma"]
        geom_presets = {
            (2656, 1542): {0, 1, 2},
            (2656, 1022): {5},
            (4032, 2277): {3, 4},
        }
        desc_rules = {
            0x63E02DDC: ((2656, 1542), {0, 2}, "FUSE_PAL_NTSC_PRESET_MISMATCH"),
            0x63E0569C: ((2656, 1542), {1}, "FUSE_PAL_NTSC_PRESET_MISMATCH"),
            0x63E07C78: ((2656, 1022), {5}, "FUSE_DESC_PRESET_MISMATCH"),
            0x63E0C518: ((4032, 2277), {3, 4}, "FUSE_DESC_PRESET_MISMATCH"),
        }
        if geom not in VALID_SENSOR_GEOMS or rec_p >= 6:
            fuses.append(
                f"FUSE_UNSUPPORTED_SENSOR_GEOM: {geom[0]}x{geom[1]} preset={rec_p}"
            )
        elif dl["hw_slot_bytes"] != VALID_SENSOR_GEOMS[geom]:
            fuses.append(
                f"FUSE_HW_SLOT_MISMATCH: got={dl['hw_slot_bytes']} expected={VALID_SENSOR_GEOMS[geom]}"
            )
        elif rec_p not in geom_presets[geom]:
            fuses.append(
                f"FUSE_GEOM_PRESET_MISMATCH: {geom[0]}x{geom[1]} preset={rec_p}"
            )
        elif desc_vma in desc_rules:
            exp_geom, allowed_presets, fuse_code = desc_rules[desc_vma]
            if geom != exp_geom or rec_p not in allowed_presets:
                fuses.append(
                    f"{fuse_code}: desc=0x{desc_vma:08X} ({dl['port5_desc_mode']}) geom={geom[0]}x{geom[1]} preset={rec_p}"
                )
        elif desc_vma != 0:
            warnings.append(
                f"WARN_UNKNOWN_PORT5_DESC: desc=0x{desc_vma:08X} geom={geom[0]}x{geom[1]} preset={rec_p}"
            )
    else:
        fuses.append(
            f"FUSE_MISSING_DFECORE_SAMPLE: sensor geometry not sampled (sample_flags=0x{hdr['sample_flags']:03X})"
        )

    if dl["lpcm_valid"]:
        pa = dl["lpcm_phys_base"]
        valid_pa = (0x00100000 <= pa < 0x40000000) or (0x80000000 <= pa < 0x90000000)
        if not valid_pa or dl["lpcm_ring_bytes"] == 0 or dl["lpcm_write_off"] >= dl["lpcm_ring_bytes"]:
            fuses.append(
                f"FUSE_BAD_LPCM_RING: pa=0x{pa:08X} size={dl['lpcm_ring_bytes']} wp={dl['lpcm_write_off']}"
            )

    feasible_tiers = []
    if dmm["probed"]:
        if dmm["usable_count"] == 0 or dmm["largest_uc_bytes"] < 8 * 4096000:
            fuses.append(
                f"FUSE_INSUFFICIENT_UC_DMM: usable={dmm['usable_count']} largest={dmm['largest_uc_bytes']}"
            )
        for label, req in RING_TIERS:
            if dmm["largest_uc_bytes"] >= req:
                feasible_tiers.append(label)
    else:
        warnings.append("DMM live probe not yet run (send A7R3_CMD_SPY_PROBE_DMM=8)")

    return {
        "verdict": "PASS" if not fuses else "FUSE_ABORT",
        "fuses": fuses,
        "warnings": warnings,
        "feasible_contiguous_tiers": feasible_tiers,
    }


def format_report(snap: dict, eval_res: dict) -> str:
    hdr = snap["header"]
    aif = snap["camaif_subdma"]
    rdc = snap["camrdc0"]
    dl = snap["dfecore_lpcm"]
    dmm = snap["dmm"]
    di = snap["dfe_int"]

    lines = [
        "=== Sony A7R3 (v3.10) SPY_ONLY Telemetry Snapshot (PA 0x047ED000) ===",
        f"Verdict   : {eval_res['verdict']}",
        f"Seqlock   : seq_begin={hdr['seq_begin']} seq_end={hdr['seq_end']} samples={hdr['sample_count']} state={hdr['ctrl_state_name']}",
        f"Preflight : ok={hdr['preflight_ok']} last_err={hdr['last_err']} rejected_writes={hdr['rejected_write_cmds']}",
        f"Flags     : 0x{hdr['sample_flags']:03X} ({', '.join(hdr['sample_flag_names']) or 'NONE'})",
        f"DFE_INT   : status=0x{di['status_0x20']:08X} cpu_en=0x{di['cpu_en_0x24']:08X} event_en=0x{di['event_en_0x14']:08X}",
        f"CamAif    : this=0x{aif['camaif_this_vma']:08X} vptr=0x{aif['camaif_vptr']:08X} port={aif['camaif_port_id']} started={aif['camaif_started_flag']}",
        f"AifSubDma : mmio=0x{aif['subdma_mmio_base']:08X} ch={aif['subdma_ch_idx']} cur_pa=0x{aif['subdma_cur_pa']:08X} start_pa=0x{aif['subdma_start_pa']:08X} line={aif['subdma_line_bytes']} lines_m1={aif['subdma_lines_minus_1']}",
        f"CamRdc0   : mmio=0x{rdc['mmio_base']:08X} enc_mode={rdc['enc_mode']} size_reg=0x{rdc['size_reg']:08X} blk_cnt_m1={rdc['block_cnt_m1']} curve0=0x{rdc['curve_regs'][0]:08X}",
        f"DFECore   : sensor={dl['sensor_w']}x{dl['sensor_h']} slot={dl['hw_slot_bytes']} B desc=0x{dl['port5_desc_vma']:08X} ({dl['port5_desc_mode']}) -> preset={dl['recommended_preset_id']} ({dl['recommended_preset_name']})",
        f"WriteLpcm : valid={dl['lpcm_valid']} mgr_st={dl['lpcm_mgr_state']} pa=0x{dl['lpcm_phys_base']:08X} size={dl['lpcm_ring_bytes']} wp={dl['lpcm_write_off']}",
        f"DMM Pools : probed={dmm['probed']} (seq={hdr['dmm_probe_seq']}) usable={dmm['usable_count']}/{dmm['candidate_count']} best=0x{dmm['best_pool_id']:04X} largest={dmm['largest_uc_bytes'] / (1024*1024):.2f} MiB total={dmm['total_uc_bytes'] / (1024*1024):.2f} MiB",
    ]
    if eval_res["feasible_contiguous_tiers"]:
        lines.append(f"Ring Tiers: {', '.join(eval_res['feasible_contiguous_tiers'])}")
    usable_pools = [p for p in dmm["pools"] if p["is_uc_valid"]]
    if usable_pools:
        lines.append("Usable :uc Pools:")
        for p in usable_pools:
            lines.append(
                f"  - 0x{p['pool_id']:04X}: pa=0x{p['phys_addr']:08X} alloc={p['alloc_bytes'] / (1024*1024):.2f} MiB (static={p['static_bytes'] / (1024*1024):.2f} MiB)"
            )
    for w in eval_res["warnings"]:
        lines.append(f"  [WARN] {w}")
    for f in eval_res["fuses"]:
        lines.append(f"  [FUSE] {f}")
    return "\n".join(lines)


def _build_synthetic_snapshot(
    *,
    seq_begin: int = 10,
    seq_end: int = 10,
    preflight_ok: int = 1,
    last_err: int = 0,
    sensor_w: int = 2656,
    sensor_h: int = 1542,
    port5_desc_vma: int = 0x63E02DDC,
    rec_preset: int = 0,
    hw_slot: int = 4096000,
    lpcm_valid: int = 1,
    lpcm_pa: int = 0x81200000,
    dmm_probed: int = 1,
    dmm_usable: int = 2,
    dmm_largest: int = 0x09600000,
) -> bytes:
    buf = bytearray(SPY_SNAP_BYTES)
    flags = 0x1FF if dmm_probed else 0x0FF
    struct.pack_into(
        "<6Ii7I",
        buf,
        0x000,
        SPY_SNAP_MAGIC,
        SPY_SNAP_BYTES,
        SPY_SNAP_VERSION,
        seq_begin,
        42,
        flags,
        last_err,
        preflight_ok,
        0,
        0x8000,
        0x8000,
        0x8080,
        1 if dmm_probed else 0,
        7,
    )
    struct.pack_into(
        "<16I",
        buf,
        0x040,
        0x641FDC3C,
        CAMAIF_VTABLE,
        CAMAIF_PORT5_ID,
        1,
        0x641FDD20,
        0xFC0A9000,
        0,
        0x1A001000,
        1,
        0,
        0x1A000000,
        2656,
        1541,
        0,
        31,
        0xFFFF,
    )
    struct.pack_into(
        "<12I",
        buf,
        0x080,
        0x641FDC90,
        0x64692378,
        0xFC0A8000,
        2,
        1,
        127487,
        (165 << 16) | 1535,
        1,
        0x0C8007D0,
        0,
        0,
        0,
    )
    struct.pack_into(
        "<3I2H8I",
        buf,
        0x0C0,
        0x641FD4C4,
        0x63E02D00,
        port5_desc_vma,
        sensor_w,
        sensor_h,
        rec_preset,
        hw_slot,
        0x641A3514,
        3 if lpcm_valid else 0,
        lpcm_valid,
        lpcm_pa if lpcm_valid else 0,
        65536 if lpcm_valid else 0,
        4096 if lpcm_valid else 0,
    )
    struct.pack_into(
        "<6I",
        buf,
        0x100,
        dmm_probed,
        DMM_CANDIDATE_COUNT,
        dmm_usable,
        0x0372 if dmm_usable else 0,
        dmm_largest,
        dmm_largest,
    )
    if dmm_probed and dmm_usable:
        struct.pack_into("<HHi3I", buf, 0x120 + 5 * 20, 0x0372, 1, 0, 0x09600000, 0x80E00000, dmm_largest)
    struct.pack_into("<2I", buf, 0xFF8, seq_end, SPY_SNAP_MAGIC)
    return bytes(buf)


def run_self_test() -> int:
    # 1. Valid 2.6K movie snapshot (150 MiB usable -> supports 2.6K 32f + 3.7K 16f)
    ok_26k = parse_snapshot(_build_synthetic_snapshot())
    ev_26k = evaluate_stage3_fuses(ok_26k)
    assert ev_26k["verdict"] == "PASS", ev_26k
    assert "2.6K 32f" in ev_26k["feasible_contiguous_tiers"]
    assert "3.7K/3.2K 16f" in ev_26k["feasible_contiguous_tiers"]

    # 1B. Valid 2.6K PAL snapshot (same 2656x1542, distinguished by port5_desc_vma=0x63E0569C -> preset 1)
    ok_pal = parse_snapshot(
        _build_synthetic_snapshot(port5_desc_vma=0x63E0569C, rec_preset=1)
    )
    assert evaluate_stage3_fuses(ok_pal)["verdict"] == "PASS"
    assert "0x18 PAL" in ok_pal["dfecore_lpcm"]["port5_desc_mode"]

    # 2. Valid S&Q 120p silent snapshot (2656x1022, lpcm_valid=0)
    ok_sq = parse_snapshot(
        _build_synthetic_snapshot(
            sensor_w=2656,
            sensor_h=1022,
            port5_desc_vma=0x63E07C78,
            rec_preset=5,
            hw_slot=2715648,
            lpcm_valid=0,
        )
    )
    assert evaluate_stage3_fuses(ok_sq)["verdict"] == "PASS"

    # 3. Torn seqlock -> FUSE_ABORT
    torn = parse_snapshot(_build_synthetic_snapshot(seq_begin=11, seq_end=10))
    ev_torn = evaluate_stage3_fuses(torn)
    assert ev_torn["verdict"] == "FUSE_ABORT" and any("FUSE_TORN_SEQLOCK" in f for f in ev_torn["fuses"])

    # 4. Unsupported sensor geometry -> FUSE_ABORT
    bad_geom = parse_snapshot(
        _build_synthetic_snapshot(sensor_w=1920, sensor_h=1080, rec_preset=6, hw_slot=2076672)
    )
    ev_geom = evaluate_stage3_fuses(bad_geom)
    assert ev_geom["verdict"] == "FUSE_ABORT" and any("FUSE_UNSUPPORTED_SENSOR_GEOM" in f for f in ev_geom["fuses"])

    # 5. Insufficient DMM (< 31.25 MiB) -> FUSE_ABORT
    low_dmm = parse_snapshot(_build_synthetic_snapshot(dmm_usable=1, dmm_largest=12 * 1024 * 1024))
    ev_dmm = evaluate_stage3_fuses(low_dmm)
    assert ev_dmm["verdict"] == "FUSE_ABORT" and any("FUSE_INSUFFICIENT_UC_DMM" in f for f in ev_dmm["fuses"])

    # 6. Preflight failure -> FUSE_ABORT
    bad_pf = parse_snapshot(_build_synthetic_snapshot(preflight_ok=0, last_err=-10))
    ev_pf = evaluate_stage3_fuses(bad_pf)
    assert ev_pf["verdict"] == "FUSE_ABORT" and any("FUSE_PREFLIGHT_FAIL" in f for f in ev_pf["fuses"])

    # 7. PAL descriptor (0x63E0569C) paired with NTSC preset 0 -> FUSE_ABORT
    bad_pal = parse_snapshot(
        _build_synthetic_snapshot(port5_desc_vma=0x63E0569C, rec_preset=0)
    )
    ev_bpal = evaluate_stage3_fuses(bad_pal)
    assert ev_bpal["verdict"] == "FUSE_ABORT" and any(
        "FUSE_PAL_NTSC_PRESET_MISMATCH" in f for f in ev_bpal["fuses"]
    )

    # 8. NTSC descriptor (0x63E02DDC) paired with PAL preset 1 -> FUSE_ABORT
    bad_ntsc = parse_snapshot(
        _build_synthetic_snapshot(port5_desc_vma=0x63E02DDC, rec_preset=1)
    )
    ev_bntsc = evaluate_stage3_fuses(bad_ntsc)
    assert ev_bntsc["verdict"] == "FUSE_ABORT" and any(
        "FUSE_PAL_NTSC_PRESET_MISMATCH" in f for f in ev_bntsc["fuses"]
    )

    # 9. Unknown non-zero port5_desc_vma with valid 2656x1542 -> PASS + WARN_UNKNOWN_PORT5_DESC
    unk_desc = parse_snapshot(
        _build_synthetic_snapshot(port5_desc_vma=0x63E09998, rec_preset=0)
    )
    ev_unk = evaluate_stage3_fuses(unk_desc)
    assert ev_unk["verdict"] == "PASS" and any(
        "WARN_UNKNOWN_PORT5_DESC" in w for w in ev_unk["warnings"]
    )

    # 10. Missing DFECore sample flag (bit 4 cleared, zero geom, rec_preset=6) -> FUSE_ABORT
    raw_no_dfe = bytearray(_build_synthetic_snapshot(sensor_w=0, sensor_h=0, rec_preset=6, hw_slot=0))
    struct.pack_into("<I", raw_no_dfe, 0x014, 0x00F)  # clear bit 4 (DFECORE)
    no_dfe = parse_snapshot(bytes(raw_no_dfe))
    ev_nodfe = evaluate_stage3_fuses(no_dfe)
    assert ev_nodfe["verdict"] == "FUSE_ABORT" and any(
        "FUSE_MISSING_DFECORE_SAMPLE" in f for f in ev_nodfe["fuses"]
    )

    print("[SPY Snapshot Inspector] ALL 11 SELF-TEST CASES PASSED!")
    return 0


def main() -> int:
    ap = argparse.ArgumentParser(
        description="Decode PA 0x047ED000 4KB A7R3SpyTelemetrySnapshot and check Stage 3 fuses"
    )
    ap.add_argument("--input", type=Path, help="Path to 4096-byte raw snapshot binary")
    ap.add_argument("--json", action="store_true", help="Emit JSON output")
    ap.add_argument("--self-test", action="store_true", help="Run built-in decoder & fuse tests")
    args = ap.parse_args()

    if args.self_test:
        return run_self_test()
    if not args.input:
        ap.error("--input is required unless --self-test is specified")

    raw = args.input.read_bytes()
    snap = parse_snapshot(raw)
    ev = evaluate_stage3_fuses(snap)
    if args.json:
        print(json.dumps({"snapshot": snap, "evaluation": ev}, indent=2))
    else:
        print(format_report(snap, ev))
    return 0 if ev["verdict"] == "PASS" else 2


if __name__ == "__main__":
    sys.exit(main())
