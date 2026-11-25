/*
 * a7r3_craw_recorder.h — Freestanding C11 In-Camera cRAW Recorder & Tab 7 Menu API
 * Target: Sony α7R III (ILCE-7RM3 v3.10) LIRO SMP Kernel & Host HIL Simulator
 * License: MIT License (100% Clean-Room, zero hosted libc or Sony binary dependencies)
 */

#ifndef A7R3_CRAW_RECORDER_H
#define A7R3_CRAW_RECORDER_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "a7r3_craw_protocol.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Status codes returned by recorder & menu operations */
typedef enum A7R3Status {
    A7R3_OK                 =  0,
    A7R3_ERR_INVALID_ARG    = -1,
    A7R3_ERR_BAD_STATE      = -2,
    A7R3_ERR_NO_MEM         = -3,
    A7R3_ERR_ALIGNMENT      = -4,
    A7R3_ERR_IO_OPEN        = -5,
    A7R3_ERR_IO_WRITE       = -6,
    A7R3_ERR_HW_START       = -7
} A7R3Status;

/* Per-clip camera exposure & calibration metadata captured at REC start */
typedef struct A7R3ClipCameraMeta {
    uint32_t iso;               /* e.g. 800 */
    uint32_t shutter_den;       /* e.g. 48 (1/48s) */
    uint16_t y_knots_7010[4];   /* Sony tone-curve companding knots (tag 0x7010) */
    uint16_t black_level[4];    /* Optical black RGGB (tag 0x7310, default 512) */
    uint32_t white_level;       /* Saturation clip level (tag 0xC61D, default 16383) */
    int16_t  wb_rggb[4];        /* As-shot RGGB white balance (tag 0x7313, 1024=1.0) */
    bool     record_wav_sync;   /* True to write companion 48 kHz stereo MOVxxxxx.WAV */
} A7R3ClipCameraMeta;

/*
 * Platform Hardware Abstraction Layer (HAL)
 * Bind to real LIRO v3.10 symbols on camera testbeds, or to simulated DMA/SD
 * callbacks inside the macOS/Linux Hardware-in-the-Loop (HIL) testbench.
 */
typedef struct A7R3PlatformOps {
    void *user_ctx;

    /* Allocate 4KB-aligned uncached (:uc) ring buffer from DmmMemPool (0x02B4).
     * Writes CPU-accessible pointer to *out_cpu_ptr and returns 32-bit PA (0 on fail). */
    uint32_t (*alloc_ring_uc)(void *ctx, uint16_t pool_id, uint32_t bytes,
                              uint32_t align, void **out_cpu_ptr);
    void     (*free_ring_uc)(void *ctx, uint32_t phys_addr, void *cpu_ptr, uint32_t bytes);

    /* MMIO register write to CamRdc (0xFC098000 + reg_off) */
    void     (*mmio_write32)(void *ctx, uint32_t mmio_addr, uint32_t value);

    /* DFECore::CamAif (vtable @ 0x64691FD0) & SetTransferRing (0x63CD042B) */
    int      (*camaif_setup_ring)(void *ctx, uint8_t drive_mode, uint32_t ring_pa,
                                  uint32_t frame_bytes, uint32_t ring_frames,
                                  uint16_t outer_repeat);
    void     (*camaif_enable_irq)(void *ctx, uint8_t dfe_irq_num);
    int      (*camaif_start)(void *ctx);
    void     (*camaif_stop)(void *ctx);
    void     (*camaif_mask_irq)(void *ctx, uint8_t dfe_irq_num);

    /* File I/O: FileOpen (0x63914885) & ADMA2 zero-copy FileWriteDirect (0x639149C9) */
    int      (*file_open_write)(void *ctx, const char *path);
    int32_t  (*file_write_direct)(void *ctx, int fd, const void *buf_4k_aligned, uint32_t bytes);
    int32_t  (*file_write_stream)(void *ctx, int fd, const void *buf, uint32_t bytes);
    int32_t  (*file_pwrite_header)(void *ctx, int fd, uint32_t offset,
                                   const void *buf, uint32_t bytes);
    void     (*file_close)(void *ctx, int fd);
} A7R3PlatformOps;

