/*
 * a7r3_tab7_addon.c — Clean-Room Linux `im.elf` Consumer Worker & Tab 7 Page 2 Router
 *
 * Compiles cleanly both as:
 *   1. Host POSIX C11 library (macOS / Linux ASan, UBSan, and multi-threaded TSan tests)
 *   2. Freestanding ARMv7 PIC shared-library object (`-mcpu=cortex-a9 -mthumb -fPIC
 *      -mfloat-abi=soft -mfpu=none -mno-unaligned-access -Wl,-z,nocombreloc`) for
 *      Sony ILCE-7RM3 Firmware v3.10 (`glibc 2.11.2`, zero NEON, `<256B` stack frames).
 *
 * License: MIT License (100% Clean-Room)
 */

#if !defined(__arm__) || !defined(A7R3_FREESTANDING_BUILD)
#if defined(__APPLE__)
#define _DARWIN_C_SOURCE 1
#else
#define _GNU_SOURCE 1
#endif
#define _POSIX_C_SOURCE 200809L
#include <dlfcn.h>
#include <fcntl.h>
#include <pthread.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>
#endif

#include "../include/a7r3_tab7_addon.h"

#if defined(__GNUC__) || defined(__clang__)
#define TAB7_LOAD_ACQ(ptr)       __atomic_load_n((ptr), __ATOMIC_ACQUIRE)
#define TAB7_STORE_REL(ptr, val) __atomic_store_n((ptr), (val), __ATOMIC_RELEASE)
#else
#define TAB7_LOAD_ACQ(ptr)       (*(ptr))
#define TAB7_STORE_REL(ptr, val) (*(ptr) = (val))
#endif

/* Minimal freestanding helpers (zero libc string/math dependencies, zero NEON) */
static void tab7_memzero(void *dst, size_t n) {
    uint8_t *p = (uint8_t *)dst;
    for (size_t i = 0U; i < n; ++i) {
        p[i] = 0U;
    }
}

static uint32_t tab7_idx_to_ring_frames(uint32_t idx) {
    if (idx == 0U) return 64U;
    if (idx == 1U) return 32U;
    return 16U;
}

static uint32_t tab7_ring_frames_to_idx(uint32_t rf) {
    if (rf >= 64U) return 0U;
    if (rf >= 32U) return 1U;
    return 2U;
}

/* ============================================================================
 * 1. Core Initialization & Single-Step Consumer State Machine
 * ============================================================================ */

A7R3Status a7r3_tab7_addon_init(A7R3Tab7Addon *addon,
                                A7R3CrawRingCtrl *mapped_ctrl,
                                const A7R3InfraFsysSymtab *fsys_syms,
                                const void *lpcm_user_va,
                                const char *media_dir) {
    if (!addon || !mapped_ctrl || !fsys_syms) {
        return A7R3_ERR_INVALID_ARG;
    }
    const char *target_dir = (media_dir && media_dir[0] != '\0')
                                 ? media_dir
                                 : A7R3_FSYS_SLOT1_MOUNT;
    /* Reject camera NAND flash paths (`/tmp` = `nflasha2`, `/usr`, `/etc`, `/dev/nflash*`)
     * on real ARM hardware while allowing `/tmp_bt` (`tmpfs` RAM) and SD drives! */
#if defined(__arm__)
    if (a7r3_is_forbidden_camera_flash_path(target_dir)) {
        return A7R3_ERR_INVALID_ARG;
    }
#endif

    tab7_memzero(addon, sizeof(*addon));
    addon->devmem_fd = -1;

    A7R3Status st = a7r3_linux_consumer_init(&addon->consumer, mapped_ctrl, fsys_syms, target_dir);
    if (st != A7R3_OK) {
        return st;
    }
    if (lpcm_user_va != NULL) {
        (void)a7r3_linux_consumer_attach_lpcm(&addon->consumer, lpcm_user_va);
    }

    addon->ctrl = mapped_ctrl;
    a7r3_craw_default_camera_meta(&addon->clip_meta);

    uint32_t cur_st = TAB7_LOAD_ACQ(&mapped_ctrl->state);
    uint32_t cur_p  = TAB7_LOAD_ACQ(&mapped_ctrl->preset_id);
    uint32_t cur_rf = TAB7_LOAD_ACQ(&mapped_ctrl->ring_frames);

    addon->enabled_ui       = (cur_st != (uint32_t)A7R3_REC_IDLE &&
                               cur_st != (uint32_t)A7R3_REC_QUARANTINED) ? 1U : 0U;
    addon->preset_idx       = (cur_p < (uint32_t)A7R3_PRESET_COUNT) ? cur_p : 0U;
    addon->ring_choice_idx  = tab7_ring_frames_to_idx(cur_rf ? cur_rf : 32U);
    addon->wav_sync_enabled = 1U;

    TAB7_STORE_REL(&mapped_ctrl->req_preset_id,   addon->preset_idx);
    TAB7_STORE_REL(&mapped_ctrl->req_ring_frames, tab7_idx_to_ring_frames(addon->ring_choice_idx));
    return A7R3_OK;
}

