/*
 * a7r3_platform_r3_v310.c — Instruction-Verified Split-OS Adapter for ILCE-7RM3 v3.10
 *
 * Compiles cleanly for CXD90045 ("Astra") ARMv7 Thumb-2 (`thumbv7-none-eabi
 * -mcpu=cortex-a9 -ffreestanding -fno-builtin`) as well as host 64-bit C11
 * verification tests, with zero external / libgcc symbol dependencies.
 *
 * License: MIT License (100% Clean-Room)
 */

#include "../include/a7r3_platform_r3_v310.h"

/* ============================================================================
 * Resident Cave Sections (Placed deterministically by `linker/a7r3_liro_cave.ld`)
 *   0x647EC000 (PA 0x047EC000): g_a7r3_cave_header      (64 B)
 *   0x647EC040 (PA 0x047EC040): g_a7r3_shared_ring_ctrl (128 B = 2 x 64B cache lines)
 *   0x647ED000 (PA 0x047ED000): g_a7r3_cave_recorder & g_a7r3_cave_ctx (4KB aligned)
 * ============================================================================ */

#if (defined(__GNUC__) || defined(__clang__)) && defined(__ELF__)
#define A7R3_SEC_HEADER    __attribute__((section(".a7r3_header"), used, aligned(64)))
#define A7R3_SEC_RING_CTRL __attribute__((section(".a7r3_ring_ctrl"), used, aligned(64)))
#define A7R3_SEC_STATE     __attribute__((section(".a7r3_state"), used))
#elif defined(__GNUC__) || defined(__clang__)
#define A7R3_SEC_HEADER    __attribute__((used, aligned(64)))
#define A7R3_SEC_RING_CTRL __attribute__((used, aligned(64)))
#define A7R3_SEC_STATE     __attribute__((used))
#else
#define A7R3_SEC_HEADER
#define A7R3_SEC_RING_CTRL
#define A7R3_SEC_STATE
#endif

A7R3_SEC_RING_CTRL A7R3CrawRingCtrl    g_a7r3_shared_ring_ctrl;
A7R3_SEC_STATE     A7R3CrawRecorder    g_a7r3_cave_recorder;
A7R3_SEC_STATE     A7R3R3V310TargetCtx g_a7r3_cave_ctx;

A7R3_SEC_HEADER const A7R3CaveResidentHeader g_a7r3_cave_header = {
    .magic         = A7R3_CAVE_HEADER_MAGIC,
    .abi_version   = 2U,
    .cave_vma_base = (uint32_t)A7R3_AVCAM_VMA_CAVE_START,
    .ring_ctrl_pa  = (uint32_t)A7R3_AVCAM_PA_RING_CTRL,
    .ring_ctrl_vma = (uint32_t)A7R3_AVCAM_VMA_RING_CTRL,
    .isr_irq0f_vma = 0U,
    .reserved_pad  = { 0U }
};

/* ============================================================================
 * Minimal Freestanding Helpers & ARMv7 Heterogeneous Cache Maintenance
 * ============================================================================ */

static void v310_memzero(void *dst, size_t n) {
    uint8_t *p = (uint8_t *)dst;
    for (size_t i = 0; i < n; ++i) {
        p[i] = 0U;
    }
}

static void v310_memcpy(void *dst, const void *src, size_t n) {
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    for (size_t i = 0; i < n; ++i) {
        d[i] = s[i];
    }
}

static uint32_t v310_udivmod32(uint32_t num, uint32_t den, uint32_t *out_rem) {
    if (den == 0U) {
        if (out_rem) *out_rem = 0U;
        return 0U;
    }
    uint32_t quot = 0U, rem = 0U;
    for (int bit = 31; bit >= 0; --bit) {
        rem = (rem << 1) | ((num >> bit) & 1U);
        if (rem >= den) {
            rem  -= den;
            quot |= (1UL << bit);
        }
    }
    if (out_rem) *out_rem = rem;
    return quot;
}

static size_t v310_append_str(char *dst, size_t cap, size_t pos, const char *s) {
    if (!s || cap == 0U || pos >= cap - 1U) return pos;
    while (*s != '\0' && pos < cap - 1U) {
        dst[pos++] = *s++;
    }
    dst[pos] = '\0';
    return pos;
}

static size_t v310_append_u32_pad(char *dst, size_t cap, size_t pos, uint32_t val, uint32_t width) {
    char tmp[12];
    uint32_t len = 0U;
    if (val == 0U) {
        tmp[len++] = '0';
    } else {
        while (val > 0U && len < sizeof(tmp)) {
            uint32_t rem = 0U;
            val = v310_udivmod32(val, 10U, &rem);
            tmp[len++] = (char)('0' + rem);
        }
    }
    while (len < width && len < sizeof(tmp)) tmp[len++] = '0';
    while (len > 0U && pos + 1U < cap) dst[pos++] = tmp[--len];
    if (cap > 0U) dst[pos < cap ? pos : cap - 1U] = '\0';
    return pos;
}

#if defined(__GNUC__) || defined(__clang__)
#define V310_LOAD_ACQ(ptr)       __atomic_load_n((ptr), __ATOMIC_ACQUIRE)
#define V310_STORE_REL(ptr, val) __atomic_store_n((ptr), (val), __ATOMIC_RELEASE)
#else
#define V310_LOAD_ACQ(ptr)       (*(ptr))
#define V310_STORE_REL(ptr, val) (*(ptr) = (val))
#endif

/* Clean Producer Cache Line 0 (+0x00..+0x3F) to PoC & Invalidate Consumer Cache Line 1 (+0x40..+0x7F)
 * when running in privileged LIRO kernel mode on ARMv7 Cortex-A9! */