/* Complete freestanding recorder instance (zero heap allocations) */
typedef struct A7R3CrawRecorder {
    A7R3CrawRingCtrl   ctrl;              /* Shared lock-free control & telemetry block */
    A7R3PlatformOps    ops;               /* Bound hardware / simulator callbacks */
    A7R3ClipCameraMeta cam_meta;          /* Current exposure, WB & companding curve */

    uint8_t           *ring_cpu_base;     /* CPU pointer to 64/32-frame RAW ring */
    const uint8_t     *lpcm_cpu_base;     /* CPU pointer to ProISP 48kHz LPCM ring */
    uint32_t           ring_alloc_bytes;  /* Total allocated bytes in Dmm 0x02B4 */

    int                craw_fd;           /* Open file descriptor for MOVxxxxx.CRAW */
    int                wav_fd;            /* Open file descriptor for MOVxxxxx.WAV */
    char               craw_path[256];    /* e.g. "/mnt/sd/PRIVATE/CRAW/MOV00001.CRAW" */
    char               wav_path[256];     /* e.g. "/mnt/sd/PRIVATE/CRAW/MOV00001.WAV" */
    char               media_dir[224];    /* Output directory prefix */

    /* Sector-aligned staging page for the 4096B A7R3CRAW header */
    _Alignas(4096) A7R3CrawHeaderV1 hdr_page;
} A7R3CrawRecorder;

/* ============================================================================
 * 1. Preset Lookup & Initialization
 * ============================================================================ */

const A7R3CrawPresetDesc *a7r3_craw_get_preset(A7R3CrawPresetId preset_id);

void a7r3_craw_default_camera_meta(A7R3ClipCameraMeta *meta);

A7R3Status a7r3_craw_recorder_init(A7R3CrawRecorder *rec,
                                   const A7R3PlatformOps *ops,
                                   const char *media_dir);

/* Attach CODEC A / ProISP 48kHz stereo circular LPCM buffer ([start_param+4/+8]) */
A7R3Status a7r3_craw_attach_lpcm_ring(A7R3CrawRecorder *rec,
                                      uint32_t lpcm_phys_base,
                                      const void *lpcm_cpu_base,
                                      uint32_t lpcm_ring_bytes,
                                      uint32_t initial_write_off);

/* ============================================================================
 * 2. Tab 7 Native Extension Menu Controller API
 * ============================================================================ */

/* Toggle Pure-RAM cRAW mode ON (A7R3_REC_ARMED) or OFF (A7R3_REC_IDLE) */
A7R3Status a7r3_menu_set_enabled(A7R3CrawRecorder *rec, bool enabled);

/* Switch active readout preset (2.6K 24p / 25p / 60p / 3.7K 24p) while not recording */
A7R3Status a7r3_menu_select_preset(A7R3CrawRecorder *rec, A7R3CrawPresetId preset_id);

/* Select 64-frame (249 MiB) or 32-frame (124.5 MiB) ring size */
A7R3Status a7r3_menu_set_ring_frames(A7R3CrawRecorder *rec, uint32_t ring_frames);

/* Format live HUD / Tab 7 status line (e.g. "cRAW 2.6K 16:9 23.98p | REC 00:01 (24f) | DROP:0") */
size_t a7r3_menu_format_osd_status(const A7R3CrawRecorder *rec, char *out_buf, size_t buf_cap);

/* ============================================================================
 * 3. Movie Start / Interrupt / Writer Consumer / Stop State Machine
 * ============================================================================ */

/* Triggered when user presses MOVIE button while state == A7R3_REC_ARMED */
A7R3Status a7r3_craw_on_rec_start(A7R3CrawRecorder *rec, const A7R3ClipCameraMeta *meta);

/* O(1) lock-free producer called in Port 5 DFE_INT (0x0F) frame-complete ISR */
void a7r3_craw_isr_frame_done(A7R3CrawRecorder *rec);

/* O(1) lock-free producer called on AUDIO_ENC_SET_LPCM_WP update */
void a7r3_craw_isr_audio_wp(A7R3CrawRecorder *rec, uint32_t new_lpcm_write_off);

/* Writer thread step: flushes all ready 8-frame (31.125 MiB) batches & LPCM audio.
 * Writes number of video frames flushed in this call to *out_flushed_frames (optional). */
A7R3Status a7r3_craw_writer_step(A7R3CrawRecorder *rec, uint32_t *out_flushed_frames);

/* Triggered when user presses MOVIE button to stop: halts CamAif DMA, drains remaining
 * 1..7 tail frames + LPCM tail, patches A7R3CRAW & WAV headers, and frees Dmm ring. */
A7R3Status a7r3_craw_on_rec_stop(A7R3CrawRecorder *rec);

#ifdef __cplusplus
}
#endif

#endif /* A7R3_CRAW_RECORDER_H */