A7R3Status a7r3_tab7_addon_worker_step(A7R3Tab7Addon *addon, uint32_t *out_flushed_frames) {
    if (out_flushed_frames) {
        *out_flushed_frames = 0U;
    }
    if (!addon || !addon->ctrl) {
        return A7R3_ERR_INVALID_ARG;
    }

    A7R3CrawRingCtrl *ctrl = addon->ctrl;
    uint32_t prod_st       = TAB7_LOAD_ACQ(&ctrl->state);

    /* Fail-Closed Quarantine: never attempt further SD or ring operations if DMA is quarantined */
    if (prod_st == (uint32_t)A7R3_REC_QUARANTINED) {
        TAB7_STORE_REL(&addon->rec_requested, 0U);
        TAB7_STORE_REL(&addon->enabled_ui,    0U);
        return A7R3_ERR_BAD_STATE;
    }

    if (prod_st == (uint32_t)A7R3_REC_RUNNING) {
        if (!addon->clip_open && TAB7_LOAD_ACQ(&addon->rec_requested) != 0U) {
            A7R3ClipCameraMeta meta_snap = addon->clip_meta;
            meta_snap.record_wav_sync    = (TAB7_LOAD_ACQ(&addon->wav_sync_enabled) != 0U);
            A7R3Status oc = a7r3_linux_consumer_open_clip(&addon->consumer, &meta_snap);
            if (oc == A7R3_OK) {
                addon->clip_open = true;
            } else {
                /* `open_clip` already posted `CMD_STOP_REC` + `REC_ERROR` to `LIRO`! */
                TAB7_STORE_REL(&addon->rec_requested, 0U);
                return oc;
            }
        }
        if (addon->clip_open) {
            A7R3Status sc = a7r3_linux_consumer_step(&addon->consumer, out_flushed_frames);
            if (sc == A7R3_ERR_IO_WRITE) {
                /* Mid-clip SD fault already salvaged headers, closed files & signaled STOP_REC */
                addon->clip_open = false;
                TAB7_STORE_REL(&addon->rec_requested, 0U);
                return sc;
            }
            if (sc == A7R3_ERR_CLIP_LIMIT) {
                /* Hit 3.75 GiB safe ceiling; `step` posted `CMD_STOP_REC` -> wait for `STOPPING` */
                return A7R3_OK;
            }
            return sc;
        }
        return A7R3_OK;
    }

    if (prod_st == (uint32_t)A7R3_REC_STOPPING || prod_st == (uint32_t)A7R3_REC_ERROR) {
        if (addon->clip_open) {
            A7R3Status cc = a7r3_linux_consumer_close_clip(&addon->consumer);
            addon->clip_open = false;
            TAB7_STORE_REL(&addon->rec_requested, 0U);
            return cc;
        }
    }

    return A7R3_OK;
}

/* ============================================================================
 * 2. Native Tab 7 Page 2 (`proc_id 0x7F07..0x7F0A`) & Movie Button Router
 * ============================================================================ */

bool a7r3_tab7_owns_proc_id(uint32_t proc_id) {
    return (proc_id >= A7R3_TAB7_PROC_ENABLE && proc_id <= A7R3_TAB7_PROC_WAV_SYNC);
}

static bool tab7_is_busy_recording(const A7R3Tab7Addon *addon) {
    if (!addon || !addon->ctrl) return true;
    uint32_t st = TAB7_LOAD_ACQ(&addon->ctrl->state);
    return (st == (uint32_t)A7R3_REC_STARTING ||
            st == (uint32_t)A7R3_REC_RUNNING  ||
            st == (uint32_t)A7R3_REC_STOPPING ||
            st == (uint32_t)A7R3_REC_QUARANTINED ||
            TAB7_LOAD_ACQ(&addon->rec_requested) != 0U);
}

