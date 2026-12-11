/*
 * offline_tab7_host.c — Offline Host Simulator for `dlopen` Plugin Lifecycle & Page 4 Menu
 *
 * Exercises the single-`.so` integration pattern recommended for `im.elf` / Tab 7 hosts:
 *   1. Loads `build/liba7r3_tab7_host.so` via `dlopen(..., RTLD_NOW | RTLD_LOCAL)`
 *   2. Resolves `a7r3_tab7_*` & `a7r3_craw_addon_sony_cmn_root` via `dlsym`
 *   3. Validates Page 4 menu metadata, get/set/cycle/grayout, and non-blocking callbacks
 *   4. Runs background consumer pthread against a simulated producer thread (100% RAM mock)
 *   5. Verifies safe teardown ordering:
 *      stop accepting new requests -> wait in-flight callbacks == 0 ->
 *      `a7r3_tab7_on_power_inact` -> `a7r3_tab7_addon_stop_and_join` -> NO `dlclose()`
 *
 * Compiles cleanly on macOS and ARM Linux / QEMU with zero disk writes.
 * License: MIT License
 */

#if defined(__APPLE__)
#define _DARWIN_C_SOURCE 1
#else
#define _GNU_SOURCE 1
#endif
#define _POSIX_C_SOURCE 200809L

#include <dlfcn.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "../include/a7r3_tab7_addon.h"

#if defined(__GNUC__) || defined(__clang__)
#define HOST_LOAD_ACQ(ptr)       __atomic_load_n((ptr), __ATOMIC_ACQUIRE)
#define HOST_STORE_REL(ptr, val) __atomic_store_n((ptr), (val), __ATOMIC_RELEASE)
#define HOST_ADD_FETCH(ptr, val) __atomic_add_fetch((ptr), (val), __ATOMIC_ACQ_REL)
#define HOST_SUB_FETCH(ptr, val) __atomic_sub_fetch((ptr), (val), __ATOMIC_ACQ_REL)
#else
#define HOST_LOAD_ACQ(ptr)       (*(ptr))
#define HOST_STORE_REL(ptr, val) (*(ptr) = (val))
#define HOST_ADD_FETCH(ptr, val) (*(ptr) += (val))
#define HOST_SUB_FETCH(ptr, val) (*(ptr) -= (val))
#endif

static void host_sleep_1ms(void) {
    struct timespec ts = { 0, 1000000L };
    nanosleep(&ts, NULL);
}

/* ============================================================================
 * Pure-RAM Mock `libInfraFsys.so` & `libInfraMediaCommon.so` (Zero Disk Writes)
 * ============================================================================ */

typedef struct RamFsysState {
    uint32_t open_calls;
    uint32_t close_calls;
    uint32_t write_calls;
    uint32_t direct_batches;
    uint64_t total_bytes_written;
    uint32_t direct_active;
    uint32_t open_handles;
    int      handles[4];
} RamFsysState;

static RamFsysState g_ram_fsys;

static int32_t ram_fsys_open(const char *path, void **out_hndl, uint32_t mode) {
    (void)mode;
    if (!path || !out_hndl) return -1;
    for (int i = 0; i < 4; ++i) {
        if (g_ram_fsys.handles[i] == 0) {
            g_ram_fsys.handles[i] = i + 1;
            *out_hndl = &g_ram_fsys.handles[i];
            g_ram_fsys.open_calls++;
            g_ram_fsys.open_handles++;
            return 0;
        }
    }
    return -1;
}

static int32_t ram_fsys_write(void *hndl, const void *buf, uint32_t bytes) {
    (void)buf;
    if (!hndl || *(int *)hndl == 0) return -1;
    g_ram_fsys.write_calls++;
    g_ram_fsys.total_bytes_written += (uint64_t)bytes;
    return (int32_t)bytes;
}

static int32_t ram_fsys_seek(void *hndl, int64_t offset, int32_t whence, int64_t *out_new_pos) {
    (void)whence;
    if (!hndl || *(int *)hndl == 0) return -1;
    if (out_new_pos) {
        *out_new_pos = offset;
    }
    return 0;
}

static int32_t ram_fsys_flush(void *hndl) {
    if (!hndl || *(int *)hndl == 0) return -1;
    return 0;
}

static int32_t ram_fsys_close(void *hndl) {
    if (!hndl || *(int *)hndl == 0) return -1;
    *(int *)hndl = 0;
    g_ram_fsys.close_calls++;
    if (g_ram_fsys.open_handles > 0U) {
        g_ram_fsys.open_handles--;
    }
    return 0;
}

