/*
 * a7r3_platform_r3_v310.c — Freestanding C11 Target Adapter for ILCE-7RM3 v3.10
 *
 * Compiles directly for CXD90045 ("Astra") ARMv7 Thumb-2 (`thumbv7-none-eabi
 * -mcpu=cortex-a9 -ffreestanding -fno-builtin`) and links cleanly into the
 * 875.7 KiB unused LIRO reserved cave (`VMA 0x647EB200` / `PA 0x047EB200`).
 *
 * License: MIT License (100% Clean-Room)
 */

#include "../include/a7r3_platform_r3_v310.h"

/* ============================================================================
 * Resident Cave Instances (Placed by `linker/a7r3_liro_cave.ld`)
 * ============================================================================ */

#if defined(__GNUC__) || defined(__clang__)
#define A7R3_SEC_HEADER __attribute__((section(".a7r3_header"), used))
#define A7R3_SEC_CTRL   __attribute__((section(".a7r3_state"), used))
#else
#define A7R3_SEC_HEADER
#define A7R3_SEC_CTRL
#endif

A7R3_SEC_CTRL A7R3CrawRecorder    g_a7r3_cave_recorder;
A7R3_SEC_CTRL A7R3R3V310TargetCtx g_a7r3_cave_ctx;

A7R3_SEC_HEADER const A7R3CaveResidentHeader g_a7r3_cave_header = {
    .magic            = A7R3_CAVE_HEADER_MAGIC,
    .abi_version      = 1U,
    .cave_vma_base    = (uint32_t)A7R3_AVCAM_VMA_CAVE_START,
    .ring_ctrl_pa     = (uint32_t)A7R3_AVCAM_PA_RING_CTRL,
    .isr_irq0f_vma    = 0U, /* Resolved at runtime or via symbol table */
    .rec_instance_vma = 0U,
    .reserved_pad     = 0U
};

static void v310_memzero(void *dst, size_t n) {
    uint8_t *p = (uint8_t *)dst;
    for (size_t i = 0; i < n; ++i) {
        p[i] = 0U;
    }
}

/* ============================================================================
 * 1. LIRO Kernel-Space Memory (`DmmAlloc` 5-arg ABI) & MMIO Callbacks
 * ============================================================================ */

static uint32_t r3v310_alloc_ring_uc(void *ctx, uint16_t pool_id, uint32_t bytes,
                                     uint32_t align, void **out_cpu_ptr) {
    A7R3R3V310TargetCtx *tc = (A7R3R3V310TargetCtx *)ctx;
    if (!tc || !out_cpu_ptr) {
        return 0U;
    }
    *out_cpu_ptr = NULL;
    v310_memzero(&tc->active_dmm_blk, sizeof(tc->active_dmm_blk));

    const a7r3_liro_dmm_alloc_fn dmm_alloc =
        (a7r3_liro_dmm_alloc_fn)(uintptr_t)A7R3_VMA_LIRO_DMM_ALLOC;
    const a7r3_liro_phys_to_virt_fn phys_to_virt =
        (a7r3_liro_phys_to_virt_fn)(uintptr_t)A7R3_VMA_LIRO_PHYS_TO_VIRT;
    const a7r3_liro_virt_to_phys_fn virt_to_phys =
        (a7r3_liro_virt_to_phys_fn)(uintptr_t)A7R3_VMA_LIRO_VIRT_TO_PHYS;

    /*
     * Verified `RawMemManager_MemPool` call @ 0x638E2DC6:
     * r0 = pool_id (0x02B4), r1 = 0 (or requested size), r2 = 1, r3 = -1, [sp] = &blk
     */
    int32_t err = dmm_alloc((uint32_t)pool_id, bytes, 1U, -1, &tc->active_dmm_blk);
    if (err != 0 || tc->active_dmm_blk.addr == 0U || tc->active_dmm_blk.byte_size < bytes) {
        return 0U;
    }

    /* Resolve both physical DMA address and CPU-accessible uncached VA */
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

    tc->active_ring_pa = pa;
    tc->active_ring_va = (uint8_t *)va;
    *out_cpu_ptr       = va;
    return pa;
}

