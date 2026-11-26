/*
 * a7r3_platform_r3_v310.h — Verified ILCE-7RM3 v3.10 Hardware & InfraFsys Binding Layer
 *
 * Bridges the freestanding `A7R3CrawRecorder` engine (`src/a7r3_craw_recorder.c`) to:
 *   1. LIRO (`av-cam.bin`) kernel-space primitives (`DmmAlloc` @ 0x63D260C9, `DmmFree` @
 *      0x63D26169, `VirtToPhys` @ 0x635E4999, `CamRdc` @ 0xFC098000, `DFE_INT` @ 0xFC0A0000,
 *      and `DFECore::CamAif` vtable @ 0x64691FD0).
 *   2. Userland `/lib/libInfraFsys.so` dynamic symbols (`Fsys_Open`,
 *      `mcmn_buf_SetDirectFileArea`, `Fsys_Write`, `Fsys_Seek`, `Fsys_Flush`, `Fsys_Close`)
 *      for zero-copy physical ADMA2 writes to `/dev/mmca` (Slot 1 UHS-II SDXC).
 *
 * License: MIT License (100% Clean-Room)
 */

#ifndef A7R3_PLATFORM_R3_V310_H
#define A7R3_PLATFORM_R3_V310_H

#include <stdint.h>
#include "a7r3_craw_recorder.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ============================================================================
 * 1. Exact ARMv7 Thumb-2 AAPCS Function Pointer Typedefs (Verified Report 09)
 * ============================================================================ */

/* LIRO DmmAlloc (0x63D260C9) & DmmFree (0x63D26169) */
typedef int32_t  (*a7r3_liro_dmm_alloc_fn)(uint32_t pool_id, uint32_t size,
                                           uint32_t mode, int32_t timeout,
                                           A7R3LiroDmmBlock *out_blk);
typedef int32_t  (*a7r3_liro_dmm_free_fn)(uint32_t pool_id, uint16_t blk_handle);
typedef void    *(*a7r3_liro_phys_to_virt_fn)(uint32_t phys_addr);
typedef uint32_t (*a7r3_liro_virt_to_phys_fn)(const void *virt_addr);

/* DFECore::CamAif (vtable @ 0x64691FD0) & SetTransferRing (0x63CD042B) */
typedef void     (*a7r3_camaif_method_void_fn)(void *camaif_this);
typedef int32_t  (*a7r3_camaif_method_int_fn)(void *camaif_this);
typedef int32_t  (*a7r3_set_transfer_ring_fn)(void *camaif_this, uint32_t ring_pa,
                                              uint32_t width_bytes, uint32_t height,
                                              uint32_t ring_frames, uint16_t outer_repeat);

/* `/lib/libInfraFsys.so` dynamic symbol signatures (resolved via `dlsym` in `im.elf`) */
typedef int32_t  (*a7r3_fsys_open_fn)(const char *path, void **out_hndl, uint32_t mode);
typedef int32_t  (*a7r3_fsys_write_fn)(void *hndl, const void *buf, uint32_t bytes);
typedef int32_t  (*a7r3_fsys_seek_fn)(void *hndl, int64_t offset,
                                      int32_t whence, int64_t *out_new_pos);
typedef int32_t  (*a7r3_fsys_flush_fn)(void *hndl);
typedef int32_t  (*a7r3_fsys_close_fn)(void *hndl);
typedef int32_t  (*a7r3_mcmn_set_direct_area_fn)(uint32_t area_count,
                                                 uint32_t max_bytes,
                                                 const A7R3FsysDirectArea *area_list,
                                                 uint32_t total_bytes,
                                                 void **out_direct_buf,
                                                 uint32_t *out_direct_len);
typedef void     (*a7r3_mcmn_clear_direct_area_fn)(void *direct_buf);

/* Symbol table populated once in `im.elf` via `dlsym(RTLD_DEFAULT, ...)` */
typedef struct A7R3InfraFsysSymtab {
    a7r3_fsys_open_fn             fsys_open;
    a7r3_fsys_write_fn            fsys_write;
    a7r3_fsys_seek_fn             fsys_seek;
    a7r3_fsys_flush_fn            fsys_flush;
    a7r3_fsys_close_fn            fsys_close;
    a7r3_mcmn_set_direct_area_fn  set_direct_area;
    a7r3_mcmn_clear_direct_area_fn clear_direct_area;
} A7R3InfraFsysSymtab;

/* Open file slot table mapping integer fd (0..3) -> opaque `Fsys` void* handle */
#define A7R3_MAX_FSYS_HANDLES 4U

typedef struct A7R3R3V310TargetCtx {
    /* Live runtime object pointer for `DFECore::CamAif` Port 5 instance */
    void               *camaif_port5_this;

    /* Active DMM block metadata for clean `DmmFree(0x02B4, blk_handle)` at stop */
    A7R3LiroDmmBlock    active_dmm_blk;
    uint32_t            active_ring_pa;
    uint8_t            *active_ring_va;
    uint32_t            header_staging_pa;

    /* Bound `libInfraFsys.so` dispatch table & handle slots */
    A7R3InfraFsysSymtab fsys;
    void               *open_handles[A7R3_MAX_FSYS_HANDLES];
} A7R3R3V310TargetCtx;

/* ============================================================================
 * 2. Deterministic Resident Cave Header (`PA 0x047EB200` / `VMA 0x647EB200`)
 * ============================================================================ */

#define A7R3_CAVE_HEADER_MAGIC 0x31444F4D33523741ULL /* "A7R3MOD1" little-endian */

typedef struct A7R3CaveResidentHeader {
    uint64_t magic;              /* +0x00: "A7R3MOD1" */
    uint32_t abi_version;        /* +0x08: 1 */
    uint32_t cave_vma_base;      /* +0x0C: 0x647EB200 */
    uint32_t ring_ctrl_pa;       /* +0x10: 0x047EB220 */
    uint32_t isr_irq0f_vma;      /* +0x14: Thumb VMA of a7r3_r3v310_dfe_irq0f_isr */
    uint32_t rec_instance_vma;   /* +0x18: VMA of g_a7r3_cave_recorder */
    uint32_t reserved_pad;       /* +0x1C: Aligns `g_a7r3_cave_recorder.ctrl` to +0x20! */
} A7R3CaveResidentHeader;

#if defined(__STDC_VERSION__) && (__STDC_VERSION__ >= 201112L)
_Static_assert(sizeof(A7R3CaveResidentHeader) == 32,
               "A7R3CaveResidentHeader must be 32 bytes so RingCtrl lands at +0x20");
#endif

/* Bind `A7R3PlatformOps` to verified ILCE-7RM3 v3.10 LIRO + InfraFsys targets */
A7R3Status a7r3_r3v310_bind_platform(A7R3PlatformOps *out_ops,
                                     A7R3R3V310TargetCtx *target_ctx,
                                     void *camaif_port5_this,
                                     const A7R3InfraFsysSymtab *fsys_syms);

/* Hardware ISR entry point for Port 5 `DFE_INT 0x0F` (clears 0xFC0A0018 & bumps write_seq) */
void a7r3_r3v310_dfe_irq0f_isr(void);

/* Initialize the global resident cave recorder at `VMA 0x647EB200` */
A7R3Status a7r3_r3v310_cave_boot_init(void *camaif_port5_this,
                                      const A7R3InfraFsysSymtab *fsys_syms);

#ifdef __cplusplus
}
#endif

#endif /* A7R3_PLATFORM_R3_V310_H */