static void v310_sync_producer_cacheline(const A7R3CrawRingCtrl *ctrl) {
#if defined(__arm__) && !defined(__linux__)
    uintptr_t cl0 = (uintptr_t)ctrl;
    __asm__ volatile("dsb sy" ::: "memory");
    __asm__ volatile("mcr p15, 0, %0, c7, c10, 1" :: "r"(cl0)       : "memory"); /* DCCMVAC +0x00 */
    __asm__ volatile("mcr p15, 0, %0, c7, c10, 1" :: "r"(cl0 + 32U) : "memory"); /* DCCMVAC +0x20 */
    __asm__ volatile("dsb sy" ::: "memory");
#else
    (void)ctrl;
#endif
}

static void v310_invalidate_consumer_cacheline(const A7R3CrawRingCtrl *ctrl) {
#if defined(__arm__) && !defined(__linux__)
    uintptr_t cl1 = ((uintptr_t)ctrl) + 64U;
    __asm__ volatile("mcr p15, 0, %0, c7, c6, 1" :: "r"(cl1)       : "memory"); /* DCIMVAC +0x40 */
    __asm__ volatile("mcr p15, 0, %0, c7, c6, 1" :: "r"(cl1 + 32U) : "memory"); /* DCIMVAC +0x60 */
    __asm__ volatile("dsb sy" ::: "memory");
#else
    (void)ctrl;
#endif
}

/* ============================================================================
 * 1. LIRO Kernel-Space Memory (`DmmAlloc` 5-arg Non-Blocking ABI) & CamAif/CamRdc
 * ============================================================================ */

static uint32_t r3v310_alloc_ring_uc(void *ctx, uint16_t pool_id, uint32_t bytes,
                                     uint32_t align, void **out_cpu_ptr) {
    A7R3R3V310TargetCtx *tc = (A7R3R3V310TargetCtx *)ctx;
    if (!tc || !out_cpu_ptr) {
        return 0U;
    }
    *out_cpu_ptr = NULL;
    v310_memzero(&tc->active_dmm_blk, sizeof(tc->active_dmm_blk));
    tc->dmm_allocated     = false;
    tc->active_ring_pa    = 0U;
    tc->active_ring_va    = NULL;
    tc->active_ring_bytes = 0U;

    const a7r3_liro_dmm_alloc_fn dmm_alloc =
        (a7r3_liro_dmm_alloc_fn)(uintptr_t)A7R3_VMA_LIRO_DMM_ALLOC;
    const a7r3_liro_phys_to_virt_fn phys_to_virt =
        (a7r3_liro_phys_to_virt_fn)(uintptr_t)A7R3_VMA_LIRO_PHYS_TO_VIRT;
    const a7r3_liro_virt_to_phys_fn virt_to_phys =
        (a7r3_liro_virt_to_phys_fn)(uintptr_t)A7R3_VMA_LIRO_VIRT_TO_PHYS;

    /*
     * SAFETY CRITICAL: Pass `timeout = A7R3_DMM_TMO_POLL_NONBLOCK (0)` — NEVER `-1` (`TMO_FEVR`)!
     * `kemco.txt` enables `wdt.timeout=500` (500ms hardware watchdog). Non-blocking poll
     * returns immediately so automatic `64 -> 32 -> 16` step-down never blocks LIRO!
     */
    int32_t err = dmm_alloc((uint32_t)pool_id, bytes, 1U,
                            A7R3_DMM_TMO_POLL_NONBLOCK, &tc->active_dmm_blk);
    if (err != 0 || tc->active_dmm_blk.addr == 0U || tc->active_dmm_blk.byte_size < bytes) {
        return 0U;
    }

    uint32_t raw_addr = tc->active_dmm_blk.addr;
    uint32_t pa = (raw_addr >= (uint32_t)A7R3_VA_DDR0_OFFSET && raw_addr < 0x80000000UL)
                      ? virt_to_phys((const void *)(uintptr_t)raw_addr)
                      : raw_addr;
    void *va = (raw_addr >= 0x80000000UL || raw_addr < (uint32_t)A7R3_VA_DDR0_OFFSET)
                   ? phys_to_virt(pa)
                   : (void *)(uintptr_t)raw_addr;

    if (!va || align == 0U || (pa & (align - 1U)) != 0U) {
        const a7r3_liro_dmm_free_fn dmm_free =
            (a7r3_liro_dmm_free_fn)(uintptr_t)A7R3_VMA_LIRO_DMM_FREE;
        (void)dmm_free((uint32_t)pool_id, tc->active_dmm_blk.blk_handle);
        v310_memzero(&tc->active_dmm_blk, sizeof(tc->active_dmm_blk));
        return 0U;
    }

    tc->dmm_allocated     = true;
    tc->active_ring_pa    = pa;
    tc->active_ring_va    = (uint8_t *)va;
    tc->active_ring_bytes = tc->active_dmm_blk.byte_size;
    *out_cpu_ptr          = va;
    return pa;
}

static void r3v310_free_ring_uc(void *ctx, uint32_t phys_addr, void *cpu_ptr, uint32_t bytes) {
    A7R3R3V310TargetCtx *tc = (A7R3R3V310TargetCtx *)ctx;
    (void)phys_addr;
    (void)cpu_ptr;
    (void)bytes;
    if (!tc || !tc->dmm_allocated) {
        return;
    }
    const a7r3_liro_dmm_free_fn dmm_free =
        (a7r3_liro_dmm_free_fn)(uintptr_t)A7R3_VMA_LIRO_DMM_FREE;
    (void)dmm_free((uint32_t)A7R3_DMM_RAW_POOL_ID, tc->active_dmm_blk.blk_handle);
    v310_memzero(&tc->active_dmm_blk, sizeof(tc->active_dmm_blk));
    tc->dmm_allocated     = false;
    tc->active_ring_pa    = 0U;
    tc->active_ring_va    = NULL;
    tc->active_ring_bytes = 0U;
}

/* Safe no-op: real hardware programs CamRdc & SubDMA strictly via verified C++ methods below! */
static void r3v310_mmio_noop(void *ctx, uint32_t mmio_addr, uint32_t value) {
    (void)ctx;
    (void)mmio_addr;
    (void)value;
}