int32_t a7r3_tab7_is_grayout(const A7R3Tab7Addon *addon, uint32_t proc_id) {
    if (!addon || !addon->ctrl || !a7r3_tab7_owns_proc_id(proc_id)) {
        return 1;
    }
    if (tab7_is_busy_recording(addon)) {
        return 1; /* Lock all 4 Tab 7 items during active clip or Fail-Closed quarantine */
    }
    if (proc_id != A7R3_TAB7_PROC_ENABLE && TAB7_LOAD_ACQ(&addon->enabled_ui) == 0U) {
        return 1; /* Gray out Preset / Ring / WAV when master cRAW switch is OFF */
    }
    return 0;
}

int32_t a7r3_tab7_get_value(const A7R3Tab7Addon *addon, uint32_t proc_id) {
    if (!addon) return 0;
    switch (proc_id) {
        case A7R3_TAB7_PROC_ENABLE:      return (int32_t)TAB7_LOAD_ACQ(&addon->enabled_ui);
        case A7R3_TAB7_PROC_PRESET:      return (int32_t)TAB7_LOAD_ACQ(&addon->preset_idx);
        case A7R3_TAB7_PROC_RING_FRAMES: return (int32_t)TAB7_LOAD_ACQ(&addon->ring_choice_idx);
        case A7R3_TAB7_PROC_WAV_SYNC:    return (int32_t)TAB7_LOAD_ACQ(&addon->wav_sync_enabled);
        default:                         return 0;
    }
}

int32_t a7r3_tab7_set_value(A7R3Tab7Addon *addon, uint32_t proc_id, int32_t val) {
    if (!addon || !addon->ctrl || val < 0 || tab7_is_busy_recording(addon)) {
        return -1;
    }
    uint32_t uval = (uint32_t)val;
    switch (proc_id) {
        case A7R3_TAB7_PROC_ENABLE:
            if (uval > 1U) return -1;
            TAB7_STORE_REL(&addon->enabled_ui, uval);
            TAB7_STORE_REL(&addon->ctrl->host_cmd,
                           uval ? (uint32_t)A7R3_CMD_ARM : (uint32_t)A7R3_CMD_DISARM);
            return 0;

        case A7R3_TAB7_PROC_PRESET:
            if (uval >= (uint32_t)A7R3_PRESET_COUNT) return -1;
            TAB7_STORE_REL(&addon->preset_idx, uval);
            TAB7_STORE_REL(&addon->ctrl->req_preset_id, uval);
            return 0;

        case A7R3_TAB7_PROC_RING_FRAMES:
            if (uval > 2U) return -1;
            TAB7_STORE_REL(&addon->ring_choice_idx, uval);
            TAB7_STORE_REL(&addon->ctrl->req_ring_frames, tab7_idx_to_ring_frames(uval));
            return 0;

        case A7R3_TAB7_PROC_WAV_SYNC:
            if (uval > 1U) return -1;
            TAB7_STORE_REL(&addon->wav_sync_enabled, uval);
            return 0;

        default:
            return -1;
    }
}

const char *a7r3_tab7_get_utf8_label(uint32_t synth_res_id) {
    switch (synth_res_id) {
        case A7R3_TAB7_RES_PAGE2_TITLE:  return "Pure-RAM RAW 视频扩展";
        case A7R3_TAB7_RES_ITEM_ENABLE:  return "Pure-RAM cRAW 视频录制";
        case A7R3_TAB7_RES_ITEM_PRESET:  return "传感器原生裁切规格";
        case A7R3_TAB7_RES_ITEM_RING:    return "DMM 环形缓冲帧数";
        case A7R3_TAB7_RES_ITEM_WAV:     return "48kHz WAV 同步伴音";
        case A7R3_TAB7_RES_OPT_OFF:      return "关";
        case A7R3_TAB7_RES_OPT_ON:       return "开 (待机)";
        case A7R3_TAB7_RES_OPT_26K_24P:  return "2.6K 16:9 23.98p";
        case A7R3_TAB7_RES_OPT_26K_25P:  return "2.6K 16:9 25.00p";
        case A7R3_TAB7_RES_OPT_26K_60P:  return "2.6K 宽银幕 59.94p";
        case A7R3_TAB7_RES_OPT_37K_24P:  return "3.7K 宽银幕 23.98p";
        case A7R3_TAB7_RES_OPT_RING_64:  return "64 帧 (249 MiB)";
        case A7R3_TAB7_RES_OPT_RING_32:  return "32 帧 (125 MiB)";
        case A7R3_TAB7_RES_OPT_RING_16:  return "16 帧 (62 MiB)";
        case A7R3_TAB7_RES_GUIDE_ENABLE: return "在纯内存中启用 12-bit cRAW 视频采集（抠电池即恢复出厂）。";
        case A7R3_TAB7_RES_GUIDE_PRESET: return "选择 4KB 扇区对齐的传感器无损裁切规格。";
        case A7R3_TAB7_RES_GUIDE_RING:   return "配置物理非缓存 DMM 环形缓冲池深度（空间不足时自动降级）。";
        case A7R3_TAB7_RES_GUIDE_WAV:    return "同步录制 48kHz 16-bit 立体声 MOVxxxxx.WAV 伴音文件。";
        default:                         return NULL;
    }
}

