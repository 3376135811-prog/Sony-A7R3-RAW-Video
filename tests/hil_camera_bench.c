/*
 * hil_camera_bench.c — Hardware-in-the-Loop (HIL) Simulator for A7R3 cRAW Recorder
 *
 * Simulates CXD90045 ("Astra") hardware subsystems on macOS / Linux:
 *   1. DmmMemPool (0x02B4) 4KB-aligned uncached (:uc) physical ring allocator
 *   2. CamRdc (0xFC098000) MMIO register file & 32-byte ARW2 block slicer
 *   3. DFECore::CamAif autonomous 3D ring DMA + Port 5 DFE_INT (0x0F) per-frame ISR
 *   4. ProISP / CODEC A 48 kHz 16-bit stereo circular LPCM DMA buffer (with wrap-around)
 *   5. ADMA2 FileWriteDirect (strictly enforcing 4096-byte buffer & length alignment!)
 *
 * License: MIT License
 */

#define _POSIX_C_SOURCE 200809L

#include <fcntl.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "../include/a7r3_craw_recorder.h"
#include "../include/a7r3_platform_r3_v310.h"

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

/* ============================================================================
 * Simulated CXD90045 Hardware State
 * ============================================================================ */

typedef struct SimAstraHw {
    /* CamRdc MMIO shadow registers (0xFC098200..0xFC09821F) */
    uint32_t camrdc_enc_mode;
    uint32_t camrdc_in_size;
    uint32_t camrdc_hcrop;
    uint32_t camrdc_out_size;
    uint32_t camrdc_stride;

    /* CamAif 3D Ring DMA state */
    uint8_t  active_drive_mode;
    uint32_t ring_pa;
    uint8_t *ring_va;
    uint32_t frame_bytes;
    uint32_t ring_frames;
    uint16_t outer_repeat;
    bool     irq_0f_enabled;
    bool     dma_running;
    uint32_t hw_dma_frame_counter;

    /* ProISP circular 48kHz stereo LPCM buffer (intentionally compact to force wraps!) */
    uint8_t *lpcm_ring;
    uint32_t lpcm_ring_bytes;
    uint32_t lpcm_hw_wp;
    uint64_t audio_sample_cursor;

    /* Telemetry, pool cap & fault-injection controls */
    uint32_t max_pool_bytes;
    uint32_t fail_after_direct_writes;
    uint32_t direct_write_calls;
    uint64_t direct_write_bytes;
    uint32_t alignment_violations;
} SimAstraHw;

static uint32_t sim_alloc_ring_uc(void *ctx, uint16_t pool_id, uint32_t bytes,
                                  uint32_t align, void **out_cpu_ptr) {
    SimAstraHw *hw = (SimAstraHw *)ctx;
    (void)pool_id;
    if (hw->max_pool_bytes > 0U && bytes > hw->max_pool_bytes) {
        return 0U;
    }
    void *mem = NULL;
    if (posix_memalign(&mem, (size_t)align, (size_t)bytes) != 0 || !mem) {
        return 0U;
    }
    memset(mem, 0, (size_t)bytes);
    *out_cpu_ptr = mem;
    hw->ring_va  = (uint8_t *)mem;
    /* Return realistic DDR1 :uc PA @ 0x80000000 (4KB aligned) */
    return (uint32_t)A7R3_DDR1_UC_PA_BASE;
}

static void sim_free_ring_uc(void *ctx, uint32_t phys_addr, void *cpu_ptr, uint32_t bytes) {
    SimAstraHw *hw = (SimAstraHw *)ctx;
    (void)phys_addr;
    (void)bytes;
    free(cpu_ptr);
    hw->ring_va = NULL;
}

static void sim_mmio_write32(void *ctx, uint32_t mmio_addr, uint32_t value) {
    SimAstraHw *hw = (SimAstraHw *)ctx;
    uint32_t off = mmio_addr - (uint32_t)A7R3_MMIO_CAMRDC_DFE0;
    switch (off) {
        case A7R3_CAMRDC_REG_ENC_MODE: hw->camrdc_enc_mode = value; break;
        case A7R3_CAMRDC_REG_IN_SIZE:  hw->camrdc_in_size  = value; break;
        case A7R3_CAMRDC_REG_HCROP:    hw->camrdc_hcrop    = value; break;
        case A7R3_CAMRDC_REG_OUT_SIZE: hw->camrdc_out_size = value; break;
        case A7R3_CAMRDC_REG_STRIDE:   hw->camrdc_stride   = value; break;
        default: break;
    }
}

static int sim_camaif_setup_ring(void *ctx, uint8_t drive_mode, uint32_t ring_pa,
                                 uint32_t frame_bytes, uint32_t ring_frames,
                                 uint16_t outer_repeat) {
    SimAstraHw *hw = (SimAstraHw *)ctx;
    /* Replicate real firmware 0x637966e4 check: KickRepeat requires numFrames >= 2 */
    if (ring_frames < 2U) {
        fprintf(stderr, "[SimCamAif] CamAif:KickRepeat is unsupported (numFrames=%u)\n", ring_frames);
        return -1;
    }
    hw->active_drive_mode    = drive_mode;
    hw->ring_pa              = ring_pa;
    hw->frame_bytes          = frame_bytes;
    hw->ring_frames          = ring_frames;
    hw->outer_repeat         = outer_repeat;
    hw->hw_dma_frame_counter = 0U;
    return 0;
}

static void sim_camaif_enable_irq(void *ctx, uint8_t dfe_irq_num) {
    SimAstraHw *hw = (SimAstraHw *)ctx;
    if (dfe_irq_num == A7R3_DFE_IRQ_PORT5_RDCW0) {
        hw->irq_0f_enabled = true;
    }
}

static int sim_camaif_start(void *ctx) {
    SimAstraHw *hw = (SimAstraHw *)ctx;
    hw->dma_running = true;
    return 0;
}

static void sim_camaif_stop(void *ctx) {
    SimAstraHw *hw = (SimAstraHw *)ctx;
    hw->dma_running = false;
}

static void sim_camaif_mask_irq(void *ctx, uint8_t dfe_irq_num) {
    SimAstraHw *hw = (SimAstraHw *)ctx;
    if (dfe_irq_num == A7R3_DFE_IRQ_PORT5_RDCW0) {
        hw->irq_0f_enabled = false;
    }
}

static int sim_file_open_write(void *ctx, const char *path) {
    (void)ctx;
    return open(path, O_CREAT | O_TRUNC | O_WRONLY, 0644);
}

