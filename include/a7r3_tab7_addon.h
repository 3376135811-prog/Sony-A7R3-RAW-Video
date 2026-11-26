/*
 * a7r3_tab7_addon.h — Clean-Room Linux `im.elf` Consumer Worker & Tab 7 Page 2 Router
 * Target: Sony α7R III (ILCE-7RM3 v3.10) `/tmp_bt` Pure-RAM Extension Module
 * License: MIT License (100% Clean-Room, zero firmware bytes, zero exploit/ptrace code)
 *
 * Bridges the verified Split-OS consumer (`A7R3LinuxConsumer`) to:
 *   1. Native Tab 7 Page 2 (`Route A1` `CmnViewProcessDataMgr` `proc_id 0x7F07..0x7F0A`)
 *   2. Sony `TextSprite::SetString` synthetic UTF-8 resource IDs (`0x7F020001..0x7F020014`)
 *   3. `/dev/mem` (`O_RDWR | O_SYNC = 0x101002`) mapping of `PA 0x047EC040` (`A7R3CrawRingCtrl`)
 *   4. Background `pthread` ADMA2 SD writer worker (strictly decoupled from `viewUnified2.so`
 *      to protect `Appframework` `tid=392`, and designed for NO-`dlclose()` safe teardown!)
 */

#ifndef A7R3_TAB7_ADDON_H
#define A7R3_TAB7_ADDON_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "a7r3_platform_r3_v310.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ============================================================================
 * 1. Native Tab 7 Page 2 `CmnViewProcessDataMgr` Custom `proc_id` Slots
 *    Matches the 4 reserved expansion slots on Page 2 of Route A1 Native Tab 7!
 * ============================================================================ */

#define A7R3_TAB7_PROC_ENABLE         0x7F07U  /* 0=OFF, 1=ON (STBY)                    */
#define A7R3_TAB7_PROC_PRESET         0x7F08U  /* 0=2.6K24p, 1=2.6K25p, 2=2.6K60p, 3=3.7K24p */
#define A7R3_TAB7_PROC_RING_FRAMES    0x7F09U  /* 0=64f, 1=32f, 2=16f                   */
#define A7R3_TAB7_PROC_WAV_SYNC       0x7F0AU  /* 0=OFF, 1=ON (48kHz 16-bit 2ch .WAV)   */
#define A7R3_TAB7_PAGE2_ITEM_COUNT    4U

/* Non-overlapping synthetic `TextSprite::SetString(res_id)` IDs (`0x7F02xxxx`) */
#define A7R3_TAB7_RES_BASE            0x7F020000U
#define A7R3_TAB7_RES_PAGE2_TITLE     0x7F020001U
#define A7R3_TAB7_RES_ITEM_ENABLE     0x7F020002U
#define A7R3_TAB7_RES_ITEM_PRESET     0x7F020003U
#define A7R3_TAB7_RES_ITEM_RING       0x7F020004U
#define A7R3_TAB7_RES_ITEM_WAV        0x7F020005U
#define A7R3_TAB7_RES_OPT_OFF         0x7F020006U
#define A7R3_TAB7_RES_OPT_ON          0x7F020007U
#define A7R3_TAB7_RES_OPT_26K_24P     0x7F020008U
#define A7R3_TAB7_RES_OPT_26K_25P     0x7F020009U
#define A7R3_TAB7_RES_OPT_26K_60P     0x7F02000AU
#define A7R3_TAB7_RES_OPT_37K_24P     0x7F02000BU
#define A7R3_TAB7_RES_OPT_RING_64     0x7F02000CU
#define A7R3_TAB7_RES_OPT_RING_32     0x7F02000DU
#define A7R3_TAB7_RES_OPT_RING_16     0x7F02000EU
#define A7R3_TAB7_RES_GUIDE_ENABLE    0x7F02000FU
#define A7R3_TAB7_RES_GUIDE_PRESET    0x7F020010U
#define A7R3_TAB7_RES_GUIDE_RING      0x7F020011U
#define A7R3_TAB7_RES_GUIDE_WAV       0x7F020012U
#define A7R3_TAB7_RES_OPT_32K_24P     0x7F020013U
#define A7R3_TAB7_RES_OPT_25K_120P    0x7F020014U

/* Structured Route-A1 Native Tab 7 Page 2 row descriptor (`a7r3-ram-extension-menu` compatible) */
typedef struct A7R3Tab7ItemSpec {
    uint32_t proc_id;                 /* 0x7F07..0x7F0A */
    uint32_t item_label_res_id;       /* Left-hand row title resource ID */
    uint32_t guide_res_id;            /* In-Camera Guide popup description ID */
    uint32_t option_count;            /* Number of selectable values (2..6) */
    uint32_t option_res_ids[6];       /* Option label resource IDs for values 0..5 */
} A7R3Tab7ItemSpec;