/* Instruction-verified Port 5 `CamRdc0` + `AifSubDma` 3D Ring Setup (`0x1D07D8..0x1D084A`):
 *   1. `[camaif + 0x10]` (`CamRdc0*`) -> `CamRdc0::Setup` (`0x6379B5E5`)
 *   2. `BuildTransferRingWindow` (`0x63CD042B`, all 10 exact AAPCS args + 40B `win` struct)
 *   3. `[camaif + 0x0C]` (`AifSubDma*`) -> `SetWindow` (`0x63CCF3AD`) + `SetTrigger` (`0x63CCF2B1`) */
static int r3v310_program_port5_ring(void *camaif_this,
                                     const A7R3CrawPresetDesc *preset,
                                     uint32_t ring_pa,
                                     uint32_t ring_frames) {
    if (!camaif_this || !preset || ring_frames < 2U || (ring_pa & 0x7U) != 0U) {
        return -1;
    }

    uint8_t *aif_bytes = (uint8_t *)camaif_this;
    void    *sub_dma   = NULL;
    void    *cam_rdc0  = NULL;
    v310_memcpy(&sub_dma,  aif_bytes + 0x0CU, sizeof(void *));
    v310_memcpy(&cam_rdc0, aif_bytes + 0x10U, sizeof(void *));
    if (!sub_dma) {
        return -2;
    }

    /* Step 1: Program CamRdc0 for 8-bit/px ARW2 (`encType=2`, `out_w x out_h`) */
    if (cam_rdc0) {
        A7R3CamRdcSetupParam rdc_cfg;
        v310_memzero(&rdc_cfg, sizeof(rdc_cfg));
        rdc_cfg.enc_type     = A7R3_CRAW_ENC_TYPE;
        rdc_cfg.width_px     = (uint32_t)preset->out_w;
        rdc_cfg.height_lines = (uint32_t)preset->out_h;

        const a7r3_camrdc_setup_fn rdc_setup =
            (a7r3_camrdc_setup_fn)(uintptr_t)A7R3_VMA_CAMRDC0_SETUP;
        rdc_setup(cam_rdc0, &rdc_cfg);
    }

    /* Step 2: Build 40-byte 3D ring descriptor with 0xFFFF infinite wrap (`0x70A42A`) */
    A7R3AifRingWindow win;
    v310_memzero(&win, sizeof(win));

    const a7r3_build_transfer_ring_fn build_ring =
        (a7r3_build_transfer_ring_fn)(uintptr_t)A7R3_VMA_BUILD_TRANSFER_RING;
    int32_t ok = build_ring(camaif_this,
                            ring_pa,                  /* r1: base physical address */
                            (uint32_t)preset->out_w,  /* r2: line stride bytes (1B/px) */
                            0U,                       /* r3: x_off_bytes inside output ring */
                            (uint32_t)preset->out_w,  /* [sp+0x00]: active line_bytes */
                            (uint32_t)preset->out_h,  /* [sp+0x04]: height_lines */
                            0U,                       /* [sp+0x08]: v_step_minus1 (contiguous) */
                            &win,                     /* [sp+0x0C]: 40-byte output struct! */
                            ring_frames,              /* [sp+0x10]: 64 / 32 / 16 frames */
                            0U);                      /* [sp+0x14]: y_off_lines */
    if (ok != 1) {
        return -3;
    }

    /* Step 3: Commit 3D ring window & trigger mode to AifSubDma (`0xFC098200`) */
    const a7r3_aif_subdma_set_window_fn set_window =
        (a7r3_aif_subdma_set_window_fn)(uintptr_t)A7R3_VMA_AIF_SUBDMA_SET_WINDOW;
    const a7r3_aif_subdma_set_trig_fn set_trig =
        (a7r3_aif_subdma_set_trig_fn)(uintptr_t)A7R3_VMA_AIF_SUBDMA_SET_TRIG;

    set_window(sub_dma, &win);
    set_trig(sub_dma, 0U, 1U);
    return 0;
}

static int r3v310_camaif_setup_ring(void *ctx, uint8_t drive_mode, uint32_t ring_pa,
                                    uint32_t frame_bytes, uint32_t ring_frames,
                                    uint16_t outer_repeat) {
    A7R3R3V310TargetCtx *tc = (A7R3R3V310TargetCtx *)ctx;
    (void)outer_repeat;
    if (!tc || !tc->camaif_port5_this) {
        return -1;
    }
    /* Match preset from `(drive_mode, frame_bytes)` */
    const A7R3CrawPresetDesc *matched = a7r3_craw_get_preset(A7R3_PRESET_26K_16_9_24P);
    for (uint32_t i = 0U; i < (uint32_t)A7R3_PRESET_COUNT; ++i) {
        const A7R3CrawPresetDesc *p = a7r3_craw_get_preset((A7R3CrawPresetId)i);
        if (p && p->frame_bytes == frame_bytes && p->drive_mode == drive_mode) {
            matched = p;
            break;
        }
    }
    return r3v310_program_port5_ring(tc->camaif_port5_this, matched, ring_pa, ring_frames);
}

static void r3v310_camaif_enable_irq(void *ctx, uint8_t dfe_irq_num) {
    (void)ctx;
    volatile uint32_t *int_clr = (volatile uint32_t *)(uintptr_t)A7R3_MMIO_DFE_INT_CLEAR;
    volatile uint32_t *int_en  = (volatile uint32_t *)(uintptr_t)A7R3_MMIO_DFE_INT_ENABLE;
    uint32_t mask = (1UL << (dfe_irq_num & 31U));
    *int_clr = mask;
    *int_en  = mask;
}

static int r3v310_camaif_start(void *ctx) {
    A7R3R3V310TargetCtx *tc = (A7R3R3V310TargetCtx *)ctx;
    if (!tc || !tc->camaif_port5_this) {
        return -1;
    }
    /* Slot 0 (`0x63CD0371` @ `0x70A370`) is the true 1-arg `CamAif::Start(this)`! */
    const a7r3_camaif_method_void_fn start_fn =
        (a7r3_camaif_method_void_fn)(uintptr_t)A7R3_VMA_CAMAIF_START;
    start_fn(tc->camaif_port5_this);
    return 0;
}