static int32_t sim_file_write_direct(void *ctx, int fd, const void *buf_4k_aligned, uint32_t bytes) {
    SimAstraHw *hw = (SimAstraHw *)ctx;
    /* Enforce real RTOS FileWriteDirect / ADMA2 4096-byte page & length alignment! */
    if ((((uintptr_t)buf_4k_aligned) % 4096U) != 0U || (bytes % 4096U) != 0U) {
        hw->alignment_violations++;
        fprintf(stderr, "[SimADMA2] ALIGNMENT VIOLATION: buf=%p bytes=%u\n",
                buf_4k_aligned, bytes);
        return -1;
    }
    if (hw->fail_after_direct_writes > 0U &&
        hw->direct_write_calls >= hw->fail_after_direct_writes) {
        return -1; /* Simulated SDXC full / write-protect fault */
    }
    ssize_t nw = write(fd, buf_4k_aligned, (size_t)bytes);
    if (nw == (ssize_t)bytes) {
        hw->direct_write_calls++;
        hw->direct_write_bytes += (uint64_t)bytes;
    }
    return (int32_t)nw;
}

static int32_t sim_file_write_stream(void *ctx, int fd, const void *buf, uint32_t bytes) {
    (void)ctx;
    return (int32_t)write(fd, buf, (size_t)bytes);
}

static int32_t sim_file_pwrite_header(void *ctx, int fd, uint32_t offset,
                                      const void *buf, uint32_t bytes) {
    (void)ctx;
    return (int32_t)pwrite(fd, buf, (size_t)bytes, (off_t)offset);
}

static void sim_file_close(void *ctx, int fd) {
    (void)ctx;
    if (fd >= 0) {
        close(fd);
    }
}

static void bind_sim_ops(A7R3PlatformOps *ops, SimAstraHw *hw) {
    memset(ops, 0, sizeof(*ops));
    ops->user_ctx           = hw;
    ops->alloc_ring_uc      = sim_alloc_ring_uc;
    ops->free_ring_uc       = sim_free_ring_uc;
    ops->mmio_write32       = sim_mmio_write32;
    ops->camaif_setup_ring  = sim_camaif_setup_ring;
    ops->camaif_enable_irq  = sim_camaif_enable_irq;
    ops->camaif_start       = sim_camaif_start;
    ops->camaif_stop        = sim_camaif_stop;
    ops->camaif_mask_irq    = sim_camaif_mask_irq;
    ops->file_open_write    = sim_file_open_write;
    ops->file_write_direct  = sim_file_write_direct;
    ops->file_write_stream  = sim_file_write_stream;
    ops->file_pwrite_header = sim_file_pwrite_header;
    ops->file_close         = sim_file_close;
}

/* Push N stereo 48kHz samples (with Frame-0 1kHz sync slate pip) into circular ProISP ring */
static void sim_push_proisp_audio(SimAstraHw *hw, A7R3CrawRecorder *rec,
                                  uint32_t samples_this_frame, uint32_t pip_samples) {
    for (uint32_t i = 0; i < samples_this_frame; ++i) {
        uint64_t s_idx = hw->audio_sample_cursor++;
        int16_t pcm_lr = 0;
        if (s_idx < (uint64_t)pip_samples) {
            double env = sin(M_PI * (double)s_idx / (double)(pip_samples > 1U ? pip_samples - 1U : 1U));
            pcm_lr = (int16_t)lrint(8192.0 * env * sin(2.0 * M_PI * 1000.0 * (double)s_idx / 48000.0));
        } else {
            /* Deterministic low-level pilot tone (-60 dBFS) to verify zero sample loss on wrap */
            pcm_lr = (int16_t)((int32_t)(s_idx & 31ULL) - 16);
        }
        uint32_t off = hw->lpcm_hw_wp;
        memcpy(hw->lpcm_ring + off,      &pcm_lr, 2U);
        memcpy(hw->lpcm_ring + off + 2U, &pcm_lr, 2U);
        hw->lpcm_hw_wp = (off + 4U) % hw->lpcm_ring_bytes;
    }
    a7r3_craw_isr_audio_wp(rec, hw->lpcm_hw_wp);
}

/* ============================================================================
 * Minimal Sony Compressed .ARW (TIFF/SubIFD) Parser in Pure C
 * ============================================================================ */

typedef struct DonorArw {
    uint32_t           width;
    uint32_t           height;
    uint32_t           compression;
    uint32_t           strip_offset;
    uint32_t           strip_bytes;
    A7R3ClipCameraMeta meta;
    uint8_t           *strip_data;
} DonorArw;

static uint16_t rd_u16le(const uint8_t *b, size_t off) {
    return (uint16_t)b[off] | ((uint16_t)b[off + 1] << 8);
}

static uint32_t rd_u32le(const uint8_t *b, size_t off) {
    return (uint32_t)b[off] | ((uint32_t)b[off + 1] << 8) |
           ((uint32_t)b[off + 2] << 16) | ((uint32_t)b[off + 3] << 24);
}