/* ============================================================================
 * 2. Pure-RAM Host Addon Instance (Zero Heap Allocations)
 * ============================================================================ */

typedef struct A7R3Tab7Addon {
    A7R3LinuxConsumer  consumer;          /* Underlying Split-OS ADMA2 + WAV consumer */
    A7R3CrawRingCtrl  *ctrl;              /* Mapped `O_SYNC` pointer to PA 0x047EC040 */
    A7R3ClipCameraMeta clip_meta;         /* Exposure/WB/WAV-sync settings for next clip */

    /* `/dev/mem` mapping bookkeeping (only populated when mapped from real camera RAM) */
    void              *mapped_page_base;
    uint32_t           mapped_page_bytes;
    void              *mapped_lpcm_base;
    uint32_t           mapped_lpcm_bytes;
    uint32_t           mapped_lpcm_pa;
    int                devmem_fd;

    /* Atomic worker & menu state (never touches `viewUnified2.so` from worker thread!) */
    volatile uint32_t  enabled_ui;        /* 0=OFF, 1=ON (STBY) */
    volatile uint32_t  preset_idx;        /* 0..3 (`A7R3CrawPresetId`) */
    volatile uint32_t  ring_choice_idx;   /* 0->64f, 1->32f, 2->16f */
    volatile uint32_t  wav_sync_enabled;  /* 0=OFF, 1=ON */
    volatile uint32_t  rec_requested;     /* 1 after MOVIE REC press until clip closes */
    volatile uint32_t  worker_stop_flag;  /* 1 to exit background worker cleanly */
    volatile uint32_t  worker_running;    /* 1 while worker thread is alive */

    bool               clip_open;         /* Owned exclusively by worker thread */
    unsigned long      worker_thread_id;  /* `pthread_t` handle for clean join */
} A7R3Tab7Addon;

/* ============================================================================
 * 3. Initialization, Camera `dlsym` / `/dev/mem` Binding & Worker Lifecycle
 * ============================================================================ */

/* Initialize addon with an explicit mapped `A7R3CrawRingCtrl` and `libInfraFsys.so` table */
A7R3Status a7r3_tab7_addon_init(A7R3Tab7Addon *addon,
                                A7R3CrawRingCtrl *mapped_ctrl,
                                const A7R3InfraFsysSymtab *fsys_syms,
                                const void *lpcm_user_va,
                                const char *media_dir);

/* Resolve `libInfraFsys.so` & `libInfraMediaCommon.so` symbols via `dlsym(RTLD_DEFAULT, ...)` */
A7R3Status a7r3_tab7_addon_resolve_camera_fsys(A7R3InfraFsysSymtab *out_syms);

/* Open `/dev/mem` with `O_RDWR | O_SYNC` (`0x101002`), verify `A7R3_CAVE_HEADER_MAGIC` at
 * `PA 0x047EC000`, and bind `PA 0x047EC040` (`A7R3CrawRingCtrl`) on real camera Linux! */
A7R3Status a7r3_tab7_addon_init_camera_ram(A7R3Tab7Addon *addon);

/* Single non-blocking worker iteration (callable directly in tests or from `pthread` loop) */
A7R3Status a7r3_tab7_addon_worker_step(A7R3Tab7Addon *addon, uint32_t *out_flushed_frames);

/* Start / cleanly stop & join background ADMA2 writer `pthread` (NEVER call `dlclose()`!) */
A7R3Status a7r3_tab7_addon_start_worker(A7R3Tab7Addon *addon);
A7R3Status a7r3_tab7_addon_stop_and_join(A7R3Tab7Addon *addon);

/* ============================================================================
 * 4. Native Tab 7 Page 2 (`0x7F07..0x7F0A`) & Hardware Button Event Handlers
 * ============================================================================ */

bool        a7r3_tab7_owns_proc_id(uint32_t proc_id);
int32_t     a7r3_tab7_get_value(const A7R3Tab7Addon *addon, uint32_t proc_id);
int32_t     a7r3_tab7_set_value(A7R3Tab7Addon *addon, uint32_t proc_id, int32_t val);
int32_t     a7r3_tab7_cycle_value(A7R3Tab7Addon *addon, uint32_t proc_id, int32_t step_delta);
int32_t     a7r3_tab7_is_grayout(const A7R3Tab7Addon *addon, uint32_t proc_id);
const char *a7r3_tab7_get_utf8_label(uint32_t synth_res_id);
const A7R3Tab7ItemSpec *a7r3_tab7_get_item_spec(uint32_t row_index);
const A7R3Tab7ItemSpec *a7r3_tab7_find_item_spec(uint32_t proc_id);
const char *a7r3_tab7_get_current_value_label(const A7R3Tab7Addon *addon, uint32_t proc_id);

/* Toggle recording on physical MOVIE REC button press (returns `A7R3_ERR_BAD_STATE` if disabled
 * so stock XAVC S movie recording proceeds untouched when Pure-RAM cRAW is OFF!) */
