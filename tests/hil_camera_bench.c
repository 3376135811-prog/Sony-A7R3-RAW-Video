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

    /* Telemetry & strict alignment counters */
    uint32_t direct_write_calls;
    uint64_t direct_write_bytes;
    uint32_t alignment_violations;
} SimAstraHw;

static uint32_t sim_alloc_ring_uc(void *ctx, uint16_t pool_id, uint32_t bytes,
                                  uint32_t align, void **out_cpu_ptr) {
    SimAstraHw *hw = (SimAstraHw *)ctx;
    (void)pool_id;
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
    if (nread < 64U || hdr[0] != 'I' || hdr[1] != 'I') {
        free(hdr);
        fclose(fp);
        fprintf(stderr, "Not a valid little-endian Sony .ARW file: %s\n", path);
        return -1;
    }

    uint32_t ifd0_off = rd_u32le(hdr, 4U);
    uint16_t ifd0_cnt = rd_u16le(hdr, ifd0_off);
    uint32_t sub_off  = 0U;
    for (uint16_t i = 0; i < ifd0_cnt; ++i) {
        size_t e = (size_t)ifd0_off + 2U + (size_t)i * 12U;
        if (rd_u16le(hdr, e) == 0x014AU) {
            sub_off = rd_u32le(hdr, e + 8U);
            break;
        }
    }
    if (sub_off == 0U || sub_off + 2U >= nread) {
        free(hdr);
        fclose(fp);
        return -1;
    }

    uint16_t sub_cnt = rd_u16le(hdr, sub_off);
    for (uint16_t i = 0; i < sub_cnt; ++i) {
        size_t e     = (size_t)sub_off + 2U + (size_t)i * 12U;
        uint16_t tag = rd_u16le(hdr, e);
        uint32_t val = rd_u32le(hdr, e + 8U);
        switch (tag) {
            case 0x0100U: out->width       = val; break;
            case 0x0101U: out->height      = val; break;
            case 0x0103U: out->compression = val & 0xFFFFU; break;
            case 0x0111U: out->strip_offset = val; break;
            case 0x0117U: out->strip_bytes  = val; break;
            case 0xC61DU: out->meta.white_level = val & 0xFFFFU; break;
            case 0x7010U:
                if (val + 8U <= nread) {
                    for (int k = 0; k < 4; ++k) {
                        out->meta.y_knots_7010[k] = rd_u16le(hdr, val + (size_t)k * 2U);
                    }
                }
                break;
            case 0x7310U:
                if (val + 8U <= nread) {
                    for (int k = 0; k < 4; ++k) {
                        out->meta.black_level[k] = rd_u16le(hdr, val + (size_t)k * 2U);
                    }
                }
                break;
            case 0x7313U:
                if (val + 8U <= nread) {
                    for (int k = 0; k < 4; ++k) {
                        out->meta.wb_rggb[k] = (int16_t)rd_u16le(hdr, val + (size_t)k * 2U);
                    }
                }
                break;
            default:
                break;
        }
    }
    free(hdr);

    if (out->compression != 32767U || out->strip_bytes == 0U) {
        fclose(fp);
        fprintf(stderr, "Donor ARW must be Sony compressed RAW (tag 0x0103 == 32767)\n");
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
    if (hw.camrdc_hcrop != ((176UL << 16) | 176UL) ||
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

    /* Clean up temporary self-test clips */
    char pbuf[128];
    snprintf(pbuf, sizeof(pbuf), "%s/MOV00001.CRAW", tmp_dir); unlink(pbuf);
    snprintf(pbuf, sizeof(pbuf), "%s/MOV00001.WAV",  tmp_dir); unlink(pbuf);
    snprintf(pbuf, sizeof(pbuf), "%s/MOV00002.CRAW", tmp_dir); unlink(pbuf);
    snprintf(pbuf, sizeof(pbuf), "%s/MOV00002.WAV",  tmp_dir); unlink(pbuf);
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