static void r3v310_camaif_stop(void *ctx) {
    A7R3R3V310TargetCtx *tc = (A7R3R3V310TargetCtx *)ctx;
    if (!tc || !tc->camaif_port5_this) {
        return;
    }
    /* Slot 1 (`0x63CD031F`) stops trigger & masks IRQ; Slot 2 (`0x63CD02AF`) aborts/waits idle */
    const a7r3_camaif_method_void_fn stop_trig_fn =
        (a7r3_camaif_method_void_fn)(uintptr_t)A7R3_VMA_CAMAIF_STOP_TRIG_MASK;
    const a7r3_camaif_method_void_fn stop_wait_fn =
        (a7r3_camaif_method_void_fn)(uintptr_t)A7R3_VMA_CAMAIF_STOP;

    stop_trig_fn(tc->camaif_port5_this);
    stop_wait_fn(tc->camaif_port5_this);
    ((uint8_t *)tc->camaif_port5_this)[0x14] = 0U;
}

static void r3v310_camaif_mask_irq(void *ctx, uint8_t dfe_irq_num) {
    (void)ctx;
    volatile uint32_t *int_msk = (volatile uint32_t *)(uintptr_t)A7R3_MMIO_DFE_INT_MASK;
    volatile uint32_t *int_clr = (volatile uint32_t *)(uintptr_t)A7R3_MMIO_DFE_INT_CLEAR;
    uint32_t mask = (1UL << (dfe_irq_num & 31U));
    *int_msk = mask;
    *int_clr = mask;
}

/* ============================================================================
 * 2. Dedicated Split-OS Domain A: `LIRO` Kernel Producer (`av-cam.bin`)
 * ============================================================================ */

A7R3Status a7r3_liro_producer_init(A7R3R3V310TargetCtx *liro_ctx, void *camaif_port5_this) {
    if (!liro_ctx || !camaif_port5_this) {
        return A7R3_ERR_INVALID_ARG;
    }
    v310_memzero(liro_ctx, sizeof(*liro_ctx));
    liro_ctx->camaif_port5_this = camaif_port5_this;

    v310_memzero(&g_a7r3_shared_ring_ctrl, sizeof(g_a7r3_shared_ring_ctrl));
    g_a7r3_shared_ring_ctrl.magic       = A7R3_RING_CTRL_MAGIC;
    g_a7r3_shared_ring_ctrl.state       = (uint32_t)A7R3_REC_ARMED;
    g_a7r3_shared_ring_ctrl.preset_id   = (uint32_t)A7R3_PRESET_26K_16_9_24P;
    g_a7r3_shared_ring_ctrl.frame_bytes = A7R3_CRAW_FRAME_BYTES;
    g_a7r3_shared_ring_ctrl.ring_frames = A7R3_CRAW_RING_FRAMES_COMPACT;
    v310_sync_producer_cacheline(&g_a7r3_shared_ring_ctrl);
    return A7R3_OK;
}

A7R3Status a7r3_liro_producer_start(A7R3R3V310TargetCtx *liro_ctx,
                                    A7R3CrawRingCtrl *ctrl,
                                    A7R3CrawPresetId preset_id,
                                    uint32_t preferred_ring_frames) {
    const A7R3CrawPresetDesc *preset = a7r3_craw_get_preset(preset_id);
    if (!liro_ctx || !ctrl || !preset || !liro_ctx->camaif_port5_this) {
        return A7R3_ERR_INVALID_ARG;
    }

    V310_STORE_REL(&ctrl->state, (uint32_t)A7R3_REC_STARTING);
    v310_sync_producer_cacheline(ctrl);

    /* Non-blocking allocation with automatic 64 -> 32 -> 16 step-down for 242 MiB DDR1 :uc */
    uint32_t try_frames = (preferred_ring_frames >= A7R3_CRAW_RING_FRAMES_MIN &&
                           preferred_ring_frames <= A7R3_CRAW_RING_FRAMES_MAX)
                              ? preferred_ring_frames
                              : A7R3_CRAW_RING_FRAMES_COMPACT;
    uint32_t pa = 0U;
    void    *va = NULL;
    while (try_frames >= A7R3_CRAW_RING_FRAMES_MIN) {
        pa = r3v310_alloc_ring_uc(liro_ctx, A7R3_DMM_RAW_POOL_ID,
                                  preset->frame_bytes * try_frames,
                                  A7R3_PAGE_ALIGN_BYTES, &va);
        if (pa != 0U && va != NULL) {
            break;
        }
        try_frames >>= 1U;
    }

    if (pa == 0U) {
        ctrl->last_hw_err = -3;
        V310_STORE_REL(&ctrl->state, (uint32_t)A7R3_REC_ERROR);
        v310_sync_producer_cacheline(ctrl);
        return A7R3_ERR_NO_MEM;
    }

    ctrl->preset_id       = (uint32_t)preset_id;
    ctrl->ring_phys_base  = pa;
    ctrl->frame_bytes     = preset->frame_bytes;
    ctrl->ring_frames     = try_frames;
    ctrl->safe_max_frames = v310_udivmod32(
        (uint32_t)(A7R3_SAFE_MAX_CLIP_BYTES - A7R3_CRAW_HEADER_BYTES),
        preset->frame_bytes, NULL);
    V310_STORE_REL(&ctrl->write_seq, 0U);
    ctrl->last_hw_err = 0;

    int hw_rc = r3v310_program_port5_ring(liro_ctx->camaif_port5_this, preset, pa, try_frames);
    if (hw_rc != 0) {
        r3v310_free_ring_uc(liro_ctx, pa, va, preset->frame_bytes * try_frames);
        ctrl->ring_phys_base = 0U;
        ctrl->last_hw_err    = hw_rc;
        V310_STORE_REL(&ctrl->state, (uint32_t)A7R3_REC_ERROR);
        v310_sync_producer_cacheline(ctrl);
        return A7R3_ERR_HW_START;
    }

    V310_STORE_REL(&ctrl->state, (uint32_t)A7R3_REC_RUNNING);
    v310_sync_producer_cacheline(ctrl);

    r3v310_camaif_enable_irq(liro_ctx, A7R3_DFE_IRQ_PORT5_RDCW0);
    (void)r3v310_camaif_start(liro_ctx);
    return A7R3_OK;
}