A7R3Status a7r3_tab7_on_movie_rec_button(A7R3Tab7Addon *addon, const A7R3ClipCameraMeta *meta) {
    if (!addon || !addon->ctrl) {
        return A7R3_ERR_INVALID_ARG;
    }
    uint32_t st = TAB7_LOAD_ACQ(&addon->ctrl->state);
    if (st == (uint32_t)A7R3_REC_QUARANTINED) {
        return A7R3_ERR_BAD_STATE;
    }

    /* If currently recording or starting, pressing MOVIE REC stops the clip! */
    if (st == (uint32_t)A7R3_REC_RUNNING || st == (uint32_t)A7R3_REC_STARTING ||
        TAB7_LOAD_ACQ(&addon->rec_requested) != 0U) {
        TAB7_STORE_REL(&addon->ctrl->host_cmd, (uint32_t)A7R3_CMD_STOP_REC);
        return A7R3_OK;
    }

    if (TAB7_LOAD_ACQ(&addon->enabled_ui) == 0U || st == (uint32_t)A7R3_REC_STOPPING) {
        return A7R3_ERR_BAD_STATE;
    }

    if (meta) {
        addon->clip_meta = *meta;
    }
    uint32_t p_idx = TAB7_LOAD_ACQ(&addon->preset_idx);
    uint32_t r_idx = TAB7_LOAD_ACQ(&addon->ring_choice_idx);
    TAB7_STORE_REL(&addon->ctrl->req_preset_id,   p_idx);
    TAB7_STORE_REL(&addon->ctrl->req_ring_frames, tab7_idx_to_ring_frames(r_idx));
    TAB7_STORE_REL(&addon->rec_requested,         1U);
    TAB7_STORE_REL(&addon->ctrl->host_cmd,        (uint32_t)A7R3_CMD_START_REC);
    return A7R3_OK;
}

void a7r3_tab7_on_power_inact(A7R3Tab7Addon *addon) {
    if (!addon || !addon->ctrl) {
        return;
    }
    /* Signal `LIRO` to stop DMA & release pre-suspend DMM handles (`dmm.ko` resets on WBI!) */
    TAB7_STORE_REL(&addon->enabled_ui,    0U);
    TAB7_STORE_REL(&addon->rec_requested, 0U);
    TAB7_STORE_REL(&addon->ctrl->host_cmd, (uint32_t)A7R3_CMD_STANDBY_INACT);
}

/* ============================================================================
 * 3. Runtime `pthread` Worker, `dlsym` Resolver & `/dev/mem` (`O_SYNC`) Mapper
 * ============================================================================ */

#if defined(__arm__) && defined(A7R3_FREESTANDING_BUILD)
/* Exact ARMv7 EABI `glibc 2.11.2` / `libdl` / `libpthread` prototypes so macOS/Windows
 * cross-builds need ZERO external ARM Linux header sysroot! */
extern void *dlsym(void *handle, const char *symbol);
extern int   open(const char *pathname, int flags, ...);
extern int   read(int fd, void *buf, size_t count);
extern int   close(int fd);
extern void *mmap(void *addr, size_t length, int prot, int flags, int fd, long offset);
extern int   munmap(void *addr, size_t length);
extern int   usleep(unsigned int usec);
extern int   pthread_create(unsigned long *thread, const void *attr,
                            void *(*start_routine)(void *), void *arg);