static int load_donor_arw(const char *path, DonorArw *out) {
    memset(out, 0, sizeof(*out));
    a7r3_craw_default_camera_meta(&out->meta);

    FILE *fp = fopen(path, "rb");
    if (!fp) {
        fprintf(stderr, "Failed to open donor ARW: %s\n", path);
        return -1;
    }
    const size_t HDR_CAP = 1024U * 1024U;
    uint8_t *hdr = (uint8_t *)malloc(HDR_CAP);
    if (!hdr) {
        fclose(fp);
        return -1;
    }
    size_t nread = fread(hdr, 1U, HDR_CAP, fp);
    if (nread < 64U || hdr[0] != 'I' || hdr[1] != 'I' || hdr[2] != 0x2AU || hdr[3] != 0x00U) {
        free(hdr);
        fclose(fp);
        fprintf(stderr, "Not a valid little-endian Sony .ARW file: %s\n", path);
        return -1;
    }

    uint32_t ifd0_off = rd_u32le(hdr, 4U);
    if (ifd0_off < 8U || (size_t)ifd0_off > nread - 2U) {
        free(hdr);
        fclose(fp);
        return -1;
    }
    uint16_t ifd0_cnt = rd_u16le(hdr, ifd0_off);
    if ((size_t)ifd0_cnt * 12U > nread - 2U - (size_t)ifd0_off) {
        free(hdr);
        fclose(fp);
        return -1;
    }
    uint32_t sub_off = 0U;
    for (uint16_t i = 0; i < ifd0_cnt; ++i) {
        size_t e = (size_t)ifd0_off + 2U + (size_t)i * 12U;
        if (rd_u16le(hdr, e) == 0x014AU) {
            uint32_t cnt_sub = rd_u32le(hdr, e + 4U);
            uint32_t vraw    = rd_u32le(hdr, e + 8U);
            if (cnt_sub == 1U) {
                sub_off = vraw;
            } else if (cnt_sub > 1U && (size_t)vraw <= nread - 4U) {
                sub_off = rd_u32le(hdr, vraw);
            }
            break;
        }
    }
    if (sub_off < 8U || (size_t)sub_off > nread - 2U) {
        free(hdr);
        fclose(fp);
        return -1;
    }

    uint16_t sub_cnt = rd_u16le(hdr, sub_off);
    if ((size_t)sub_cnt * 12U > nread - 2U - (size_t)sub_off) {
        free(hdr);
        fclose(fp);
        return -1;
    }
    for (uint16_t i = 0; i < sub_cnt; ++i) {
        size_t e     = (size_t)sub_off + 2U + (size_t)i * 12U;
        uint16_t tag = rd_u16le(hdr, e);
        uint16_t typ = rd_u16le(hdr, e + 2U);
        uint32_t val = rd_u32le(hdr, e + 8U);
        uint32_t sv  = (typ == 3U) ? (val & 0xFFFFU) : val;
        switch (tag) {
            case 0x0100U: out->width       = sv; break;
            case 0x0101U: out->height      = sv; break;
            case 0x0103U: out->compression = val & 0xFFFFU; break;
            case 0x0111U: out->strip_offset = val; break;
            case 0x0117U: out->strip_bytes  = val; break;
            case 0xC61DU: out->meta.white_level = sv; break;
            case 0x7010U:
                if ((size_t)val <= nread - 8U) {
                    for (int k = 0; k < 4; ++k) {
                        out->meta.y_knots_7010[k] = rd_u16le(hdr, (size_t)val + (size_t)k * 2U);
                    }
                }
                break;
            case 0x7310U:
                if ((size_t)val <= nread - 8U) {
                    for (int k = 0; k < 4; ++k) {
                        out->meta.black_level[k] = rd_u16le(hdr, (size_t)val + (size_t)k * 2U);
                    }
                }
                break;
            case 0x7313U:
                if ((size_t)val <= nread - 8U) {
                    for (int k = 0; k < 4; ++k) {
                        out->meta.wb_rggb[k] = (int16_t)rd_u16le(hdr, (size_t)val + (size_t)k * 2U);
                    }
                }
                break;
            default:
                break;
        }
    }
    free(hdr);

    if (out->compression != 32767U || out->width < 2656U || out->width > 16384U ||
        (out->width % 32U) != 0U || out->height < 1536U || out->height > 16384U ||
        (out->height % 2U) != 0U || out->strip_bytes < out->width * out->height ||
        out->strip_bytes > (256UL * 1024UL * 1024UL)) {
        fclose(fp);
        fprintf(stderr, "Donor ARW must be valid Sony compressed RAW (tag 0x0103 == 32767)\n");
        return -1;
    }

    out->strip_data = (uint8_t *)malloc(out->strip_bytes);
    if (!out->strip_data) {
        fclose(fp);
        return -1;
    }
    if (fseek(fp, (long)out->strip_offset, SEEK_SET) != 0 ||
        fread(out->strip_data, 1U, out->strip_bytes, fp) != out->strip_bytes) {
        free(out->strip_data);
        out->strip_data = NULL;
        fclose(fp);
        return -1;
    }
    fclose(fp);
    return 0;
}

/* ============================================================================
 * Mock `libInfraFsys.so` + `libInfraMediaCommon.so` (`0xA0E8`) Split-OS Verifier
 * ============================================================================ */

typedef struct MockInfraFsysState {
    uint8_t *ddr1_backing;
    uint32_t ddr1_base_pa;
    uint32_t ddr1_size;
    int      fds[4];
    bool     direct_active;
    uint32_t direct_pa;
    uint32_t direct_bytes;
    uint32_t adma2_batches;
    uint32_t fail_after_adma2_batches;
} MockInfraFsysState;

static MockInfraFsysState g_mock_fsys;

static int32_t mock_fsys_open(const char *path, void **out_hndl, uint32_t mode) {
    if (!path || !out_hndl || mode != A7R3_FSYS_OPEN_MODE_CREATE_RW) return -1;
    int slot = -1;
    for (int i = 0; i < 4; ++i) {
        if (g_mock_fsys.fds[i] < 0) {
            slot = i;
            break;
        }
    }
    if (slot < 0) return -1;
    int fd = open(path, O_CREAT | O_TRUNC | O_WRONLY, 0644);
    if (fd < 0) return -1;
    g_mock_fsys.fds[slot] = fd;
    *out_hndl             = &g_mock_fsys.fds[slot];
    return 0;
}

static int32_t mock_mcmn_set_direct(uint32_t total_bytes, uint32_t align_bytes,
                                    const A7R3FsysDirectArea *area_list, uint32_t area_count,
                                    void **out_direct_buf, uint32_t *out_direct_len) {
    /* Replicate exact `libInfraMediaCommon.so @ 0xA0E8` checks! */
    if (total_bytes == 0U || total_bytes > A7R3_MCMN_MAX_DIRECT_BYTES ||
        align_bytes != A7R3_PAGE_ALIGN_BYTES || !area_list ||
        area_count == 0U || area_count > 8U || !out_direct_buf || !out_direct_len ||
        g_mock_fsys.direct_active || area_list[0].size != total_bytes) {
        return -0x7FFFFFFB; /* 0x80000005 error returned by real 0xA13C */
    }
    g_mock_fsys.direct_active = true;
    g_mock_fsys.direct_pa     = area_list[0].phys_addr;
    g_mock_fsys.direct_bytes  = total_bytes;
    /* Return real firmware synthetic non-pointer token `0x20000001` (`0xA17E..0xA186`)! */
    *out_direct_buf = (void *)(uintptr_t)0x20000001UL;
    *out_direct_len = total_bytes;
    return 0;
}

static void mock_mcmn_clear_direct(void *direct_buf) {
    if (direct_buf == (void *)(uintptr_t)0x20000001UL) {
        g_mock_fsys.direct_active = false;
    }
}

static int mock_hndl_to_fd(void *hndl) {
    int *p = (int *)hndl;
    if (!p || p < &g_mock_fsys.fds[0] || p >= &g_mock_fsys.fds[4] || *p < 0) return -1;
    return *p;
}

static int32_t mock_fsys_write(void *hndl, const void *buf, uint32_t bytes) {
    int fd = mock_hndl_to_fd(hndl);
    if (fd < 0) return -1;
    if (buf == (void *)(uintptr_t)0x20000001UL) {
        if (!g_mock_fsys.direct_active || bytes != g_mock_fsys.direct_bytes) return -1;
        if (g_mock_fsys.fail_after_adma2_batches > 0U &&
            g_mock_fsys.adma2_batches >= g_mock_fsys.fail_after_adma2_batches) {
            return -1;
        }
        if (g_mock_fsys.direct_pa < g_mock_fsys.ddr1_base_pa) return -1;
        uint32_t off = g_mock_fsys.direct_pa - g_mock_fsys.ddr1_base_pa;
        if (off + bytes > g_mock_fsys.ddr1_size) return -1;
        g_mock_fsys.adma2_batches++;
        return (int32_t)write(fd, g_mock_fsys.ddr1_backing + off, bytes);
    }
    return (int32_t)write(fd, buf, bytes);
}

static int32_t mock_fsys_seek(void *hndl, int64_t offset, int32_t whence, int64_t *out_pos) {
    int fd = mock_hndl_to_fd(hndl);
    if (fd < 0 || whence != 0) return -1;
    off_t p = lseek(fd, (off_t)offset, SEEK_SET);
    if (p < 0) return -1;
    if (out_pos) *out_pos = (int64_t)p;
    return 0;
}