void a7r3_liro_producer_stop_dma(A7R3R3V310TargetCtx *liro_ctx, A7R3CrawRingCtrl *ctrl) {
    if (!liro_ctx || !ctrl) {
        return;
    }
    V310_STORE_REL(&ctrl->state, (uint32_t)A7R3_REC_STOPPING);
    r3v310_camaif_mask_irq(liro_ctx, A7R3_DFE_IRQ_PORT5_RDCW0);
    r3v310_camaif_stop(liro_ctx);
    v310_sync_producer_cacheline(ctrl);
}

void a7r3_liro_producer_release_ring(A7R3R3V310TargetCtx *liro_ctx, A7R3CrawRingCtrl *ctrl) {
    if (!liro_ctx || !ctrl) {
        return;
    }
    r3v310_free_ring_uc(liro_ctx, ctrl->ring_phys_base,
                        liro_ctx->active_ring_va, liro_ctx->active_ring_bytes);
    ctrl->ring_phys_base = 0U;
    V310_STORE_REL(&ctrl->state, (uint32_t)A7R3_REC_ARMED);
    v310_sync_producer_cacheline(ctrl);
}

/* Hardware ISR handler for Port 5 `DFE_INT 0x0F` */
void a7r3_r3v310_dfe_irq0f_isr(void) {
    volatile uint32_t *int_clr = (volatile uint32_t *)(uintptr_t)A7R3_MMIO_DFE_INT_CLEAR;
    *int_clr = (1UL << A7R3_DFE_IRQ_PORT5_RDCW0);

    uint32_t hb = V310_LOAD_ACQ(&g_a7r3_shared_ring_ctrl.isr_heartbeat);
    V310_STORE_REL(&g_a7r3_shared_ring_ctrl.isr_heartbeat, hb + 1U);

    if (V310_LOAD_ACQ(&g_a7r3_shared_ring_ctrl.state) == (uint32_t)A7R3_REC_RUNNING) {
        uint32_t w = V310_LOAD_ACQ(&g_a7r3_shared_ring_ctrl.write_seq);
        V310_STORE_REL(&g_a7r3_shared_ring_ctrl.write_seq, w + 1U);
        v310_sync_producer_cacheline(&g_a7r3_shared_ring_ctrl);
    }
}

/* ============================================================================
 * 3. Dedicated Split-OS Domain B: `Linux im.elf` Userland ADMA2 Consumer
 *    Writes directly from `ctrl->ring_phys_base` using `mcmn_buf_SetDirectFileArea`!
 * ============================================================================ */

static int32_t v310_write_phys_adma2(const A7R3InfraFsysSymtab *fsys,
                                     void *hndl,
                                     uint32_t phys_addr,
                                     uint32_t bytes) {
    if (!fsys || !hndl || !fsys->fsys_write || !fsys->set_direct_area || !fsys->clear_direct_area) {
        return -1;
    }
    if (phys_addr == 0U || bytes == 0U || bytes > A7R3_MCMN_MAX_DIRECT_BYTES ||
        (phys_addr & (A7R3_PAGE_ALIGN_BYTES - 1U)) != 0U ||
        (bytes & (A7R3_PAGE_ALIGN_BYTES - 1U)) != 0U) {
        return -1;
    }

    A7R3FsysDirectArea area;
    area.phys_addr = phys_addr;
    area.size      = bytes;

    void    *direct_va  = NULL;
    uint32_t direct_len = 0U;
    /* Verified `libInfraMediaCommon.so @ 0xA0E8` exact register order:
     * r0 = total_bytes, r1 = align_bytes (4096), r2 = &area, r3 = area_count (1) */
    int32_t rc = fsys->set_direct_area(bytes, A7R3_PAGE_ALIGN_BYTES,
                                       &area, 1U, &direct_va, &direct_len);
    if (rc != 0 || direct_va == NULL || direct_len != bytes) {
        return -1;
    }
    int32_t nw = fsys->fsys_write(hndl, direct_va, direct_len);
    fsys->clear_direct_area(direct_va);
    return nw;
}

static void v310_fill_craw_hdr(A7R3CrawHeaderV1 *hdr,
                               const A7R3CrawPresetDesc *preset,
                               const A7R3ClipCameraMeta *meta,
                               bool has_wav,
                               uint32_t total_frames) {
    v310_memzero(hdr, sizeof(*hdr));
    v310_memcpy(hdr->magic, "A7R3CRAW", 8U);
    hdr->version        = 1U;
    hdr->enc_type       = A7R3_CRAW_ENC_TYPE;
    hdr->width          = preset->out_w;
    hdr->height         = preset->out_h;
    hdr->frame_bytes    = preset->frame_bytes;
    hdr->fps_num        = preset->fps_num;
    hdr->fps_den        = preset->fps_den;
    hdr->iso            = meta->iso;
    hdr->shutter_den    = meta->shutter_den;
    for (int i = 0; i < 4; ++i) {
        hdr->y_knots_7010[i] = meta->y_knots_7010[i];
        hdr->black_level[i]  = meta->black_level[i];
        hdr->wb_rggb[i]      = meta->wb_rggb[i];
    }
    hdr->white_level    = meta->white_level;
    hdr->audio_rate_hz  = has_wav ? A7R3_AUDIO_SAMPLE_RATE : 0U;
    hdr->audio_channels = has_wav ? A7R3_AUDIO_CHANNELS    : 0U;
    hdr->audio_bits     = has_wav ? A7R3_AUDIO_BITS        : 0U;
    hdr->total_frames   = total_frames;
}