extern int   pthread_join(unsigned long thread, void **retval);

#define A7R3_RTLD_DEFAULT       ((void *)0)
#define A7R3_O_RDWR_SYNC        0x00101002  /* Verified ARM Linux O_RDWR (2) | O_SYNC (0x101000) */
#define A7R3_PROT_RW            0x3
#define A7R3_MAP_SHARED         0x1
#define A7R3_MAP_FAILED         ((void *)(intptr_t)(-1))
#else
#define A7R3_RTLD_DEFAULT       RTLD_DEFAULT
#if defined(O_SYNC)
#define A7R3_O_RDWR_SYNC        (O_RDWR | O_SYNC)
#else
#define A7R3_O_RDWR_SYNC        O_RDWR
#endif
#define A7R3_PROT_RW            (PROT_READ | PROT_WRITE)
#define A7R3_MAP_SHARED         MAP_SHARED
#define A7R3_MAP_FAILED         MAP_FAILED
#endif

static void tab7_sleep_1ms(void) {
#if defined(__arm__) && defined(A7R3_FREESTANDING_BUILD)
    (void)usleep(1000U);
#else
    struct timespec ts = { 0, 1000000L };
    (void)nanosleep(&ts, NULL);
#endif
}

static void *tab7_worker_thread_entry(void *arg) {
    A7R3Tab7Addon *addon = (A7R3Tab7Addon *)arg;
    while (TAB7_LOAD_ACQ(&addon->worker_stop_flag) == 0U || addon->clip_open) {
        uint32_t flushed = 0U;
        (void)a7r3_tab7_addon_worker_step(addon, &flushed);
        if (flushed == 0U) {
            tab7_sleep_1ms();
        }
    }
    TAB7_STORE_REL(&addon->worker_running, 0U);
    return NULL;
}

A7R3Status a7r3_tab7_addon_start_worker(A7R3Tab7Addon *addon) {
    if (!addon || !addon->ctrl || TAB7_LOAD_ACQ(&addon->worker_running) != 0U) {
        return A7R3_ERR_BAD_STATE;
    }
    TAB7_STORE_REL(&addon->worker_stop_flag, 0U);
    TAB7_STORE_REL(&addon->worker_running,   1U);

#if defined(__arm__) && defined(A7R3_FREESTANDING_BUILD)
    unsigned long tid = 0UL;
    if (pthread_create(&tid, NULL, tab7_worker_thread_entry, addon) != 0) {
        TAB7_STORE_REL(&addon->worker_running, 0U);
        return A7R3_ERR_HW_START;
    }
    addon->worker_thread_id = tid;
#else
    pthread_t tid;
    if (pthread_create(&tid, NULL, tab7_worker_thread_entry, addon) != 0) {
        TAB7_STORE_REL(&addon->worker_running, 0U);
        return A7R3_ERR_HW_START;
    }
    addon->worker_thread_id = (unsigned long)(uintptr_t)tid;
#endif
    return A7R3_OK;
}

A7R3Status a7r3_tab7_addon_stop_and_join(A7R3Tab7Addon *addon) {
    if (!addon) {
        return A7R3_ERR_INVALID_ARG;
    }
    if (addon->ctrl) {
        uint32_t st = TAB7_LOAD_ACQ(&addon->ctrl->state);
        if (st == (uint32_t)A7R3_REC_RUNNING || st == (uint32_t)A7R3_REC_STARTING) {
            TAB7_STORE_REL(&addon->ctrl->host_cmd, (uint32_t)A7R3_CMD_STOP_REC);
        }
    }
    TAB7_STORE_REL(&addon->worker_stop_flag, 1U);

    if (addon->worker_thread_id != 0UL) {
#if defined(__arm__) && defined(A7R3_FREESTANDING_BUILD)
        (void)pthread_join(addon->worker_thread_id, NULL);
#else
        (void)pthread_join((pthread_t)(uintptr_t)addon->worker_thread_id, NULL);
#endif
        addon->worker_thread_id = 0UL;
    }

    if (addon->mapped_page_base != NULL && addon->mapped_page_bytes > 0U) {
        (void)munmap(addon->mapped_page_base, (size_t)addon->mapped_page_bytes);
        addon->mapped_page_base  = NULL;
        addon->mapped_page_bytes = 0U;
        addon->ctrl              = NULL;
    }
    if (addon->devmem_fd >= 0) {
        (void)close(addon->devmem_fd);
        addon->devmem_fd = -1;
    }
    return A7R3_OK;
}