static int32_t mock_fsys_flush(void *hndl) {
    return (mock_hndl_to_fd(hndl) >= 0) ? 0 : -1;
}

static int32_t mock_fsys_close(void *hndl) {
    int *p = (int *)hndl;
    if (!p || p < &g_mock_fsys.fds[0] || p >= &g_mock_fsys.fds[4] || *p < 0) return -1;
    close(*p);
    *p = -1;
    return 0;
}

/* ============================================================================
 * Automated Self-Test Suite (Exercises Presets, Tail Drain, Audio Wrap & Stall)
 * ============================================================================ */

static int run_self_tests(const char *tmp_dir) {
    printf("[HIL Self-Test] Running automated C11 in-camera recorder verification...\n");
    mkdir(tmp_dir, 0755);

    SimAstraHw hw;
    memset(&hw, 0, sizeof(hw));
    /* Deliberately small 32 KiB circular LPCM buffer so 29 frames (~232 KiB) wraps >7 times! */
    hw.lpcm_ring_bytes = 32768U;
    hw.lpcm_ring       = (uint8_t *)calloc(1U, hw.lpcm_ring_bytes);

    A7R3PlatformOps ops;
    bind_sim_ops(&ops, &hw);

    A7R3CrawRecorder rec;
    if (a7r3_craw_recorder_init(&rec, &ops, tmp_dir) != A7R3_OK) {
        fprintf(stderr, "FAIL: recorder_init\n");
        return 1;
    }
    if (a7r3_craw_attach_lpcm_ring(&rec, 0x19000000UL, hw.lpcm_ring, hw.lpcm_ring_bytes, 4096U) != A7R3_OK) {
        fprintf(stderr, "FAIL: attach_lpcm_ring\n");
        return 1;
    }
    hw.lpcm_hw_wp = 4096U;

    /* --- Test 1: 29 frames (3 x 8f batches + 5f tail) @ 2.6K 23.98p + circular audio wrap --- */
    if (a7r3_menu_set_enabled(&rec, true) != A7R3_OK ||
        a7r3_craw_on_rec_start(&rec, NULL) != A7R3_OK) {
        fprintf(stderr, "FAIL: rec_start Test 1\n");
        return 1;
    }

    if (hw.camrdc_enc_mode != 2U || hw.camrdc_out_size != ((1536UL << 16) | 2656UL)) {
        fprintf(stderr, "FAIL: CamRdc MMIO mismatch (out_size=0x%08x)\n", hw.camrdc_out_size);
        return 1;
    }

    const uint32_t kTest1Frames = 29U;
    for (uint32_t fn = 0; fn < kTest1Frames; ++fn) {
        uint32_t slot = hw.hw_dma_frame_counter % hw.ring_frames;
        memset(hw.ring_va + ((size_t)slot * hw.frame_bytes), (int)(0xA0U + fn), hw.frame_bytes);
        hw.hw_dma_frame_counter++;
        a7r3_craw_isr_frame_done(&rec);

        sim_push_proisp_audio(&hw, &rec, 2002U, 2002U);
        uint32_t flushed = 0U;
        if (a7r3_craw_writer_step(&rec, &flushed) != A7R3_OK) {
            fprintf(stderr, "FAIL: writer_step at frame %u\n", fn);
            return 1;
        }
    }

    if (a7r3_craw_on_rec_stop(&rec) != A7R3_OK) {
        fprintf(stderr, "FAIL: rec_stop Test 1\n");
        return 1;
    }
    if (rec.ctrl.written_frames != kTest1Frames || rec.ctrl.dropped_frames != 0U ||
        hw.alignment_violations != 0U || rec.ctrl.wav_data_bytes != kTest1Frames * 2002U * 4U) {
        fprintf(stderr, "FAIL: Test 1 telemetry mismatch (written=%u drop=%u align_err=%u wav=%u)\n",
                rec.ctrl.written_frames, rec.ctrl.dropped_frames,
                hw.alignment_violations, rec.ctrl.wav_data_bytes);
        return 1;
    }
    printf("  [PASS] Test 1: 29f (3x8f batch + 5f tail), 7x LPCM ring wrap, 0 ADMA2 align errors\n");

    /* --- Test 2: 3.7K Scope preset + 32-frame compact ring + simulated SD stall recovery --- */
    if (a7r3_menu_select_preset(&rec, A7R3_PRESET_37K_SCOPE_24P) != A7R3_OK ||
        a7r3_menu_set_ring_frames(&rec, A7R3_CRAW_RING_FRAMES_COMPACT) != A7R3_OK ||
        a7r3_craw_on_rec_start(&rec, NULL) != A7R3_OK) {
        fprintf(stderr, "FAIL: rec_start Test 2\n");
        return 1;
    }
    if (hw.camrdc_hcrop != ((160UL << 16) | 192UL) ||
        hw.camrdc_out_size != ((1536UL << 16) | 3680UL)) {
        fprintf(stderr, "FAIL: 3.7K CamRdc crop register mismatch\n");
        return 1;
    }

    /* Simulate extreme SD freeze: 40 frames arrive into a 32-frame ring before writer wakes! */
    for (uint32_t fn = 0; fn < 40U; ++fn) {
        uint32_t slot = hw.hw_dma_frame_counter % hw.ring_frames;
        hw.ring_va[(size_t)slot * hw.frame_bytes] = (uint8_t)fn;
        hw.hw_dma_frame_counter++;
        a7r3_craw_isr_frame_done(&rec);
    }
    if (a7r3_craw_writer_step(&rec, NULL) != A7R3_OK ||
        a7r3_craw_on_rec_stop(&rec) != A7R3_OK) {
        fprintf(stderr, "FAIL: overflow recovery failed\n");
        return 1;
    }

    char osd[96];
    a7r3_menu_format_osd_status(&rec, osd, sizeof(osd));
    if (rec.ctrl.dropped_frames != 16U || rec.ctrl.written_frames != 24U ||
        hw.alignment_violations != 0U) {
        fprintf(stderr, "FAIL: Test 2 overflow math (written=%u dropped=%u)\n",
                rec.ctrl.written_frames, rec.ctrl.dropped_frames);
        return 1;
    }
    printf("  [PASS] Test 2: 3.7K Scope (3680x1536) + 32f ring stall recovery -> \"%s\"\n", osd);

    /* --- Test 3: Real 242 MiB DDR1 :uc pool cap (`kemco.txt`) -> 64f auto-steps down to 32f --- */
    hw.max_pool_bytes = (uint32_t)A7R3_DDR1_MAIN_UC_BYTES; /* 242 MiB < 249 MiB (64f @ 2.6K) */
    if (a7r3_menu_select_preset(&rec, A7R3_PRESET_26K_16_9_24P) != A7R3_OK ||
        a7r3_menu_set_ring_frames(&rec, 64U) != A7R3_OK ||
        a7r3_craw_on_rec_start(&rec, NULL) != A7R3_OK) {
        fprintf(stderr, "FAIL: Test 3 242MiB DDR1 auto step-down failed!\n");
        return 1;
    }
    if (rec.ctrl.ring_frames != 32U || a7r3_craw_on_rec_stop(&rec) != A7R3_OK) {
        fprintf(stderr, "FAIL: Test 3 expected ring_frames=32, got %u\n", rec.ctrl.ring_frames);
        return 1;
    }
    hw.max_pool_bytes = 0U;
    printf("  [PASS] Test 3: 242 MiB DDR1 :uc ceiling -> non-blocking 64f->32f (124.5 MiB) auto step-down\n");

    /* --- Test 4: Mid-clip SD write failure circuit breaker & header salvage --- */
    hw.direct_write_calls       = 0U;
    hw.fail_after_direct_writes = 3U; /* 1 header write + 2x8f batches (16f) succeed; 3rd batch fails! */
    if (a7r3_craw_on_rec_start(&rec, NULL) != A7R3_OK) {
        fprintf(stderr, "FAIL: Test 4 start\n");
        return 1;
    }
    A7R3Status fault_st = A7R3_OK;
    for (uint32_t fn = 0; fn < 24U; ++fn) {
        hw.hw_dma_frame_counter++;
        a7r3_craw_isr_frame_done(&rec);
        fault_st = a7r3_craw_writer_step(&rec, NULL);
        if (fault_st != A7R3_OK) break;
    }
    hw.fail_after_direct_writes = 0U;
    if (fault_st != A7R3_ERR_IO_WRITE || rec.ctrl.state != (uint32_t)A7R3_REC_ERROR ||
        hw.dma_running || hw.irq_0f_enabled || hw.ring_va != NULL) {
        fprintf(stderr, "FAIL: Test 4 circuit breaker did not cleanly halt DMA & free DMM!\n");
        return 1;
    }
    /* Verify salvaged MOV00004.CRAW header on disk preserved exact 16 frames! */
    FILE *salv_fp = fopen(rec.craw_path, "rb");
    A7R3CrawHeaderV1 salv_hdr;
    memset(&salv_hdr, 0, sizeof(salv_hdr));
    if (!salv_fp || fread(&salv_hdr, 1U, sizeof(salv_hdr), salv_fp) != sizeof(salv_hdr)) {
        if (salv_fp) fclose(salv_fp);
        fprintf(stderr, "FAIL: Test 4 could not read salvaged clip header\n");
        return 1;
    }
    fclose(salv_fp);
    if (salv_hdr.total_frames != 16U) {
        fprintf(stderr, "FAIL: Test 4 salvage expected total_frames=16, got %u\n", salv_hdr.total_frames);
        return 1;
    }
    printf("  [PASS] Test 4: Mid-clip SD fault -> DMA halted, DMM freed, 16 recorded frames salvaged!\n");

    /* --- Test 5: Split-OS Linux Consumer + 6-arg SetDirectFileArea + `.WAV` wrap + salvage --- */
    memset(&g_mock_fsys, 0, sizeof(g_mock_fsys));
    for (int i = 0; i < 4; ++i) g_mock_fsys.fds[i] = -1;
    g_mock_fsys.ddr1_base_pa = (uint32_t)A7R3_DDR1_MAIN_UC_PA_BASE;
    g_mock_fsys.ddr1_size    = 16U * A7R3_CRAW_FRAME_BYTES;
    g_mock_fsys.ddr1_backing = (uint8_t *)calloc(1U, g_mock_fsys.ddr1_size);

    A7R3CrawRingCtrl shared_ctrl;
    memset(&shared_ctrl, 0, sizeof(shared_ctrl));
    shared_ctrl.magic           = A7R3_RING_CTRL_MAGIC;
    shared_ctrl.state           = (uint32_t)A7R3_REC_RUNNING;
    shared_ctrl.preset_id       = (uint32_t)A7R3_PRESET_26K_16_9_24P;
    shared_ctrl.ring_phys_base  = g_mock_fsys.ddr1_base_pa;
    shared_ctrl.frame_bytes     = A7R3_CRAW_FRAME_BYTES;
    shared_ctrl.ring_frames     = 16U;
    shared_ctrl.lpcm_ring_bytes = 16384U;
    shared_ctrl.lpcm_write_off  = 12288U;
    shared_ctrl.clip_index      = 4U;

    uint8_t *split_lpcm = (uint8_t *)calloc(1U, shared_ctrl.lpcm_ring_bytes);

    A7R3InfraFsysSymtab syms = {
        .fsys_open         = mock_fsys_open,
        .fsys_write        = mock_fsys_write,
        .fsys_seek         = mock_fsys_seek,
        .fsys_flush        = mock_fsys_flush,
        .fsys_close        = mock_fsys_close,
        .set_direct_area   = mock_mcmn_set_direct,
        .clear_direct_area = mock_mcmn_clear_direct
    };
    A7R3LinuxConsumer cons;
    if (a7r3_linux_consumer_init(&cons, &shared_ctrl, &syms, tmp_dir) != A7R3_OK ||
        a7r3_linux_consumer_attach_lpcm(&cons, split_lpcm) != A7R3_OK ||
        a7r3_linux_consumer_open_clip(&cons, NULL) != A7R3_OK) {
        fprintf(stderr, "FAIL: Test 5 consumer init/open\n");
        return 1;
    }
    for (uint32_t fn = 0; fn < 21U; ++fn) {
        shared_ctrl.write_seq      = fn + 1U;
        shared_ctrl.lpcm_write_off = (shared_ctrl.lpcm_write_off + 8008U) % shared_ctrl.lpcm_ring_bytes;
        if (a7r3_linux_consumer_step(&cons, NULL) != A7R3_OK) {
            fprintf(stderr, "FAIL: Test 5 consumer step\n");
            return 1;
        }
    }
    shared_ctrl.state = (uint32_t)A7R3_REC_STOPPING;
    if (a7r3_linux_consumer_close_clip(&cons) != A7R3_OK ||
        shared_ctrl.written_frames != 21U || g_mock_fsys.adma2_batches != 3U ||
        shared_ctrl.wav_data_bytes != 21U * 8008U || g_mock_fsys.direct_active) {
        fprintf(stderr, "FAIL: Test 5 Split-OS ADMA2/WAV mismatch (written=%u batches=%u wav=%u)\n",
                shared_ctrl.written_frames, g_mock_fsys.adma2_batches, shared_ctrl.wav_data_bytes);
        return 1;
    }
    printf("  [PASS] Test 5: Split-OS Linux consumer + 6-arg SetDirectFileArea + circular .WAV (21f)\n");

    /* --- Test 6: Pass-2 Hardware ABI Verification (DmmBlock offsets, IRQ polarity, Split-OS salvage) --- */
    if (offsetof(A7R3LiroDmmBlock, blk_handle) != 0x04U ||
        offsetof(A7R3LiroDmmBlock, num_extents) != 0x08U ||
        offsetof(A7R3LiroDmmBlock, phys_addr)   != 0x10U ||
        offsetof(A7R3LiroDmmBlock, byte_size)   != 0x14U ||
        A7R3_VMA_LIRO_DMM_FREE  != 0x63D2601BUL ||
        A7R3_MMIO_DFE_INT_ENABLE != 0xFC0A0000UL ||
        A7R3_MMIO_DFE_INT_MASK   != 0xFC0A0004UL) {
        fprintf(stderr, "FAIL: Test 6 hardware ABI constant/offset mismatch!\n");
        return 1;
    }
    g_mock_fsys.adma2_batches            = 0U;
    g_mock_fsys.fail_after_adma2_batches = 1U; /* 1st 8f batch succeeds; 2nd 8f batch fails! */
    shared_ctrl.state     = (uint32_t)A7R3_REC_RUNNING;
    shared_ctrl.write_seq = 0U;
    shared_ctrl.host_cmd  = (uint32_t)A7R3_CMD_NONE;
    if (a7r3_linux_consumer_open_clip(&cons, NULL) != A7R3_OK) {
        fprintf(stderr, "FAIL: Test 6 open_clip\n");
        return 1;
    }
    shared_ctrl.write_seq = 16U;
    if (a7r3_linux_consumer_step(&cons, NULL) != A7R3_ERR_IO_WRITE ||
        shared_ctrl.host_cmd != (uint32_t)A7R3_CMD_STOP_REC ||
        cons.craw_hndl != NULL || cons.wav_hndl != NULL) {
        fprintf(stderr, "FAIL: Test 6 Split-OS mid-clip fault handling!\n");
        return 1;
    }
    FILE *s6 = fopen(cons.craw_path, "rb");
    A7R3CrawHeaderV1 h6;
    memset(&h6, 0, sizeof(h6));
    if (!s6 || fread(&h6, 1U, sizeof(h6), s6) != sizeof(h6) || h6.total_frames != 8U) {
        if (s6) fclose(s6);
        fprintf(stderr, "FAIL: Test 6 Split-OS salvage expected 8f, got %u\n", h6.total_frames);
        return 1;
    }
    fclose(s6);
    printf("  [PASS] Test 6: Pass-2 DmmBlock (+0x10/+0x14), DmmFree (0x63D2601B), IRQ polarity & Split-OS salvage\n");

    /* --- Test 7: Pass-3 Real-Hardware VSYNC-Padded Slot Geometry, 3.75 GiB Ceiling & Corrupt ARW Fuzz --- */
    if (A7R3_DMM_RAW_POOL_ID != 0x0321U ||
        A7R3_VMA_PORT5_DESC_26K != 0x63E02DDCUL ||
        A7R3_CRAW_HW_SLOT_26K_BYTES != 4096000UL ||
        A7R3_CRAW_HW_SLOT_4K_BYTES  != 9183232UL ||
        (a7r3_craw_get_preset(A7R3_PRESET_37K_SCOPE_24P)->lcut_px % 32U) != 0U ||
        (a7r3_craw_get_preset(A7R3_PRESET_37K_SCOPE_24P)->rcut_px % 32U) != 0U) {
        fprintf(stderr, "FAIL: Test 7 Pass-3 hardware constants/alignment check failed!\n");
        return 1;
    }

    /* Verify Split-OS consumer writes exact v1.2 VSYNC slot-crop header (`4,096,000 B` slots -> `2656x1536`) */
    free(g_mock_fsys.ddr1_backing);
    g_mock_fsys.ddr1_size               = 16U * A7R3_CRAW_HW_SLOT_26K_BYTES;
    g_mock_fsys.ddr1_backing            = (uint8_t *)calloc(1U, g_mock_fsys.ddr1_size);
    g_mock_fsys.adma2_batches           = 0U;
    g_mock_fsys.fail_after_adma2_batches = 0U;
    shared_ctrl.state                   = (uint32_t)A7R3_REC_RUNNING;
    shared_ctrl.preset_id               = (uint32_t)A7R3_PRESET_26K_16_9_24P;
    shared_ctrl.frame_bytes             = A7R3_CRAW_HW_SLOT_26K_BYTES;
    shared_ctrl.safe_max_frames         = 11U; /* Exercise 3.75 GiB safe_max_frames ceiling (8f + 3f = 11f)! */
    shared_ctrl.write_seq               = 0U;
    shared_ctrl.host_cmd                = (uint32_t)A7R3_CMD_NONE;

    if (a7r3_linux_consumer_open_clip(&cons, NULL) != A7R3_OK) {
        fprintf(stderr, "FAIL: Test 7 open_clip on VSYNC-padded slots\n");
        return 1;
    }
    shared_ctrl.write_seq = 16U;
    if (a7r3_linux_consumer_step(&cons, NULL) != A7R3_ERR_CLIP_LIMIT ||
        shared_ctrl.auto_stopped_max != 1U ||
        shared_ctrl.host_cmd != (uint32_t)A7R3_CMD_STOP_REC) {
        fprintf(stderr, "FAIL: Test 7 safe_max_frames auto-stop did not trigger!\n");
        return 1;
    }
    shared_ctrl.state = (uint32_t)A7R3_REC_STOPPING;
    if (a7r3_linux_consumer_close_clip(&cons) != A7R3_OK || shared_ctrl.written_frames != 11U) {
        fprintf(stderr, "FAIL: Test 7 expected 11 capped frames, got %u\n", shared_ctrl.written_frames);
        return 1;
    }
    FILE *s7 = fopen(cons.craw_path, "rb");
    A7R3CrawHeaderV1 h7;
    memset(&h7, 0, sizeof(h7));
    if (!s7 || fread(&h7, 1U, sizeof(h7), s7) != sizeof(h7) ||
        h7.frame_bytes != 4096000UL || h7.pitch_bytes != 2656U ||
        h7.raw_lines != 1542U || h7.crop_x_px != 0U || h7.crop_y_lines != 2U ||
        h7.total_frames != 11U) {
        if (s7) fclose(s7);
        fprintf(stderr, "FAIL: Test 7 v1.2 VSYNC slot header mismatch!\n");
        return 1;
    }
    fclose(s7);
    free(split_lpcm);
    free(g_mock_fsys.ddr1_backing);

    /* Fuzz `load_donor_arw` with crafted corrupt TIFF headers (OOB IFD & 0xFFFFFFFC u32 wrap!) */
    char fuzz_path[256];
    snprintf(fuzz_path, sizeof(fuzz_path), "%s/FUZZ_BAD.ARW", tmp_dir);
    uint8_t bad_arw[128];
    memset(bad_arw, 0, sizeof(bad_arw));
    bad_arw[0] = 'I'; bad_arw[1] = 'I'; bad_arw[2] = 0x2A; bad_arw[3] = 0x00;
    /* Case A: IFD0 offset points past EOF (0x00FFFFFF) */
    uint32_t bad_off = 0x00FFFFFFUL;
    memcpy(bad_arw + 4, &bad_off, 4U);
    FILE *ffp = fopen(fuzz_path, "wb");
    if (ffp) { fwrite(bad_arw, 1U, sizeof(bad_arw), ffp); fclose(ffp); }
    DonorArw fz;
    if (load_donor_arw(fuzz_path, &fz) == 0) {
        fprintf(stderr, "FAIL: Test 7 accepted OOB IFD0 ARW!\n");
        return 1;
    }
    /* Case B: Valid IFD0 -> SubIFD with tag 0x7010 offset = 0xFFFFFFFC (32-bit +8 wrap attack!) */
    bad_off = 8U;
    memcpy(bad_arw + 4, &bad_off, 4U);
    uint16_t one = 1U, t_sub = 0x014AU, t_7010 = 0x7010U, typ_l = 4U, typ_s = 3U;
    uint32_t cnt1 = 1U, cnt4 = 4U, sub_pos = 32U, wrap_val = 0xFFFFFFFCUL;
    memcpy(bad_arw + 8,  &one,     2U);
    memcpy(bad_arw + 10, &t_sub,   2U);
    memcpy(bad_arw + 12, &typ_l,   2U);
    memcpy(bad_arw + 14, &cnt1,    4U);
    memcpy(bad_arw + 18, &sub_pos, 4U);
    memcpy(bad_arw + 32, &one,     2U);
    memcpy(bad_arw + 34, &t_7010,  2U);
    memcpy(bad_arw + 36, &typ_s,   2U);
    memcpy(bad_arw + 38, &cnt4,    4U);
    memcpy(bad_arw + 42, &wrap_val, 4U);
    ffp = fopen(fuzz_path, "wb");
    if (ffp) { fwrite(bad_arw, 1U, sizeof(bad_arw), ffp); fclose(ffp); }
    if (load_donor_arw(fuzz_path, &fz) == 0) {
        fprintf(stderr, "FAIL: Test 7 accepted wrap-around SubIFD ARW!\n");
        return 1;
    }
    unlink(fuzz_path);
    printf("  [PASS] Test 7: Pass-3 VSYNC 4KB slot geometry (4,096,000B), 3.75GiB cap & corrupt ARW fuzz\n");

    /* --- Test 8: Pass-4 IRQ-Free `AifSubDma::GetCurAddr` Ring Math & `v3.10` Preflight Guard --- */
    const uint32_t vtbl_ok[5] = {
        (uint32_t)A7R3_VMA_CAMAIF_START,
        (uint32_t)A7R3_VMA_CAMAIF_STOP_TRIG_MASK,
        (uint32_t)A7R3_VMA_CAMAIF_STOP,
        (uint32_t)A7R3_VMA_CAMAIF_NOP_SLOT3,
        (uint32_t)A7R3_VMA_CAMAIF_PREPARE_CTX
    };
    const uint16_t desc_ok[5] = { 2656U, 0U, 0U, 2656U, 1542U };
    uint32_t vtbl_bad[5];
    memcpy(vtbl_bad, vtbl_ok, sizeof(vtbl_ok));
    vtbl_bad[0] ^= 0x100U; /* Simulated ILCE-7RM3A v4.00 / non-v3.10 address shift */

    int dummy_subdma = 1;
    if (a7r3_check_v310_preflight_words((uint32_t)A7R3_VMA_CAMAIF_VTABLE, A7R3_CAMAIF_PORT5_ID,
                                        &dummy_subdma, vtbl_ok, desc_ok) != A7R3_OK ||
        a7r3_check_v310_preflight_words((uint32_t)A7R3_VMA_CAMAIF_VTABLE, A7R3_CAMAIF_PORT5_ID,
                                        &dummy_subdma, vtbl_bad, desc_ok) != A7R3_ERR_FW_MISMATCH ||
        a7r3_check_v310_preflight_words((uint32_t)A7R3_VMA_CAMAIF_VTABLE, 0x04U,
                                        &dummy_subdma, vtbl_ok, desc_ok) != A7R3_ERR_FW_MISMATCH) {
        fprintf(stderr, "FAIL: Test 8 v3.10 preflight guard check failed!\n");
        return 1;
    }

    /* Verify IRQ-free `a7r3_calc_hw_ring_delta` across mid-frame, 448B tail-pad, slot-step & 32f wrap */
    const uint32_t r_pa   = 0x80E00000UL;
    const uint32_t s_sz   = 4096000UL;
    const uint32_t raw_sz = 4095552UL;
    uint32_t last_slot    = 0U;
    uint32_t w_seq        = 0U;
    /* 1) Mid-frame 0 (2.0 MB written): 0 frames complete */
    if (a7r3_calc_hw_ring_delta(r_pa + 2000000UL, r_pa, s_sz, raw_sz, 32U, &last_slot) != 0U) {
        fprintf(stderr, "FAIL: Test 8 mid-frame false trigger!\n");
        return 1;
    }
    /* 2) Frame 0 hits exact raw_bytes (sitting inside 448B pad) -> +1f complete, AND subsequent
     *    hardware step to Slot 1 start (`r_pa + 4,096,000`) -> +0f (zero double-count!) */
    w_seq += a7r3_calc_hw_ring_delta(r_pa + raw_sz, r_pa, s_sz, raw_sz, 32U, &last_slot);
    w_seq += a7r3_calc_hw_ring_delta(r_pa + s_sz,   r_pa, s_sz, raw_sz, 32U, &last_slot);
    if (w_seq != 1U || last_slot != 1U) {
        fprintf(stderr, "FAIL: Test 8 tail-pad -> slot-boundary double count (w_seq=%u)\n", w_seq);
        return 1;
    }
    /* 3) Advance through Slot 30, then finish Slot 31 (`31*s_sz + raw_sz`) + wrap to Slot 0 (`r_pa + 128`) */
    w_seq += a7r3_calc_hw_ring_delta(r_pa + 31U * s_sz + 1024U,  r_pa, s_sz, raw_sz, 32U, &last_slot);
    w_seq += a7r3_calc_hw_ring_delta(r_pa + 31U * s_sz + raw_sz, r_pa, s_sz, raw_sz, 32U, &last_slot);
    w_seq += a7r3_calc_hw_ring_delta(r_pa + 128U,                r_pa, s_sz, raw_sz, 32U, &last_slot);
    if (w_seq != 32U || last_slot != 0U) {
        fprintf(stderr, "FAIL: Test 8 32-slot wrap math mismatch (w_seq=%u last_slot=%u)\n", w_seq, last_slot);
        return 1;
    }
    printf("  [PASS] Test 8: Pass-4 IRQ-free CurAddr (0x63CCF1A9) wrap math & ILCE-7RM3 v3.10 preflight fuse\n");

    /* Clean up temporary self-test clips */
    char pbuf[256];
    for (int ci = 1; ci <= 8; ++ci) {
        snprintf(pbuf, sizeof(pbuf), "%s/MOV0000%d.CRAW", tmp_dir, ci); unlink(pbuf);
        snprintf(pbuf, sizeof(pbuf), "%s/MOV0000%d.WAV",  tmp_dir, ci); unlink(pbuf);
    }
    free(hw.lpcm_ring);
    printf("[HIL Self-Test] ALL C11 RECORDER TESTS PASSED!\n");
    return 0;
}