static int32_t ram_mcmn_set_direct(uint32_t total_bytes, uint32_t align_bytes,
                                   const A7R3FsysDirectArea *area_list, uint32_t area_count,
                                   void **out_direct_buf, uint32_t *out_direct_len) {
    if (total_bytes == 0U || align_bytes != A7R3_PAGE_ALIGN_BYTES ||
        !area_list || area_count == 0U || !out_direct_buf || !out_direct_len ||
        g_ram_fsys.direct_active != 0U) {
        return -1;
    }
    g_ram_fsys.direct_active = 1U;
    g_ram_fsys.direct_batches++;
    *out_direct_buf = (void *)(uintptr_t)0x20000001UL;
    *out_direct_len = total_bytes;
    return 0;
}

static void ram_mcmn_clear_direct(void *direct_buf) {
    if (direct_buf == (void *)(uintptr_t)0x20000001UL) {
        g_ram_fsys.direct_active = 0U;
    }
}

/* ============================================================================
 * Dynamically Loaded Addon Symbol Table
 * ============================================================================ */

typedef A7R3Status (*fn_addon_init)(A7R3Tab7Addon *, A7R3CrawRingCtrl *,
                                    const A7R3InfraFsysSymtab *, const void *, const char *);
typedef A7R3Status (*fn_addon_start_worker)(A7R3Tab7Addon *);
typedef A7R3Status (*fn_addon_stop_and_join)(A7R3Tab7Addon *);
typedef bool       (*fn_tab7_owns)(uint32_t);
typedef int32_t    (*fn_tab7_get)(const A7R3Tab7Addon *, uint32_t);
typedef int32_t    (*fn_tab7_set)(A7R3Tab7Addon *, uint32_t, int32_t);
typedef int32_t    (*fn_tab7_cycle)(A7R3Tab7Addon *, uint32_t, int32_t);
typedef int32_t    (*fn_tab7_grayout)(const A7R3Tab7Addon *, uint32_t);
typedef const char *(*fn_tab7_utf8_label)(uint32_t);
typedef const char *(*fn_tab7_val_label)(const A7R3Tab7Addon *, uint32_t);
typedef A7R3Status (*fn_on_rec_btn)(A7R3Tab7Addon *, const A7R3ClipCameraMeta *);
typedef void       (*fn_on_power_inact)(A7R3Tab7Addon *);
typedef const A7R3SonyCmnMenuItem *(*fn_sony_cmn_root)(void);
typedef void       (*fn_attach_spy_snap)(A7R3Tab7Addon *, const A7R3SpyTelemetrySnapshot *);
typedef A7R3Status (*fn_enter_spy_only)(A7R3Tab7Addon *);
typedef A7R3Status (*fn_req_spy_dmm_probe)(A7R3Tab7Addon *);
typedef A7R3Status (*fn_read_spy_snap)(const A7R3Tab7Addon *, A7R3SpyTelemetrySnapshot *);

typedef struct LoadedAddonApi {
    fn_addon_init          init;
    fn_addon_start_worker  start_worker;
    fn_addon_stop_and_join stop_and_join;
    fn_tab7_owns           owns;
    fn_tab7_get            get_val;
    fn_tab7_set            set_val;
    fn_tab7_cycle          cycle_val;
    fn_tab7_grayout        is_grayout;
    fn_tab7_utf8_label     utf8_label;
    fn_tab7_val_label      val_label;
    fn_on_rec_btn          on_rec_btn;
    fn_on_power_inact      on_power_inact;
    fn_sony_cmn_root       sony_cmn_root;
    fn_attach_spy_snap     attach_spy_snap;
    fn_enter_spy_only      enter_spy_only;
    fn_req_spy_dmm_probe   req_spy_dmm_probe;
    fn_read_spy_snap       read_spy_snap;
} LoadedAddonApi;

static int resolve_sym(void *dl, const char *name, void **out_fn) {
    dlerror();
    void *p = dlsym(dl, name);
    const char *err = dlerror();
    if (!p || err != NULL) {
        fprintf(stderr, "FAIL: dlsym(%s): %s\n", name, err ? err : "NULL");
        return -1;
    }
    *out_fn = p;
    return 0;
}

/* ============================================================================
 * Simulated Host Gate + Simulated LIRO Producer Thread
 * ============================================================================ */

typedef struct SimHostContext {
    A7R3CrawRingCtrl         *ctrl;
    A7R3SpyTelemetrySnapshot *spy_snap;
    uint8_t                  *lpcm_buf;
    volatile uint32_t         stop_sim;
    volatile uint32_t         accepting_requests;
    volatile uint32_t         inflight_callbacks;
    A7R3Tab7Addon            *addon;
    LoadedAddonApi            api;
} SimHostContext;