static void *tab7_resolve_sym_ptr(const char *sym_name) {
    return dlsym(A7R3_RTLD_DEFAULT, sym_name);
}

#define TAB7_LOAD_FN(dst_fn, fn_type, name_str)                  \
    do {                                                         \
        void *raw_sym = tab7_resolve_sym_ptr(name_str);          \
        dst_fn        = (fn_type)(uintptr_t)raw_sym;             \
    } while (0)

A7R3Status a7r3_tab7_addon_resolve_camera_fsys(A7R3InfraFsysSymtab *out_syms) {
    if (!out_syms) {
        return A7R3_ERR_INVALID_ARG;
    }
    tab7_memzero(out_syms, sizeof(*out_syms));

    TAB7_LOAD_FN(out_syms->fsys_open,         a7r3_fsys_open_fn,             "Fsys_Open");
    TAB7_LOAD_FN(out_syms->fsys_write,        a7r3_fsys_write_fn,            "Fsys_Write");
    TAB7_LOAD_FN(out_syms->fsys_seek,         a7r3_fsys_seek_fn,             "Fsys_Seek");
    TAB7_LOAD_FN(out_syms->fsys_flush,        a7r3_fsys_flush_fn,            "Fsys_Flush");
    TAB7_LOAD_FN(out_syms->fsys_close,        a7r3_fsys_close_fn,            "Fsys_Close");
    TAB7_LOAD_FN(out_syms->set_direct_area,   a7r3_mcmn_set_direct_area_fn,  "mcmn_buf_SetDirectFileArea");
    TAB7_LOAD_FN(out_syms->clear_direct_area, a7r3_mcmn_clear_direct_area_fn,"mcmn_buf_ClearDirectFileArea");
    TAB7_LOAD_FN(out_syms->get_drive_letter,  a7r3_fsys_get_drive_letter_fn, "Fsys_GetDriveLetter");
    TAB7_LOAD_FN(out_syms->get_free_space,    a7r3_fsys_get_free_space_fn,   "Fsys_GetFreeSpace");

    if (!out_syms->fsys_open || !out_syms->fsys_write || !out_syms->fsys_close ||
        !out_syms->set_direct_area || !out_syms->clear_direct_area) {
        return A7R3_ERR_IO_OPEN;
    }
    return A7R3_OK;
}

A7R3Status a7r3_tab7_addon_init_camera_ram(A7R3Tab7Addon *addon) {
    if (!addon) {
        return A7R3_ERR_INVALID_ARG;
    }
    A7R3InfraFsysSymtab fsys_syms;
    A7R3Status st = a7r3_tab7_addon_resolve_camera_fsys(&fsys_syms);
    if (st != A7R3_OK) {
        return st;
    }

    int fd = open("/dev/mem", A7R3_O_RDWR_SYNC);
    if (fd < 0) {
        return A7R3_ERR_IO_OPEN;
    }

    void *page = mmap(NULL, (size_t)A7R3_PAGE_ALIGN_BYTES,
                      A7R3_PROT_RW, A7R3_MAP_SHARED,
                      fd, (long)A7R3_AVCAM_PA_CAVE_START);
    if (page == A7R3_MAP_FAILED || page == NULL) {
        (void)close(fd);
        return A7R3_ERR_IO_OPEN;
    }

    const A7R3CaveResidentHeader *hdr = (const A7R3CaveResidentHeader *)page;
    if (hdr->magic != A7R3_CAVE_HEADER_MAGIC ||
        hdr->ring_ctrl_pa != (uint32_t)A7R3_AVCAM_PA_RING_CTRL) {
        (void)munmap(page, (size_t)A7R3_PAGE_ALIGN_BYTES);
        (void)close(fd);
        return A7R3_ERR_FW_MISMATCH;
    }

    A7R3CrawRingCtrl *ctrl = (A7R3CrawRingCtrl *)((uint8_t *)page + 0x40U);
    st = a7r3_tab7_addon_init(addon, ctrl, &fsys_syms, NULL, A7R3_FSYS_SLOT1_MOUNT);
    if (st != A7R3_OK) {
        (void)munmap(page, (size_t)A7R3_PAGE_ALIGN_BYTES);
        (void)close(fd);
        return st;
    }

    addon->devmem_fd         = fd;
    addon->mapped_page_base  = page;
    addon->mapped_page_bytes = A7R3_PAGE_ALIGN_BYTES;
    return A7R3_OK;
}