A7R3Status a7r3_linux_consumer_init(A7R3LinuxConsumer *cons,
                                    A7R3CrawRingCtrl *mapped_ctrl,
                                    const A7R3InfraFsysSymtab *fsys_syms,
                                    const char *media_dir) {
    if (!cons || !mapped_ctrl || !fsys_syms || !fsys_syms->fsys_open ||
        !fsys_syms->fsys_write || !fsys_syms->fsys_close ||
        !fsys_syms->set_direct_area || !fsys_syms->clear_direct_area) {
        return A7R3_ERR_INVALID_ARG;
    }
    v310_memzero(cons, sizeof(*cons));
    cons->shared_ctrl = mapped_ctrl;
    cons->fsys        = *fsys_syms;
    a7r3_craw_default_camera_meta(&cons->cam_meta);

    const char *dir = (media_dir && media_dir[0] != '\0') ? media_dir : A7R3_FSYS_SLOT1_MOUNT;
    (void)v310_append_str(cons->media_dir, sizeof(cons->media_dir), 0U, dir);
    return A7R3_OK;
}

A7R3Status a7r3_linux_consumer_open_clip(A7R3LinuxConsumer *cons,
                                         const A7R3ClipCameraMeta *meta) {
    if (!cons || !cons->shared_ctrl) {
        return A7R3_ERR_INVALID_ARG;
    }
    A7R3CrawRingCtrl *ctrl = cons->shared_ctrl;
    const A7R3CrawPresetDesc *preset = a7r3_craw_get_preset((A7R3CrawPresetId)ctrl->preset_id);
    if (!preset || ctrl->ring_phys_base == 0U || ctrl->ring_frames < A7R3_CRAW_RING_FRAMES_MIN) {
        return A7R3_ERR_BAD_STATE;
    }
    if (meta) {
        cons->cam_meta = *meta;
    }

    uint32_t next_clip = ctrl->clip_index + 1U;
    size_t p = v310_append_str(cons->craw_path, sizeof(cons->craw_path), 0U, cons->media_dir);
    if (p > 0U && cons->craw_path[p - 1U] != '/') {
        p = v310_append_str(cons->craw_path, sizeof(cons->craw_path), p, "/");
    }
    p = v310_append_str(cons->craw_path, sizeof(cons->craw_path), p, "MOV");
    p = v310_append_u32_pad(cons->craw_path, sizeof(cons->craw_path), p, next_clip, 5U);
    (void)v310_append_str(cons->craw_path, sizeof(cons->craw_path), p, ".CRAW");

    cons->craw_hndl = NULL;
    if (cons->fsys.fsys_open(cons->craw_path, &cons->craw_hndl, A7R3_FSYS_OPEN_MODE_CREATE_RW) != 0 ||
        !cons->craw_hndl) {
        return A7R3_ERR_IO_OPEN;
    }

    v310_fill_craw_hdr(&cons->hdr_page, preset, &cons->cam_meta, false, 0U);
    if (cons->fsys.fsys_write(cons->craw_hndl, &cons->hdr_page, A7R3_CRAW_HEADER_BYTES) !=
        (int32_t)A7R3_CRAW_HEADER_BYTES) {
        (void)cons->fsys.fsys_close(cons->craw_hndl);
        cons->craw_hndl = NULL;
        return A7R3_ERR_IO_WRITE;
    }

    /* Reset ONLY Consumer Cache Line 1 (+0x40..+0x7F)! Never touch Producer Cache Line 0! */
    V310_STORE_REL(&ctrl->read_seq,         0U);
    V310_STORE_REL(&ctrl->written_frames,   0U);
    V310_STORE_REL(&ctrl->dropped_frames,   0U);
    V310_STORE_REL(&ctrl->wav_data_bytes,   0U);
    V310_STORE_REL(&ctrl->auto_stopped_max, 0U);
    ctrl->clip_index = next_clip;
    V310_STORE_REL(&ctrl->consumer_ack_st,  (uint32_t)A7R3_REC_RUNNING);
    return A7R3_OK;
}

A7R3Status a7r3_linux_consumer_step(A7R3LinuxConsumer *cons, uint32_t *out_flushed) {
    if (out_flushed) {
        *out_flushed = 0U;
    }
    if (!cons || !cons->shared_ctrl || !cons->craw_hndl) {
        return A7R3_ERR_INVALID_ARG;
    }
    A7R3CrawRingCtrl *ctrl = cons->shared_ctrl;
    const uint32_t ring_n    = ctrl->ring_frames;
    const uint32_t ring_mask = ring_n - 1U;
    const uint32_t fbytes    = ctrl->frame_bytes;
    const uint32_t ring_pa   = ctrl->ring_phys_base;
    const uint32_t batch_n   = A7R3_CRAW_BATCH_FRAMES;
    const uint32_t batch_sz  = fbytes * batch_n;
    const uint32_t max_f     = ctrl->safe_max_frames;

    if (ring_pa == 0U || ring_n < A7R3_CRAW_RING_FRAMES_MIN || (ring_n & ring_mask) != 0U) {
        return A7R3_ERR_BAD_STATE;
    }

    uint32_t w = V310_LOAD_ACQ(&ctrl->write_seq);
    uint32_t r = V310_LOAD_ACQ(&ctrl->read_seq);
    uint32_t flushed = 0U;

    if ((w - r) > ring_n) {
        uint32_t excess  = (w - r) - (ring_n - batch_n);
        uint32_t skipped = ((excess + (batch_n - 1U)) >> 3U) << 3U;
        r += skipped;
        V310_STORE_REL(&ctrl->read_seq, r);
        V310_STORE_REL(&ctrl->dropped_frames, V310_LOAD_ACQ(&ctrl->dropped_frames) + skipped);
    }

    while ((w - r) >= batch_n) {
        uint32_t cur_wf = V310_LOAD_ACQ(&ctrl->written_frames);
        if (max_f > 0U && (cur_wf + batch_n) > max_f) {
            V310_STORE_REL(&ctrl->auto_stopped_max, 1U);
            V310_STORE_REL(&ctrl->host_cmd, (uint32_t)A7R3_CMD_STOP_REC);
            if (out_flushed) *out_flushed = flushed;
            return A7R3_ERR_CLIP_LIMIT;
        }

        uint32_t slot = r & ring_mask;
        if (slot + batch_n > ring_n) {
            return A7R3_ERR_ALIGNMENT;
        }
        uint32_t batch_pa = ring_pa + (slot * fbytes);
        if (v310_write_phys_adma2(&cons->fsys, cons->craw_hndl, batch_pa, batch_sz) !=
            (int32_t)batch_sz) {
            V310_STORE_REL(&ctrl->io_error_count, V310_LOAD_ACQ(&ctrl->io_error_count) + 1U);
            V310_STORE_REL(&ctrl->host_cmd, (uint32_t)A7R3_CMD_STOP_REC);
            return A7R3_ERR_IO_WRITE;
        }

        r += batch_n;
        flushed += batch_n;
        V310_STORE_REL(&ctrl->read_seq, r);
        V310_STORE_REL(&ctrl->written_frames, cur_wf + batch_n);

        w = V310_LOAD_ACQ(&ctrl->write_seq);
        if ((w - r) > ring_n) {
            break;
        }
    }

    if (out_flushed) {
        *out_flushed = flushed;
    }
    return A7R3_OK;
}