static void sim_publish_spy_snap(A7R3SpyTelemetrySnapshot *snap, bool probed_dmm) {
    if (!snap) return;
    uint32_t prev = HOST_LOAD_ACQ(&snap->seq_end);
    uint32_t wip  = (prev + 1U) | 1U;
    uint32_t done = wip + 1U;
    __atomic_store_n(&snap->magic,        (uint32_t)A7R3_SPY_SNAP_MAGIC, __ATOMIC_RELAXED);
    __atomic_store_n(&snap->struct_bytes, (uint32_t)sizeof(*snap),       __ATOMIC_RELAXED);
    __atomic_store_n(&snap->version,      A7R3_SPY_SNAP_VERSION,         __ATOMIC_RELAXED);
    HOST_STORE_REL(&snap->seq_begin, wip);
    __atomic_store_n(&snap->preflight_ok,        1U, __ATOMIC_RELAXED);
    __atomic_store_n((volatile uint32_t *)(volatile void *)&snap->sensor_w,
                     (1542UL << 16) | 2656UL, __ATOMIC_RELAXED);
    __atomic_store_n(&snap->hw_slot_bytes,       A7R3_CRAW_HW_SLOT_26K_BYTES, __ATOMIC_RELAXED);
    __atomic_store_n(&snap->dmm_candidate_count, A7R3_DMM_CANDIDATE_POOL_COUNT, __ATOMIC_RELAXED);
    __atomic_store_n(&snap->ctrl_state_mirror,   (uint32_t)A7R3_REC_SPY_ONLY, __ATOMIC_RELAXED);
    uint32_t cnt = __atomic_load_n(&snap->sample_count, __ATOMIC_RELAXED) + 1U;
    __atomic_store_n(&snap->sample_count, cnt, __ATOMIC_RELAXED);
    uint32_t fl = A7R3_SPY_HAS_PREFLIGHT | A7R3_SPY_HAS_DFECORE | A7R3_SPY_HAS_DMM_STATIC;
    if (probed_dmm) {
        uint32_t pseq = __atomic_load_n(&snap->dmm_probe_seq, __ATOMIC_RELAXED) + 1U;
        __atomic_store_n(&snap->dmm_probed,           1U, __ATOMIC_RELAXED);
        __atomic_store_n(&snap->dmm_probe_seq,        pseq, __ATOMIC_RELAXED);
        __atomic_store_n(&snap->dmm_usable_count,     2U, __ATOMIC_RELAXED);
        __atomic_store_n(&snap->dmm_best_pool_id,     A7R3_DMM_RAW_POOL_ID, __ATOMIC_RELAXED);
        __atomic_store_n(&snap->dmm_largest_uc_bytes, 0x0F000000UL, __ATOMIC_RELAXED);
        fl |= A7R3_SPY_HAS_DMM_PROBE;
    }
    __atomic_store_n(&snap->sample_flags, fl, __ATOMIC_RELAXED);
    HOST_STORE_REL(&snap->seq_end, done);
    __atomic_store_n(&snap->tail_magic, (uint32_t)A7R3_SPY_SNAP_MAGIC, __ATOMIC_RELAXED);
    HOST_STORE_REL(&snap->seq_begin, done);
}