A7R3Status  a7r3_tab7_on_movie_rec_button(A7R3Tab7Addon *addon, const A7R3ClipCameraMeta *meta);

/* Handle physical `ON/OFF` standby (`INACT`): safely stops clip & notifies `LIRO` to release DMM */
void        a7r3_tab7_on_power_inact(A7R3Tab7Addon *addon);

/* ============================================================================
 * 5. Staged Hardware Bring-Up Self-Test Suite (`docs/09` Section 4: Stage 0..3)
 * ============================================================================ */

typedef struct A7R3BringupStageReport {
    uint32_t stage_executed;     /* 0, 1, or 3 */
    uint32_t fsys_syms_ok;       /* 1 if all required libInfraFsys/Mcmn symbols resolved */
    uint32_t cave_magic_present; /* 1 if PA 0x047EC000 holds "A7R3MOD2", 0 if all-zero free */
    uint32_t cave_is_clean_zero; /* 1 if first 64B of cave are 0x00 (unoccupied RAM) */
    uint32_t active_pool_id;     /* Winning DMM pool ID in Stage 3 */
    uint32_t written_frames;     /* Total frames written in Stage 3 */
    uint32_t dropped_frames;     /* Dropped frames in Stage 3 */
    uint32_t wav_bytes;          /* Recorded WAV bytes in Stage 3 */
    char     sd_drive_root[8];   /* Resolved PrFILE2 drive ("A:".."Z:") */
    char     test_file_path[64]; /* e.g. "B:/TEST4K.BIN" or "B:/MOV00001.CRW" */
} A7R3BringupStageReport;

/* Stage 0: 100% Read-Only Probe (verifies `Fsys` symbols, SD drive `'A:'..'Z:'` & cave header; ZERO writes!) */
A7R3Status a7r3_bringup_stage0_readonly_probe(const A7R3InfraFsysSymtab *fsys_syms,
                                              const void *optional_cave_page_ro,
                                              A7R3BringupStageReport *out_report);

/* Stage 1: Pure Linux 4096B `8.3` `<DRV>/TEST4K.BIN` SD write check (never touches sensor or `LIRO`!) */
A7R3Status a7r3_bringup_stage1_sd_4k_check(A7R3Tab7Addon *addon,
                                           A7R3BringupStageReport *out_report);

/* Stage 3: Bounded short capture (`target_frames`, e.g. 72f = 3s @ 23.98p) + auto-stop & tail drain */
A7R3Status a7r3_bringup_stage3_short_clip(A7R3Tab7Addon *addon,
                                          uint32_t target_frames,
                                          uint32_t timeout_ms,
                                          A7R3BringupStageReport *out_report);

/* ============================================================================
 * 6. Standalone `.so` Process-Local Singleton & One-Line Drop-In C Exports
 *    When `/tmp_bt/craw_arm` is present inside `im.elf`, the ELF `INIT_ARRAY`
 *    constructor auto-initializes `g_a7r3_tab7_singleton` in `/tmp_bt` RAM!
 * ============================================================================ */

#define A7R3_PURE_RAM_GATE_FILE "/tmp_bt/craw_arm"

A7R3Tab7Addon *a7r3_craw_addon_instance(void);
A7R3Status     a7r3_craw_addon_boot_singleton(void);
A7R3Status     a7r3_craw_addon_shutdown_singleton(void);

int32_t        a7r3_craw_addon_tab7_owns(uint32_t proc_id);
int32_t        a7r3_craw_addon_tab7_get(uint32_t proc_id);
int32_t        a7r3_craw_addon_tab7_set(uint32_t proc_id, int32_t val);
int32_t        a7r3_craw_addon_tab7_cycle(uint32_t proc_id, int32_t step_delta);
int32_t        a7r3_craw_addon_tab7_gray(uint32_t proc_id);
const char    *a7r3_craw_addon_tab7_label(uint32_t synth_res_id);
const char    *a7r3_craw_addon_tab7_value_label(uint32_t proc_id);
const A7R3Tab7ItemSpec *a7r3_craw_addon_tab7_item_spec(uint32_t row_index);
A7R3Status     a7r3_craw_addon_on_rec_key(const A7R3ClipCameraMeta *meta);
void           a7r3_craw_addon_on_standby(void);
A7R3Status     a7r3_craw_addon_run_stage0(A7R3BringupStageReport *out_report);
A7R3Status     a7r3_craw_addon_run_stage1(A7R3BringupStageReport *out_report);
A7R3Status     a7r3_craw_addon_run_stage3(uint32_t target_frames,
                                          uint32_t timeout_ms,
                                          A7R3BringupStageReport *out_report);

#ifdef __cplusplus
}
#endif

#endif /* A7R3_TAB7_ADDON_H */