A7R3Status a7r3_linux_consumer_close_clip(A7R3LinuxConsumer *cons) {
    if (!cons || !cons->shared_ctrl || !cons->craw_hndl) {
        return A7R3_ERR_INVALID_ARG;
    }
    A7R3CrawRingCtrl *ctrl = cons->shared_ctrl;
    (void)a7r3_linux_consumer_step(cons, NULL);

    /* Drain remaining 1..7 tail frames after LIRO producer halted CamAif DMA */
    const uint32_t ring_n    = ctrl->ring_frames;
    const uint32_t ring_mask = ring_n - 1U;
    const uint32_t fbytes    = ctrl->frame_bytes;
    const uint32_t ring_pa   = ctrl->ring_phys_base;
    uint32_t w   = V310_LOAD_ACQ(&ctrl->write_seq);
    uint32_t r   = V310_LOAD_ACQ(&ctrl->read_seq);
    uint32_t rem = (w - r <= ring_n) ? (w - r) : 0U;
    uint32_t wf  = V310_LOAD_ACQ(&ctrl->written_frames);
    if (ctrl->safe_max_frames > 0U && (wf + rem) > ctrl->safe_max_frames) {
        rem = (ctrl->safe_max_frames > wf) ? (ctrl->safe_max_frames - wf) : 0U;
    }

    if (rem > 0U && ring_pa != 0U) {
        uint32_t slot    = r & ring_mask;
        uint32_t first_n = (slot + rem <= ring_n) ? rem : (ring_n - slot);
        if (v310_write_phys_adma2(&cons->fsys, cons->craw_hndl,
                                  ring_pa + (slot * fbytes), first_n * fbytes) ==
            (int32_t)(first_n * fbytes)) {
            wf += first_n;
            if (rem > first_n) {
                uint32_t wrap_n = rem - first_n;
                if (v310_write_phys_adma2(&cons->fsys, cons->craw_hndl,
                                          ring_pa, wrap_n * fbytes) ==
                    (int32_t)(wrap_n * fbytes)) {
                    wf += wrap_n;
                }
            }
            V310_STORE_REL(&ctrl->written_frames, wf);
            V310_STORE_REL(&ctrl->read_seq, r + rem);
        }
    }

    /* Seek to byte 0, patch exact recorded frame count, flush FAT/exFAT, and close! */
    const A7R3CrawPresetDesc *preset = a7r3_craw_get_preset((A7R3CrawPresetId)ctrl->preset_id);
    if (preset && cons->fsys.fsys_seek) {
        int64_t new_pos = 0;
        v310_fill_craw_hdr(&cons->hdr_page, preset, &cons->cam_meta, false,
                           V310_LOAD_ACQ(&ctrl->written_frames));
        if (cons->fsys.fsys_seek(cons->craw_hndl, 0, 0, &new_pos) == 0) {
            (void)cons->fsys.fsys_write(cons->craw_hndl, &cons->hdr_page, A7R3_CRAW_HEADER_BYTES);
        }
    }
    if (cons->fsys.fsys_flush) {
        (void)cons->fsys.fsys_flush(cons->craw_hndl);
    }
    (void)cons->fsys.fsys_close(cons->craw_hndl);
    cons->craw_hndl = NULL;
    V310_STORE_REL(&ctrl->consumer_ack_st, (uint32_t)A7R3_REC_ARMED);
    return A7R3_OK;
}

/* ============================================================================
 * 4. Unified `A7R3PlatformOps` Callbacks (Strict Upper-Bound Checked)
 * ============================================================================ */

static int r3v310_file_open_write(void *ctx, const char *path) {
    A7R3R3V310TargetCtx *tc = (A7R3R3V310TargetCtx *)ctx;
    if (!tc || !tc->fsys.fsys_open || !path) {
        return -1;
    }
    int slot = -1;
    for (uint32_t i = 0U; i < A7R3_MAX_FSYS_HANDLES; ++i) {
        if (tc->open_handles[i] == NULL) {
            slot = (int)i;
            break;
        }
    }
    if (slot < 0) {
        return -1;
    }

    void *hndl = NULL;
    if (tc->fsys.fsys_open(path, &hndl, A7R3_FSYS_OPEN_MODE_CREATE_RW) != 0 || hndl == NULL) {
        return -1;
    }
    tc->open_handles[slot] = hndl;
    return slot;
}