static void *sim_liro_thread(void *arg) {
    SimHostContext *ctx = (SimHostContext *)arg;
    A7R3CrawRingCtrl *c = ctx->ctrl;

    while (HOST_LOAD_ACQ(&ctx->stop_sim) == 0U) {
        uint32_t hcmd = HOST_LOAD_ACQ(&c->host_cmd);
        uint32_t cur  = HOST_LOAD_ACQ(&c->state);

        if (hcmd == (uint32_t)A7R3_CMD_ENTER_SPY &&
            (cur == (uint32_t)A7R3_REC_IDLE || cur == (uint32_t)A7R3_REC_ARMED)) {
            HOST_STORE_REL(&c->state, (uint32_t)A7R3_REC_SPY_ONLY);
            sim_publish_spy_snap(ctx->spy_snap, false);
            HOST_STORE_REL(&c->host_cmd, (uint32_t)A7R3_CMD_NONE);
        } else if (cur == (uint32_t)A7R3_REC_SPY_ONLY) {
            if (hcmd == (uint32_t)A7R3_CMD_DISARM || hcmd == (uint32_t)A7R3_CMD_STANDBY_INACT) {
                HOST_STORE_REL(&c->state, (uint32_t)A7R3_REC_IDLE);
                HOST_STORE_REL(&c->host_cmd, (uint32_t)A7R3_CMD_NONE);
            } else if (hcmd == (uint32_t)A7R3_CMD_SPY_PROBE_DMM) {
                sim_publish_spy_snap(ctx->spy_snap, true);
                HOST_STORE_REL(&c->host_cmd, (uint32_t)A7R3_CMD_NONE);
            }
        } else if (hcmd == (uint32_t)A7R3_CMD_ARM && cur == (uint32_t)A7R3_REC_IDLE) {
            HOST_STORE_REL(&c->state, (uint32_t)A7R3_REC_ARMED);
            HOST_STORE_REL(&c->host_cmd, (uint32_t)A7R3_CMD_NONE);
        } else if (hcmd == (uint32_t)A7R3_CMD_DISARM &&
                   (cur == (uint32_t)A7R3_REC_ARMED || cur == (uint32_t)A7R3_REC_IDLE)) {
            HOST_STORE_REL(&c->state, (uint32_t)A7R3_REC_IDLE);
            HOST_STORE_REL(&c->host_cmd, (uint32_t)A7R3_CMD_NONE);
        } else if (hcmd == (uint32_t)A7R3_CMD_START_REC &&
                   (cur == (uint32_t)A7R3_REC_ARMED || cur == (uint32_t)A7R3_REC_IDLE)) {
            uint32_t next_clip = HOST_LOAD_ACQ(&c->clip_index) + 1U;
            HOST_STORE_REL(&c->clip_index, next_clip);
            HOST_STORE_REL(&c->preset_id, HOST_LOAD_ACQ(&c->req_preset_id));
            HOST_STORE_REL(&c->ring_frames, 16U);
            HOST_STORE_REL(&c->frame_bytes, A7R3_CRAW_FRAME_BYTES);
            HOST_STORE_REL(&c->ring_phys_base, (uint32_t)A7R3_DDR1_UC_PA_BASE);
            HOST_STORE_REL(&c->safe_max_frames, 900U);
            HOST_STORE_REL(&c->write_seq, 0U);
            HOST_STORE_REL(&c->state, (uint32_t)A7R3_REC_RUNNING);
            HOST_STORE_REL(&c->host_cmd, (uint32_t)A7R3_CMD_NONE);
        } else if (cur == (uint32_t)A7R3_REC_STOPPING &&
                   HOST_LOAD_ACQ(&ctx->addon->clip_open) == 0U) {
            uint32_t next_st = (hcmd == (uint32_t)A7R3_CMD_STANDBY_INACT)
                                   ? (uint32_t)A7R3_REC_IDLE
                                   : (uint32_t)A7R3_REC_ARMED;
            HOST_STORE_REL(&c->state, next_st);
            HOST_STORE_REL(&c->host_cmd, (uint32_t)A7R3_CMD_NONE);
        } else if (hcmd == (uint32_t)A7R3_CMD_STOP_REC ||
                   hcmd == (uint32_t)A7R3_CMD_STANDBY_INACT) {
            if (cur == (uint32_t)A7R3_REC_RUNNING || cur == (uint32_t)A7R3_REC_STARTING) {
                HOST_STORE_REL(&c->state, (uint32_t)A7R3_REC_STOPPING);
            } else if (hcmd == (uint32_t)A7R3_CMD_STANDBY_INACT && cur == (uint32_t)A7R3_REC_ARMED) {
                HOST_STORE_REL(&c->state, (uint32_t)A7R3_REC_IDLE);
                HOST_STORE_REL(&c->host_cmd, (uint32_t)A7R3_CMD_NONE);
            }
        } else if (cur == (uint32_t)A7R3_REC_RUNNING) {
            uint32_t ws = HOST_LOAD_ACQ(&c->write_seq);
            uint32_t rs = HOST_LOAD_ACQ(&c->read_seq);
            if ((ws - rs) < 12U) {
                HOST_STORE_REL(&c->write_seq, ws + 1U);
                uint32_t lwp = (HOST_LOAD_ACQ(&c->lpcm_write_off) + 4096U) %
                               HOST_LOAD_ACQ(&c->lpcm_ring_bytes);
                HOST_STORE_REL(&c->lpcm_write_off, lwp);
            }
        }
        host_sleep_1ms();
    }
    return NULL;
}

static int32_t dispatch_menu_cycle(SimHostContext *ctx, uint32_t proc_id, int32_t delta) {
    if (HOST_LOAD_ACQ(&ctx->accepting_requests) == 0U) {
        return -1;
    }
    (void)HOST_ADD_FETCH(&ctx->inflight_callbacks, 1U);
    int32_t r = -1;
    if (HOST_LOAD_ACQ(&ctx->accepting_requests) != 0U) {
        if (ctx->api.owns(proc_id)) {
            /* Page 4 cRAW switches require LIRO ring magic online before enabling */
            if (proc_id == A7R3_TAB7_PROC_ENABLE &&
                HOST_LOAD_ACQ(&ctx->ctrl->magic) != A7R3_RING_CTRL_MAGIC) {
                r = -1;
            } else {
                r = ctx->api.cycle_val(ctx->addon, proc_id, delta);
            }
        }
    }
    (void)HOST_SUB_FETCH(&ctx->inflight_callbacks, 1U);
    return r;
}