static void r3v310_free_ring_uc(void *ctx, uint32_t phys_addr, void *cpu_ptr, uint32_t bytes) {
    A7R3R3V310TargetCtx *tc = (A7R3R3V310TargetCtx *)ctx;
    (void)phys_addr;
    (void)cpu_ptr;
    (void)bytes;
    if (!tc || tc->active_dmm_blk.blk_handle == 0U) {
        return;
    }
    const a7r3_liro_dmm_free_fn dmm_free =
        (a7r3_liro_dmm_free_fn)(uintptr_t)A7R3_VMA_LIRO_DMM_FREE;
    (void)dmm_free((uint32_t)A7R3_DMM_RAW_POOL_ID, tc->active_dmm_blk.blk_handle);
    v310_memzero(&tc->active_dmm_blk, sizeof(tc->active_dmm_blk));
    tc->active_ring_pa = 0U;
    tc->active_ring_va = NULL;
}

static void r3v310_mmio_write32(void *ctx, uint32_t mmio_addr, uint32_t value) {
    (void)ctx;
    volatile uint32_t *reg = (volatile uint32_t *)(uintptr_t)mmio_addr;
    *reg = value;
}

/* ============================================================================
 * 2. `DFECore::CamAif` (`0x64691FD0`) & `DFE_INT 0x0F` Hardware Control
 * ============================================================================ */

static int r3v310_camaif_setup_ring(void *ctx, uint8_t drive_mode, uint32_t ring_pa,
                                    uint32_t frame_bytes, uint32_t ring_frames,
                                    uint16_t outer_repeat) {
    A7R3R3V310TargetCtx *tc = (A7R3R3V310TargetCtx *)ctx;
    (void)drive_mode;
    if (!tc || !tc->camaif_port5_this || ring_frames < 2U) {
        return -1;
    }
    /* Derive width & height from CamRdc OUT_SIZE or frame_bytes */
    volatile const uint32_t *out_reg =
        (volatile const uint32_t *)(uintptr_t)(A7R3_MMIO_CAMRDC_DFE0 + A7R3_CAMRDC_REG_OUT_SIZE);
    uint32_t packed_wh = *out_reg;
    uint32_t w_bytes   = packed_wh & 0xFFFFU;
    uint32_t h_lines   = (packed_wh >> 16) & 0xFFFFU;
    if (w_bytes == 0U || h_lines == 0U || (w_bytes * h_lines) != frame_bytes) {
        w_bytes = A7R3_CRAW_WIDTH;
        h_lines = frame_bytes / A7R3_CRAW_WIDTH;
    }

    const a7r3_set_transfer_ring_fn set_ring =
        (a7r3_set_transfer_ring_fn)(uintptr_t)A7R3_VMA_SET_TRANSFER_RING;
    return (int)set_ring(tc->camaif_port5_this, ring_pa, w_bytes, h_lines,
                         ring_frames, outer_repeat);
}

static void r3v310_camaif_enable_irq(void *ctx, uint8_t dfe_irq_num) {
    (void)ctx;
    /* Clear stale pending bit in 0xFC0A0018, then unmask in 0xFC0A0004 */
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
    const a7r3_camaif_method_int_fn start_fn =
        (a7r3_camaif_method_int_fn)(uintptr_t)A7R3_VMA_CAMAIF_START;
    return (int)start_fn(tc->camaif_port5_this);
}

static void r3v310_camaif_stop(void *ctx) {
    A7R3R3V310TargetCtx *tc = (A7R3R3V310TargetCtx *)ctx;
    if (!tc || !tc->camaif_port5_this) {
        return;
    }
    const a7r3_camaif_method_void_fn stop_fn =
        (a7r3_camaif_method_void_fn)(uintptr_t)A7R3_VMA_CAMAIF_STOP;
    stop_fn(tc->camaif_port5_this);
}