/* ============================================================================
 * 4. Process-Local Singleton & Safe `im.elf` `/tmp_bt/craw_arm` Constructor
 * ============================================================================ */

static A7R3Tab7Addon g_a7r3_tab7_singleton;
static volatile uint32_t g_a7r3_singleton_ready;

A7R3Tab7Addon *a7r3_craw_addon_instance(void) {
    return &g_a7r3_tab7_singleton;
}

A7R3Status a7r3_craw_addon_boot_singleton(void) {
    if (TAB7_LOAD_ACQ(&g_a7r3_singleton_ready) != 0U) {
        return A7R3_OK;
    }
    A7R3Status st = a7r3_tab7_addon_init_camera_ram(&g_a7r3_tab7_singleton);
    if (st != A7R3_OK) {
        return st;
    }
    st = a7r3_tab7_addon_start_worker(&g_a7r3_tab7_singleton);
    if (st != A7R3_OK) {
        (void)a7r3_tab7_addon_stop_and_join(&g_a7r3_tab7_singleton);
        return st;
    }
    TAB7_STORE_REL(&g_a7r3_singleton_ready, 1U);
    return A7R3_OK;
}

A7R3Status a7r3_craw_addon_shutdown_singleton(void) {
    TAB7_STORE_REL(&g_a7r3_singleton_ready, 0U);
    return a7r3_tab7_addon_stop_and_join(&g_a7r3_tab7_singleton);
}

int32_t a7r3_craw_addon_tab7_owns(uint32_t proc_id) {
    return a7r3_tab7_owns_proc_id(proc_id) ? 1 : 0;
}

int32_t a7r3_craw_addon_tab7_get(uint32_t proc_id) {
    return a7r3_tab7_get_value(&g_a7r3_tab7_singleton, proc_id);
}

int32_t a7r3_craw_addon_tab7_set(uint32_t proc_id, int32_t val) {
    return a7r3_tab7_set_value(&g_a7r3_tab7_singleton, proc_id, val);
}

int32_t a7r3_craw_addon_tab7_gray(uint32_t proc_id) {
    return a7r3_tab7_is_grayout(&g_a7r3_tab7_singleton, proc_id);
}

const char *a7r3_craw_addon_tab7_label(uint32_t synth_res_id) {
    return a7r3_tab7_get_utf8_label(synth_res_id);
}

A7R3Status a7r3_craw_addon_on_rec_key(const A7R3ClipCameraMeta *meta) {
    return a7r3_tab7_on_movie_rec_button(&g_a7r3_tab7_singleton, meta);
}

void a7r3_craw_addon_on_standby(void) {
    a7r3_tab7_on_power_inact(&g_a7r3_tab7_singleton);
}

#if defined(__arm__) && defined(A7R3_FREESTANDING_BUILD)
static bool tab7_is_running_inside_im_elf(void) {
    char comm[16];
    tab7_memzero(comm, sizeof(comm));
    int fd = open("/proc/self/comm", 0 /* O_RDONLY */);
    if (fd < 0) {
        return false;
    }
    int nr = read(fd, comm, 15U);
    (void)close(fd);
    if (nr < 6) {
        return false;
    }
    return (comm[0] == 'i' && comm[1] == 'm' && comm[2] == '.' &&
            comm[3] == 'e' && comm[4] == 'l' && comm[5] == 'f' &&
            (comm[6] == '\n' || comm[6] == '\0'));
}

__attribute__((constructor, used))
static void a7r3_craw_ram_so_ctor(void) {
    /* Safety Gate 1: ONLY activate inside `im.elf` (ignore any forked helper process) */
    if (!tab7_is_running_inside_im_elf()) {
        return;
    }
    /* Safety Gate 2: Require explicit `/tmp_bt/craw_arm` gate file in `tmpfs` RAM! */
    int gate_fd = open(A7R3_PURE_RAM_GATE_FILE, 0 /* O_RDONLY */);
    if (gate_fd < 0) {
        return;
    }
    (void)close(gate_fd);
    (void)a7r3_craw_addon_boot_singleton();
}
#endif
