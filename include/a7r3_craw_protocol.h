/*
 * a7r3_craw_protocol.h — Shared Clean-Room ABI & Hardware Protocol Header
 * Target: Sony α7R III (ILCE-7RM3) Firmware v3.10 ("171H" / CXD90045 "Astra")
 * License: MIT License (Zero Sony proprietary code or firmware bytes)
 *
 * Defines the byte-exact 4096B `A7R3CRAW` v1 stream container header,
 * standard 48 kHz 16-bit 2ch Broadcast/RIFF `.WAV` header, lock-free 64-frame
 * SPSC ring-buffer control block, and verified v3.10 interoperability addresses
 * shared between the in-camera recorder state machine and host CinemaDNG unpacker.
 */

#ifndef A7R3_CRAW_PROTOCOL_H
#define A7R3_CRAW_PROTOCOL_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ============================================================================
 * 1. Verified ILCE-7RM3 v3.10 Memory & Hardware Interoperability Constants
 * ============================================================================ */

/* Linear kernel address translation (arch/arm/mach-cxd900x0/adrs_conv.c) */
#define A7R3_VA_DDR0_OFFSET          0x60000000UL
#define A7R3_VMA_TO_PA(vma)          ((uint32_t)((uint32_t)(vma) - A7R3_VA_DDR0_OFFSET))
#define A7R3_PA_TO_VMA(pa)           ((uint32_t)((uint32_t)(pa)  + A7R3_VA_DDR0_OFFSET))

/* LIRO (av-cam.bin) memory bounds from kemco.txt & ORIL header (+0xb8..+0xd4) */
#define A7R3_AVCAM_VMA_BASE          0x635C6000UL  /* PA: 0x035C6000 */
#define A7R3_AVCAM_VMA_DATA          0x6466E500UL  /* PA: 0x0466E500 (size 0xB8FF8) */
#define A7R3_AVCAM_VMA_GOT           0x64727500UL  /* PA: 0x04727500 (writable GOT) */
#define A7R3_AVCAM_VMA_TAIL          0x647EB100UL  /* PA: 0x047EB100 (end of .bss)  */
#define A7R3_AVCAM_VMA_CAVE_START    0x647EB200UL  /* PA: 0x047EB200 (875 KiB free) */
#define A7R3_AVCAM_VMA_LIMIT         0x648C5FFCUL  /* PA: 0x048C5FFC (memrsv limit) */

/* Uncached (:uc) high-speed DMA pools from kemco.txt & DmmConfig.bin */
#define A7R3_DDR0_UC_PA_BASE         0x18800000UL  /* 632 MiB uncached DDR0 */
#define A7R3_DDR1_UC_PA_BASE         0x80000000UL  /* Up to 1 GiB uncached DDR1 */
#define A7R3_DMM_RAW_POOL_ID         0x02B4U       /* MemQue main RAW ring pool */

/* Front-end Sensor (IMX251) & DFE / CamRdc / CamAif VMA & MMIO addresses */
#define A7R3_DRIVEMODE_26K_NTSC      0x17U         /* 2656x1542 @ 23.976/29.97/59.94p */
#define A7R3_DRIVEMODE_26K_PAL       0x18U         /* 2656x1542 @ 25.00/50.00p */
#define A7R3_VMA_SGCPARAM_26K        0x646C5FF4UL  /* text_off 0x10FFFF4 */
#define A7R3_VMA_PORT5_DESC_26K      0x63DF2DDCUL  /* text_off 0x083CDDC (encType=2) */
#define A7R3_MMIO_CAMRDC_DFE0        0xFC098000UL  /* DFE0 CamRdc base (+0x200+ch*0x80) */