static const char *host_ui_status(const SimHostContext *ctx) {
    if (HOST_LOAD_ACQ(&ctx->ctrl->magic) != A7R3_RING_CTRL_MAGIC) {
        return "LIRO Offline (Read-Only)";
    }
    if (HOST_LOAD_ACQ(&ctx->addon->clip_open) != 0U) {
        return "cRAW Recording (Page 4)";
    }
    return "cRAW Ready (Page 4)";
}

int main(int argc, char **argv) {
    const char *so_path = (argc > 1 && argv[1][0] != '\0')
                              ? argv[1]
                              : "build/liba7r3_tab7_host.so";
    printf("=== Sony A7R3 Offline Tab 7 Page 4 Dynamic-Library Host (%s) ===\n", so_path);

    void *dl = dlopen(so_path, RTLD_NOW | RTLD_LOCAL);
    if (!dl) {
        fprintf(stderr, "FAIL: dlopen(%s): %s\n", so_path, dlerror());
        return 1;
    }

    SimHostContext ctx;
    memset(&ctx, 0, sizeof(ctx));

    if (resolve_sym(dl, "a7r3_tab7_addon_init",          (void **)&ctx.api.init) != 0 ||
        resolve_sym(dl, "a7r3_tab7_addon_start_worker",  (void **)&ctx.api.start_worker) != 0 ||
        resolve_sym(dl, "a7r3_tab7_addon_stop_and_join", (void **)&ctx.api.stop_and_join) != 0 ||
        resolve_sym(dl, "a7r3_tab7_owns_proc_id",        (void **)&ctx.api.owns) != 0 ||
        resolve_sym(dl, "a7r3_tab7_get_value",           (void **)&ctx.api.get_val) != 0 ||
        resolve_sym(dl, "a7r3_tab7_set_value",           (void **)&ctx.api.set_val) != 0 ||
        resolve_sym(dl, "a7r3_tab7_cycle_value",         (void **)&ctx.api.cycle_val) != 0 ||
        resolve_sym(dl, "a7r3_tab7_is_grayout",          (void **)&ctx.api.is_grayout) != 0 ||
        resolve_sym(dl, "a7r3_tab7_get_utf8_label",      (void **)&ctx.api.utf8_label) != 0 ||
        resolve_sym(dl, "a7r3_tab7_get_current_value_label", (void **)&ctx.api.val_label) != 0 ||
        resolve_sym(dl, "a7r3_tab7_on_movie_rec_button", (void **)&ctx.api.on_rec_btn) != 0 ||
        resolve_sym(dl, "a7r3_tab7_on_power_inact",      (void **)&ctx.api.on_power_inact) != 0 ||
        resolve_sym(dl, "a7r3_craw_addon_sony_cmn_root", (void **)&ctx.api.sony_cmn_root) != 0 ||
        resolve_sym(dl, "a7r3_tab7_addon_attach_spy_snapshot",   (void **)&ctx.api.attach_spy_snap) != 0 ||
        resolve_sym(dl, "a7r3_tab7_addon_enter_spy_only",        (void **)&ctx.api.enter_spy_only) != 0 ||
        resolve_sym(dl, "a7r3_tab7_addon_request_spy_dmm_probe", (void **)&ctx.api.req_spy_dmm_probe) != 0 ||
        resolve_sym(dl, "a7r3_tab7_addon_read_spy_snapshot",     (void **)&ctx.api.read_spy_snap) != 0) {
        return 1;
    }

    const A7R3SonyCmnMenuItem *root = ctx.api.sony_cmn_root();
    if (!root || root->sub_count != A7R3_TAB7_PAGE4_ITEM_COUNT ||
        A7R3_TAB7_CRAW_PAGE_INDEX != 4U) {
        fprintf(stderr, "FAIL: Page 4 root metadata mismatch\n");
        return 1;
    }

    A7R3CrawRingCtrl shared_ctrl;
    memset(&shared_ctrl, 0, sizeof(shared_ctrl));
    /* Phase A: Start with LIRO offline (magic == 0) to verify Page 2 isolation & explicit UI state */
    shared_ctrl.magic           = 0U;
    shared_ctrl.state           = (uint32_t)A7R3_REC_IDLE;
    shared_ctrl.preset_id       = (uint32_t)A7R3_PRESET_26K_16_9_24P;
    shared_ctrl.ring_frames     = 32U;
    shared_ctrl.lpcm_ring_bytes = 32768U;
    shared_ctrl.lpcm_phys_base  = 0x81000000UL;

    uint8_t lpcm_buf[32768];
    memset(lpcm_buf, 0, sizeof(lpcm_buf));
    memset(&g_ram_fsys, 0, sizeof(g_ram_fsys));

    A7R3InfraFsysSymtab fsys = {
        .fsys_open         = ram_fsys_open,
        .fsys_write        = ram_fsys_write,
        .fsys_seek         = ram_fsys_seek,
        .fsys_flush        = ram_fsys_flush,
        .fsys_close        = ram_fsys_close,
        .set_direct_area   = ram_mcmn_set_direct,
        .clear_direct_area = ram_mcmn_clear_direct
    };

    A7R3Tab7Addon addon;
    if (ctx.api.init(&addon, &shared_ctrl, &fsys, lpcm_buf, "B:") != A7R3_OK) {
        fprintf(stderr, "FAIL: addon_init failed\n");
        return 1;
    }

    A7R3SpyTelemetrySnapshot *spy_snap_page = (A7R3SpyTelemetrySnapshot *)calloc(1U, sizeof(*spy_snap_page));
    A7R3SpyTelemetrySnapshot *spy_copy      = (A7R3SpyTelemetrySnapshot *)calloc(1U, sizeof(*spy_copy));
    if (!spy_snap_page || !spy_copy) {
        fprintf(stderr, "FAIL: OOM spy snapshot pages\n");
        free(spy_snap_page);
        free(spy_copy);
        return 1;
    }
    ctx.api.attach_spy_snap(&addon, spy_snap_page);

    ctx.ctrl               = &shared_ctrl;
    ctx.spy_snap           = spy_snap_page;
    ctx.lpcm_buf           = lpcm_buf;
    ctx.addon              = &addon;
    ctx.accepting_requests = 1U;

    /* 0. Verify Pages 1-3 (host items 0x7F01..0x7F06 & 0x7E57..0x7E61) stay isolated & UI shows LIRO Offline */
    uint32_t host_mock_state[6] = { 1U, 0U, 1U, 0U, 1U, 0U };
    for (uint32_t idx = 0U; idx < 6U; ++idx) {
        uint32_t host_id = 0x7F01U + idx;
        if (ctx.api.owns(host_id)) {
            fprintf(stderr, "FAIL: Page 4 module claimed host proc 0x%X\n", host_id);
            return 1;
        }
        host_mock_state[idx] ^= 1U;
    }
    for (uint32_t v3_id = 0x7E57U; v3_id <= 0x7E61U; ++v3_id) {
        if (ctx.api.owns(v3_id)) {
            fprintf(stderr, "FAIL: Page 4 module claimed external v3.0 control ID 0x%X\n", v3_id);
            return 1;
        }
    }
    if (host_mock_state[0] != 0U ||
        strcmp(host_ui_status(&ctx), "LIRO Offline (Read-Only)") != 0 ||
        dispatch_menu_cycle(&ctx, A7R3_TAB7_PROC_ENABLE, +1) != -1 ||
        ctx.api.on_rec_btn(&addon, NULL) != A7R3_ERR_BAD_STATE ||
        g_ram_fsys.open_handles != 0U) {
        fprintf(stderr, "FAIL: LIRO-offline UI state / Pages 1-3 isolation guard failed\n");
        return 1;
    }

    /* Phase B: Bring simulated LIRO online before spawning background threads */
    HOST_STORE_REL(&shared_ctrl.magic, A7R3_RING_CTRL_MAGIC);
    if (strcmp(host_ui_status(&ctx), "cRAW Ready (Page 4)") != 0) {
        fprintf(stderr, "FAIL: expected cRAW Ready UI status after LIRO came online\n");
        return 1;
    }

    pthread_t sim_tid;
    if (pthread_create(&sim_tid, NULL, sim_liro_thread, &ctx) != 0) {
        fprintf(stderr, "FAIL: pthread_create sim_liro_thread\n");
        return 1;
    }
    if (ctx.api.start_worker(&addon) != A7R3_OK ||
        HOST_LOAD_ACQ(&addon.worker_running) != 1U) {
        fprintf(stderr, "FAIL: addon_start_worker failed\n");
        HOST_STORE_REL(&ctx.stop_sim, 1U);
        pthread_join(sim_tid, NULL);
        return 1;
    }

    /* 1. Validate all 4 Page 4 menu items (0x7F07..0x7F0A) before & after enabling */
    const uint32_t procs[4] = {
        A7R3_TAB7_PROC_ENABLE,
        A7R3_TAB7_PROC_PRESET,
        A7R3_TAB7_PROC_RING_FRAMES,
        A7R3_TAB7_PROC_WAV_SYNC
    };
    for (size_t i = 0U; i < 4U; ++i) {
        int32_t expected_gray = (i == 0U) ? 0 : 1; /* Preset/Ring/WAV gray when OFF */
        if (!ctx.api.owns(procs[i]) ||
            ctx.api.is_grayout(&addon, procs[i]) != expected_gray ||
            !ctx.api.val_label(&addon, procs[i])) {
            fprintf(stderr, "FAIL: Page 4 pre-enable proc 0x%X check failed\n", procs[i]);
            return 1;
        }
    }
    if (!ctx.api.utf8_label(A7R3_TAB7_RES_PAGE4_TITLE)) {
        fprintf(stderr, "FAIL: Page 4 title UTF-8 label missing\n");
        return 1;
    }

    /* 1B. Exercise userland SPY_ONLY read-only telemetry round-trip via dlopen .so */
    if (ctx.api.enter_spy_only(&addon) != A7R3_OK) {
        fprintf(stderr, "FAIL: enter_spy_only failed\n");
        return 1;
    }
    for (int w = 0; w < 100 && HOST_LOAD_ACQ(&shared_ctrl.state) != (uint32_t)A7R3_REC_SPY_ONLY; ++w) {
        host_sleep_1ms();
    }
    if (HOST_LOAD_ACQ(&shared_ctrl.state) != (uint32_t)A7R3_REC_SPY_ONLY ||
        ctx.api.is_grayout(&addon, A7R3_TAB7_PROC_ENABLE) != 1 ||
        ctx.api.on_rec_btn(&addon, NULL) != A7R3_ERR_BAD_STATE ||
        ctx.api.req_spy_dmm_probe(&addon) != A7R3_OK) {
        fprintf(stderr, "FAIL: SPY_ONLY lockout or DMM probe request failed\n");
        return 1;
    }
    for (int w = 0; w < 100 && HOST_LOAD_ACQ(&spy_snap_page->dmm_probed) == 0U; ++w) {
        host_sleep_1ms();
    }
    if (ctx.api.read_spy_snap(&addon, spy_copy) != A7R3_OK ||
        spy_copy->magic != A7R3_SPY_SNAP_MAGIC ||
        spy_copy->tail_magic != A7R3_SPY_SNAP_MAGIC ||
        spy_copy->seq_begin != spy_copy->seq_end ||
        (spy_copy->seq_begin & 1U) != 0U ||
        spy_copy->sensor_w != 2656U || spy_copy->dmm_probed != 1U ||
        spy_copy->dmm_usable_count != 2U) {
        fprintf(stderr, "FAIL: read_spy_snapshot verification failed\n");
        return 1;
    }
    HOST_STORE_REL(&shared_ctrl.host_cmd, (uint32_t)A7R3_CMD_DISARM);
    for (int w = 0; w < 100 && HOST_LOAD_ACQ(&shared_ctrl.state) != (uint32_t)A7R3_REC_IDLE; ++w) {
        host_sleep_1ms();
    }
    if (HOST_LOAD_ACQ(&shared_ctrl.state) != (uint32_t)A7R3_REC_IDLE) {
        fprintf(stderr, "FAIL: exiting SPY_ONLY back to IDLE failed\n");
        return 1;
    }

    /* Enable cRAW (0 -> 1) and verify all 4 items are interactive & cycleable */
    if (dispatch_menu_cycle(&ctx, A7R3_TAB7_PROC_ENABLE, +1) != 1 ||
        ctx.api.get_val(&addon, A7R3_TAB7_PROC_ENABLE) != 1) {
        fprintf(stderr, "FAIL: enabling cRAW on Page 4 failed\n");
        return 1;
    }
    for (size_t i = 0U; i < 4U; ++i) {
        if (ctx.api.is_grayout(&addon, procs[i]) != 0) {
            fprintf(stderr, "FAIL: Page 4 enabled proc 0x%X still grayed\n", procs[i]);
            return 1;
        }
    }
    if (dispatch_menu_cycle(&ctx, A7R3_TAB7_PROC_PRESET, +1) != 1 ||
        ctx.api.set_val(&addon, A7R3_TAB7_PROC_PRESET, 0) != 0) {
        fprintf(stderr, "FAIL: cycling PRESET on Page 4 failed\n");
        return 1;
    }
    for (int w = 0; w < 100 && HOST_LOAD_ACQ(&shared_ctrl.state) != (uint32_t)A7R3_REC_ARMED; ++w) {
        host_sleep_1ms();
    }
    if (HOST_LOAD_ACQ(&shared_ctrl.state) != (uint32_t)A7R3_REC_ARMED) {
        fprintf(stderr, "FAIL: sim producer did not enter ARMED\n");
        return 1;
    }

    /* 2. Press MOVIE REC, stream >= 16 frames through RAM ADMA2 mock, then press STOP */
    if (ctx.api.on_rec_btn(&addon, NULL) != A7R3_OK) {
        fprintf(stderr, "FAIL: MOVIE REC start failed\n");
        return 1;
    }
    for (int w = 0; w < 500 && HOST_LOAD_ACQ(&shared_ctrl.written_frames) < 16U; ++w) {
        host_sleep_1ms();
    }
    if (HOST_LOAD_ACQ(&shared_ctrl.written_frames) < 16U) {
        fprintf(stderr, "FAIL: consumer wrote only %u frames\n",
                HOST_LOAD_ACQ(&shared_ctrl.written_frames));
        return 1;
    }

    /* Preset & ring-size rows must report grayout while recording */
    if (ctx.api.is_grayout(&addon, A7R3_TAB7_PROC_PRESET) != 1 ||
        ctx.api.is_grayout(&addon, A7R3_TAB7_PROC_RING_FRAMES) != 1) {
        fprintf(stderr, "FAIL: expected PRESET/RING grayout while recording\n");
        return 1;
    }

    if (ctx.api.on_rec_btn(&addon, NULL) != A7R3_OK) {
        fprintf(stderr, "FAIL: MOVIE REC stop failed\n");
        return 1;
    }
    for (int w = 0; w < 300 &&
         (HOST_LOAD_ACQ(&addon.clip_open) != 0U ||
          HOST_LOAD_ACQ(&addon.rec_requested) != 0U ||
          HOST_LOAD_ACQ(&shared_ctrl.state) != (uint32_t)A7R3_REC_ARMED);
         ++w) {
        host_sleep_1ms();
    }
    if (HOST_LOAD_ACQ(&addon.clip_open) != 0U || g_ram_fsys.open_handles != 0U) {
        fprintf(stderr, "FAIL: clip handles did not close cleanly\n");
        return 1;
    }

    /* 2B. Start a second active clip and trigger mid-recording standby (`on_power_inact`) */
    if (ctx.api.on_rec_btn(&addon, NULL) != A7R3_OK) {
        fprintf(stderr, "FAIL: 2nd MOVIE REC start failed\n");
        return 1;
    }
    for (int w = 0; w < 300 && HOST_LOAD_ACQ(&addon.clip_open) == 0U; ++w) {
        host_sleep_1ms();
    }
    if (HOST_LOAD_ACQ(&addon.clip_open) == 0U ||
        strcmp(host_ui_status(&ctx), "cRAW Recording (Page 4)") != 0) {
        fprintf(stderr, "FAIL: 2nd clip did not enter active recording state\n");
        return 1;
    }

    /* 3. Safe teardown while recording: stop accepting requests -> wait inflight == 0 -> standby -> join -> NO dlclose */
    HOST_STORE_REL(&ctx.accepting_requests, 0U);
    while (HOST_LOAD_ACQ(&ctx.inflight_callbacks) != 0U) {
        host_sleep_1ms();
    }
    if (dispatch_menu_cycle(&ctx, A7R3_TAB7_PROC_WAV_SYNC, +1) != -1) {
        fprintf(stderr, "FAIL: host accepted menu callback after shutdown gate closed\n");
        return 1;
    }

    ctx.api.on_power_inact(&addon);
    if (ctx.api.stop_and_join(&addon) != A7R3_OK ||
        HOST_LOAD_ACQ(&addon.worker_running) != 0U ||
        HOST_LOAD_ACQ(&addon.clip_open) != 0U ||
        g_ram_fsys.open_handles != 0U) {
        fprintf(stderr, "FAIL: worker mid-recording standby stop_and_join failed\n");
        return 1;
    }

    HOST_STORE_REL(&ctx.stop_sim, 1U);
    pthread_join(sim_tid, NULL);
    free(spy_copy);
    free(spy_snap_page);

    /* Intentionally DO NOT call dlclose(dl), matching im.elf resident .so safety rule! */
    printf("  [PASS] Pages 1-3 + Page 4 merged UI (LIRO offline & count=%u), SPY_ONLY seqlock, RAM rec (%u frames, %u batches), mid-rec standby teardown (NO dlclose)\n",
           (unsigned)root->sub_count,
           HOST_LOAD_ACQ(&shared_ctrl.written_frames),
           g_ram_fsys.direct_batches);
    return 0;
}