/* ============================================================================
 * Real Donor .ARW Hardware-in-the-Loop Capture Session
 * ============================================================================ */

static int run_donor_capture(const char *arw_path, const char *out_dir,
                             uint32_t num_frames, A7R3CrawPresetId preset_id) {
    DonorArw donor;
    if (load_donor_arw(arw_path, &donor) != 0) {
        return 1;
    }
    mkdir(out_dir, 0755);

    SimAstraHw hw;
    memset(&hw, 0, sizeof(hw));
    hw.lpcm_ring_bytes = 65536U; /* 64 KiB circular LPCM DMA ring */
    hw.lpcm_ring       = (uint8_t *)calloc(1U, hw.lpcm_ring_bytes);

    A7R3PlatformOps ops;
    bind_sim_ops(&ops, &hw);

    A7R3CrawRecorder rec;
    if (a7r3_craw_recorder_init(&rec, &ops, out_dir) != A7R3_OK) {
        fprintf(stderr, "a7r3_craw_recorder_init failed for dir: %s\n", out_dir);
        free(donor.strip_data);
        free(hw.lpcm_ring);
        return 1;
    }
    a7r3_craw_attach_lpcm_ring(&rec, 0x19000000UL, hw.lpcm_ring, hw.lpcm_ring_bytes, 0U);
    a7r3_menu_select_preset(&rec, preset_id);
    a7r3_menu_set_enabled(&rec, true);

    const A7R3CrawPresetDesc *p = a7r3_craw_get_preset(preset_id);
    if (!p || donor.width < p->out_w || donor.height < p->out_h) {
        fprintf(stderr, "Donor ARW (%ux%u) smaller than preset (%ux%u)\n",
                donor.width, donor.height, p ? p->out_w : 0U, p ? p->out_h : 0U);
        free(donor.strip_data);
        free(hw.lpcm_ring);
        return 1;
    }

    if (a7r3_craw_on_rec_start(&rec, &donor.meta) != A7R3_OK) {
        fprintf(stderr, "a7r3_craw_on_rec_start failed\n");
        free(donor.strip_data);
        free(hw.lpcm_ring);
        return 1;
    }

    const uint32_t base_y       = ((donor.height - p->out_h) / 2U) & ~1U;
    const uint32_t max_x_blocks = (donor.width - p->out_w) / 32U;
    const uint32_t start_blk    = (max_x_blocks > num_frames) ? ((max_x_blocks - num_frames) / 2U) : 0U;

    const double exact_samples_total = ((double)num_frames * (double)p->fps_den / (double)p->fps_num) * 48000.0;
    const uint32_t pip_samples       = (uint32_t)lrint(((double)p->fps_den / (double)p->fps_num) * 48000.0);
    uint32_t audio_emitted           = 0U;

    for (uint32_t fn = 0; fn < num_frames; ++fn) {
        /* 1. Simulate CamRdc + CamAif 3D DMA writing frame into ring slot */
        uint32_t slot = hw.hw_dma_frame_counter % hw.ring_frames;
        uint8_t *dst_frame = hw.ring_va + ((size_t)slot * (size_t)p->frame_bytes);
        uint32_t x_off = ((start_blk + fn <= max_x_blocks) ? (start_blk + fn) : max_x_blocks) * 32U;
        for (uint32_t row = 0; row < p->out_h; ++row) {
            size_t s_off = (size_t)(base_y + row) * (size_t)donor.width + (size_t)x_off;
            memcpy(dst_frame + (size_t)row * (size_t)p->out_w, donor.strip_data + s_off, p->out_w);
        }
        hw.hw_dma_frame_counter++;

        /* 2. Fire Port 5 DFE_INT (0x0F) & ProISP LPCM WP interrupts */
        a7r3_craw_isr_frame_done(&rec);

        uint32_t target_audio = (uint32_t)lrint(((double)(fn + 1U) / (double)num_frames) * exact_samples_total);
        uint32_t delta_samp   = target_audio - audio_emitted;
        audio_emitted         = target_audio;
        sim_push_proisp_audio(&hw, &rec, delta_samp, pip_samples);

        /* 3. Step LIRO writer consumer task */
        uint32_t flushed = 0U;
        if (a7r3_craw_writer_step(&rec, &flushed) != A7R3_OK) {
            fprintf(stderr, "Writer step failed at frame %u\n", fn);
            break;
        }
        if (flushed > 0U) {
            char osd[96];
            a7r3_menu_format_osd_status(&rec, osd, sizeof(osd));
            printf("  [Tab7 OSD] %s\n", osd);
        }
    }

    a7r3_craw_on_rec_stop(&rec);
    printf("[HIL Capture] Saved %s (%u frames, %.2f MiB, %u ADMA2 calls, %u align errors)\n",
           rec.craw_path, rec.ctrl.written_frames,
           (double)hw.direct_write_bytes / (1024.0 * 1024.0),
           hw.direct_write_calls, hw.alignment_violations);
    printf("              Saved %s (%u stereo samples, 48kHz 16-bit)\n",
           rec.wav_path, rec.ctrl.wav_data_bytes / 4U);

    free(donor.strip_data);
    free(hw.lpcm_ring);
    return (hw.alignment_violations == 0U) ? 0 : 1;
}