static void r3v310_camaif_mask_irq(void *ctx, uint8_t dfe_irq_num) {
    (void)ctx;
    volatile uint32_t *int_msk = (volatile uint32_t *)(uintptr_t)A7R3_MMIO_DFE_INT_MASK;
    volatile uint32_t *int_clr = (volatile uint32_t *)(uintptr_t)A7R3_MMIO_DFE_INT_CLEAR;
    uint32_t mask = (1UL << (dfe_irq_num & 31U));
    *int_msk = mask;
    *int_clr = mask;
}

/* Hardware ISR handler for Port 5 `DFE_INT 0x0F` */
void a7r3_r3v310_dfe_irq0f_isr(void) {
    volatile uint32_t *int_clr = (volatile uint32_t *)(uintptr_t)A7R3_MMIO_DFE_INT_CLEAR;
    *int_clr = (1UL << A7R3_DFE_IRQ_PORT5_RDCW0);
    a7r3_craw_isr_frame_done(&g_a7r3_cave_recorder);
}

/* ============================================================================
 * 3. `/lib/libInfraFsys.so` Zero-Copy ADMA2 SDXC Callbacks (`/dev/mmca`)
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
    int32_t err = tc->fsys.fsys_open(path, &hndl, A7R3_FSYS_OPEN_MODE_CREATE_RW);
    if (err != 0 || hndl == NULL) {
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
    if ((((uintptr_t)buf_4k_aligned) % A7R3_PAGE_ALIGN_BYTES) != 0U ||
        (bytes % A7R3_PAGE_ALIGN_BYTES) != 0U) {
        return -1;
    }

    void *hndl = tc->open_handles[fd];

    /*
     * Fast path for ring-buffer frames: compute exact 32-bit physical address
     * inside Dmm 0x02B4 (`active_ring_pa + offset`) and register ADMA2 direct
     * scatter-gather descriptor via `mcmn_buf_SetDirectFileArea` (zero CPU copy!).
     */
    if (tc->fsys.set_direct_area && tc->fsys.clear_direct_area &&
        tc->active_ring_va != NULL &&
        (const uint8_t *)buf_4k_aligned >= tc->active_ring_va) {
        uintptr_t delta = (uintptr_t)((const uint8_t *)buf_4k_aligned - tc->active_ring_va);
        A7R3FsysDirectArea area;
        area.phys_addr = tc->active_ring_pa + (uint32_t)delta;
        area.size      = bytes;

        void    *direct_va  = NULL;
        uint32_t direct_len = 0U;
        if (tc->fsys.set_direct_area(1U, bytes, &area, bytes, &direct_va, &direct_len) == 0 &&
            direct_va != NULL && direct_len == bytes) {
            int32_t nw = tc->fsys.fsys_write(hndl, direct_va, direct_len);
            tc->fsys.clear_direct_area(direct_va);
            return nw;
        }
    }

    /* Fallback for the 4096-byte `hdr_page` located in cached cave RAM */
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
    /* Verified `Fsys_Seek` ABI: (hndl, int64_t offset, int32_t whence=0, &new_pos) */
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

/* ============================================================================
 * 4. Public Target Binding & Resident Cave Boot Initializer
 * ============================================================================ */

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
    out_ops->mmio_write32       = r3v310_mmio_write32;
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
    return A7R3_OK;
}

A7R3Status a7r3_r3v310_cave_boot_init(void *camaif_port5_this,
                                      const A7R3InfraFsysSymtab *fsys_syms) {
    A7R3PlatformOps ops;
    A7R3Status st = a7r3_r3v310_bind_platform(&ops, &g_a7r3_cave_ctx,
                                              camaif_port5_this, fsys_syms);
    if (st != A7R3_OK) {
        return st;
    }
    return a7r3_craw_recorder_init(&g_a7r3_cave_recorder, &ops, A7R3_FSYS_SLOT1_MOUNT);
}