/* DFECore::CamAif vtable (VMA 0x64691FD0) & key methods */
#define A7R3_VMA_CAMAIF_VTABLE       0x64691FD0UL  /* PA: 0x04691FD0 */
#define A7R3_VMA_CAMAIF_MASK_IRQ     0x63CD0371UL  /* slot 0 (+0x00): Mask DFE_INT */
#define A7R3_VMA_CAMAIF_ENABLE_IRQ   0x63CD031FUL  /* slot 1 (+0x04): Enable IRQ 0x0F */
#define A7R3_VMA_CAMAIF_STOP         0x63CD02AFUL  /* slot 2 (+0x08): Stop sub-DMA */
#define A7R3_VMA_CAMAIF_START        0x637966E5UL  /* slot 4 (+0x10): Start 3D ring */
#define A7R3_VMA_SET_TRANSFER_RING   0x63CD042BUL  /* 0xffff auto-wrap 3D DMA setup */
#define A7R3_DFE_IRQ_PORT5_RDCW0     0x0FU         /* Fired once per completed RAW frame */

/* Storage & Audio LPCM ring interoperability addresses */
#define A7R3_VMA_DMM_ALLOC           0x63D260C9UL  /* text_off 0x7600C8 */
#define A7R3_VMA_FILE_OPEN           0x63914885UL  /* text_off 0x34E884 */
#define A7R3_VMA_FILE_WRITE_DIRECT   0x639149C9UL  /* text_off 0x34E9C8 (ADMA2 zero-copy) */
#define A7R3_VMA_SEQ_MOVIE_SETPARAM  0x63936DF9UL  /* Sequence_Movie REC setup (0x370DF8) */
#define A7R3_VMA_CODECA_START_LOG    0x63679A51UL  /* Reads [r6+4]=lpcm_start, [r6+8]=size */

/* ============================================================================
 * 2. Plan-A 2.6K (2656 x 1536) 4KB-Aligned Stream Geometry
 * ============================================================================ */

#define A7R3_CRAW_WIDTH              2656U
#define A7R3_CRAW_HEIGHT             1536U         /* 996 * 4096 B exact page alignment */
#define A7R3_CRAW_ENC_TYPE           2U            /* 8 bit/px (1 Byte/px) Sony ARW2 */
#define A7R3_CRAW_FRAME_BYTES        (A7R3_CRAW_WIDTH * A7R3_CRAW_HEIGHT) /* 4,079,616 B */
#define A7R3_CRAW_RING_FRAMES        64U           /* 249.0 MiB ring (~2.67s @ 23.976p) */
#define A7R3_CRAW_BATCH_FRAMES       8U            /* 31.125 MiB per FileWriteDirect call */
#define A7R3_CRAW_HEADER_BYTES       4096U

#define A7R3_AUDIO_SAMPLE_RATE       48000U        /* Native ProISP / XAVC LPCM rate */
#define A7R3_AUDIO_CHANNELS          2U            /* Stereo interleaved L/R */
#define A7R3_AUDIO_BITS              16U           /* S16LE PCM (192,000 Bytes/sec) */

/* ============================================================================
 * 3. `A7R3CRAW` v1 4096-Byte Self-Contained File Header (Little-Endian)
 * ============================================================================ */

#pragma pack(push, 1)

typedef struct A7R3CrawHeaderV1 {
    char     magic[8];             /* +0x00: "A7R3CRAW" */
    uint32_t version;              /* +0x08: 1 */
    uint32_t enc_type;             /* +0x0C: 2 (Sony 8 bit/px ARW2 cRAW) */
    uint16_t width;                /* +0x10: 2656 */
    uint16_t height;               /* +0x12: 1536 */
    uint32_t frame_bytes;          /* +0x14: 4,079,616 (0x003E4000) */
    uint32_t fps_num;              /* +0x18: 24000 (or 25000 / 30000 / 60000) */
    uint32_t fps_den;              /* +0x1C: 1001  (or 1000) */
    uint32_t iso;                  /* +0x20: e.g. 400 / 800 / 3200 */
    uint32_t shutter_den;          /* +0x24: e.g. 48 / 50 (1/50s) */
    uint16_t y_knots_7010[4];      /* +0x28: SubIFD 0x7010 companding knots */
    uint16_t black_level[4];       /* +0x30: SubIFD 0x7310 RGGB black (512) */
    uint32_t white_level;          /* +0x38: SubIFD 0xC61D white clip (16383) */
    int16_t  wb_rggb[4];           /* +0x3C: SubIFD 0x7313 RGGB gains (1024=1.0) */
    /* v1.1 backwards-compatible sync-audio & clip tail metadata (+0x44..+0x4F) */
    uint32_t audio_rate_hz;        /* +0x44: 48000 (0 if no companion .WAV) */
    uint16_t audio_channels;       /* +0x48: 2 */
    uint16_t audio_bits;           /* +0x4A: 16 */
    uint32_t total_frames;         /* +0x4C: Recorded frame count (0 if streaming) */
    uint8_t  reserved[4016];       /* +0x50..0xFFF: Pad to exact 4096B sector */
} A7R3CrawHeaderV1;