int main(int argc, char **argv) {
    const char *donor_arw = NULL;
    const char *out_dir   = "./hil_out";
    uint32_t frames       = 24U;
    int preset            = 0;
    bool self_test        = false;

    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--self-test") == 0) {
            self_test = true;
        } else if (strcmp(argv[i], "--donor-arw") == 0 && i + 1 < argc) {
            donor_arw = argv[++i];
        } else if (strcmp(argv[i], "--out-dir") == 0 && i + 1 < argc) {
            out_dir = argv[++i];
        } else if (strcmp(argv[i], "--frames") == 0 && i + 1 < argc) {
            frames = (uint32_t)strtoul(argv[++i], NULL, 10);
        } else if (strcmp(argv[i], "--preset") == 0 && i + 1 < argc) {
            preset = atoi(argv[++i]);
        } else {
            fprintf(stderr,
                    "Usage: %s [--self-test] [--donor-arw DSC.ARW --out-dir DIR --frames 24 --preset 0..3]\n",
                    argv[0]);
            return 1;
        }
    }

    if (self_test) {
        int rc = run_self_tests(out_dir);
        if (rc != 0 || !donor_arw) {
            return rc;
        }
    }
    if (donor_arw) {
        return run_donor_capture(donor_arw, out_dir, frames, (A7R3CrawPresetId)preset);
    }
    return run_self_tests(out_dir);
}