static int32_t r3v310_file_write_direct(void *ctx, int fd,
                                        const void *buf_4k_aligned, uint32_t bytes) {
    A7R3R3V310TargetCtx *tc = (A7R3R3V310TargetCtx *)ctx;
    if (!tc || fd < 0 || (uint32_t)fd >= A7R3_MAX_FSYS_HANDLES ||
        !tc->open_handles[fd] || !tc->fsys.fsys_write) {
        return -1;
    }
    if ((((uintptr_t)buf_4k_aligned) & (A7R3_PAGE_ALIGN_BYTES - 1U)) != 0U ||
        (bytes & (A7R3_PAGE_ALIGN_BYTES - 1U)) != 0U) {
        return -1;
    }

    void *hndl = tc->open_handles[fd];

    /* Strict lower AND upper bounds check `[active_ring_va .. active_ring_va + active_ring_bytes]`!
     * Ensures `hdr_page` (outside the DMM ring) NEVER triggers wild physical ADMA2 calculation! */
    if (tc->active_ring_va != NULL && tc->active_ring_bytes > 0U &&
        (uintptr_t)buf_4k_aligned >= (uintptr_t)tc->active_ring_va) {
        uintptr_t delta = (uintptr_t)buf_4k_aligned - (uintptr_t)tc->active_ring_va;
        if (delta < (uintptr_t)tc->active_ring_bytes &&
            (uintptr_t)bytes <= ((uintptr_t)tc->active_ring_bytes - delta)) {
            return v310_write_phys_adma2(&tc->fsys, hndl,
                                         tc->active_ring_pa + (uint32_t)delta, bytes);
        }
    }

    return tc->fsys.fsys_write(hndl, buf_4k_aligned, bytes);
}

static int32_t r3v310_file_write_stream(void *ctx, int fd, const void *buf, uint32_t bytes) {
    A7R3R3V310TargetCtx *tc = (A7R3R3V310TargetCtx *)ctx;
    if (!tc || fd < 0 || (uint32_t)fd >= A7R3_MAX_FSYS_HANDLES ||
        !tc->open_handles[fd] || !tc->fsys.fsys_write) {
        return -1;
    }
    return tc->fsys.fsys_write(tc->open_handles[fd], buf, bytes);
}

static int32_t r3v310_file_pwrite_header(void *ctx, int fd, uint32_t offset,
                                         const void *buf, uint32_t bytes) {
    A7R3R3V310TargetCtx *tc = (A7R3R3V310TargetCtx *)ctx;
    if (!tc || fd < 0 || (uint32_t)fd >= A7R3_MAX_FSYS_HANDLES ||
        !tc->open_handles[fd] || !tc->fsys.fsys_seek || !tc->fsys.fsys_write) {
        return -1;
    }
    void *hndl = tc->open_handles[fd];
    int64_t new_pos = 0;
    if (tc->fsys.fsys_seek(hndl, (int64_t)offset, 0, &new_pos) != 0) {
        return -1;
    }
    int32_t nw = tc->fsys.fsys_write(hndl, buf, bytes);
    if (tc->fsys.fsys_flush) {
        (void)tc->fsys.fsys_flush(hndl);
    }
    return nw;
}

static void r3v310_file_close(void *ctx, int fd) {
    A7R3R3V310TargetCtx *tc = (A7R3R3V310TargetCtx *)ctx;
    if (!tc || fd < 0 || (uint32_t)fd >= A7R3_MAX_FSYS_HANDLES || !tc->open_handles[fd]) {
        return;
    }
    void *hndl = tc->open_handles[fd];
    if (tc->fsys.fsys_flush) {
        (void)tc->fsys.fsys_flush(hndl);
    }
    if (tc->fsys.fsys_close) {
        (void)tc->fsys.fsys_close(hndl);
    }
    tc->open_handles[fd] = NULL;
}

A7R3Status a7r3_r3v310_bind_platform(A7R3PlatformOps *out_ops,
                                     A7R3R3V310TargetCtx *target_ctx,
                                     void *camaif_port5_this,
                                     const A7R3InfraFsysSymtab *fsys_syms) {
    if (!out_ops || !target_ctx) {
        return A7R3_ERR_INVALID_ARG;
    }
    v310_memzero(out_ops, sizeof(*out_ops));
    v310_memzero(target_ctx, sizeof(*target_ctx));

    target_ctx->camaif_port5_this = camaif_port5_this;
    if (fsys_syms) {
        target_ctx->fsys = *fsys_syms;
    }

    out_ops->user_ctx           = target_ctx;
    out_ops->alloc_ring_uc      = r3v310_alloc_ring_uc;
    out_ops->free_ring_uc       = r3v310_free_ring_uc;
    out_ops->mmio_write32       = r3v310_mmio_noop;
    out_ops->camaif_setup_ring  = r3v310_camaif_setup_ring;
    out_ops->camaif_enable_irq  = r3v310_camaif_enable_irq;
    out_ops->camaif_start       = r3v310_camaif_start;
    out_ops->camaif_stop        = r3v310_camaif_stop;
    out_ops->camaif_mask_irq    = r3v310_camaif_mask_irq;
    out_ops->file_open_write    = r3v310_file_open_write;
    out_ops->file_write_direct  = r3v310_file_write_direct;
    out_ops->file_write_stream  = r3v310_file_write_stream;
    out_ops->file_pwrite_header = r3v310_file_pwrite_header;
    out_ops->file_close         = r3v310_file_close;

    /* Suppress unused-function warning on host builds where ISR is not called */
    (void)v310_invalidate_consumer_cacheline;
    return A7R3_OK;
}

A7R3Status a7r3_r3v310_cave_boot_init(void *camaif_port5_this,
                                      const A7R3InfraFsysSymtab *fsys_syms) {
    A7R3Status st = a7r3_liro_producer_init(&g_a7r3_cave_ctx, camaif_port5_this);
    if (st != A7R3_OK && camaif_port5_this != NULL) {
        return st;
    }
    A7R3PlatformOps ops;
    st = a7r3_r3v310_bind_platform(&ops, &g_a7r3_cave_ctx, camaif_port5_this, fsys_syms);
    if (st != A7R3_OK) {
        return st;
    }
    return a7r3_craw_recorder_init(&g_a7r3_cave_recorder, &ops, A7R3_FSYS_SLOT1_MOUNT);
}