/* Standard 44-byte RIFF WAVE header for companion MOVxxxxx.WAV */
typedef struct A7R3WavHeader44 {
    char     riff_id[4];           /* "RIFF" */
    uint32_t riff_size;            /* 36 + data_bytes */
    char     wave_id[4];           /* "WAVE" */
    char     fmt_id[4];            /* "fmt " */
    uint32_t fmt_size;             /* 16 */
    uint16_t audio_format;         /* 1 = PCM */
    uint16_t num_channels;         /* 2 */
    uint32_t sample_rate;          /* 48000 */
    uint32_t byte_rate;            /* 192000 */
    uint16_t block_align;          /* 4 */
    uint16_t bits_per_sample;      /* 16 */
    char     data_id[4];           /* "data" */
    uint32_t data_bytes;           /* Total PCM payload bytes */
} A7R3WavHeader44;

#pragma pack(pop)

#if defined(__STDC_VERSION__) && (__STDC_VERSION__ >= 201112L)
_Static_assert(sizeof(A7R3CrawHeaderV1) == 4096, "A7R3CrawHeaderV1 must be 4096 bytes");
_Static_assert(sizeof(A7R3WavHeader44)  == 44,   "A7R3WavHeader44 must be 44 bytes");
#endif

/* ============================================================================
 * 4. Lock-Free SPSC Ring-Buffer & Recorder State Machine Control Block
 *    (Placed in shared uncached RAM or LIRO tail cave PA 0x047EB200)
 * ============================================================================ */

typedef enum A7R3RecState {
    A7R3_REC_IDLE      = 0,
    A7R3_REC_ARMED     = 1,  /* Enabled in Tab 7 menu; waiting for MOVIE button */
    A7R3_REC_STARTING  = 2,  /* Allocating Dmm 0x2B4 & writing 4KB A7R3CRAW header */
    A7R3_REC_RUNNING   = 3,  /* CamAif 0xffff 3D DMA active; consumer flushing 8f */
    A7R3_REC_STOPPING  = 4,  /* Draining remaining ring frames & patching WAV size */
    A7R3_REC_ERROR     = 5   /* Overflow or media full; clean abort */
} A7R3RecState;

typedef struct A7R3CrawRingCtrl {
    volatile uint32_t magic;            /* 0x43524157 ("CRAW") */
    volatile uint32_t state;            /* A7R3RecState */
    uint32_t          ring_phys_base;   /* Uncached PA from Dmm 0x2B4 (4KB aligned) */
    uint32_t          frame_bytes;      /* 4,079,616 (0x003E4000) */
    uint32_t          ring_frames;      /* 64 */
    volatile uint32_t write_seq;        /* Incremented in Port 5 DFE_INT (0x0F) ISR */
    volatile uint32_t read_seq;         /* Incremented by FileWriteDirect writer task */
    volatile uint32_t dropped_frames;   /* Non-zero if (write_seq - read_seq) > 64 */
    uint32_t          lpcm_phys_base;   /* CODEC A audio_lpcm_start (+0x04) */
    uint32_t          lpcm_ring_bytes;  /* CODEC A audio_lpcm_size  (+0x08) */
    volatile uint32_t lpcm_write_off;   /* Updated via AUDIO_ENC_SET_LPCM_WP */
    volatile uint32_t lpcm_read_off;    /* Flushed to companion MOVxxxxx.WAV */
    uint32_t          clip_index;       /* Increments MOV00001.CRAW / MOV00001.WAV */
} A7R3CrawRingCtrl;

#ifdef __cplusplus
}
#endif

#endif /* A7R3_CRAW_PROTOCOL_H */
