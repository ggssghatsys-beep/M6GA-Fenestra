#include "port.h"
#include "catalog.h"
#include "boot_timing.h"
#include "fenestra_gate.h"
#include "../../card_boot_native.h"
#include "fenestra_memory.h"
extern int fx_card_port_boot_aborted(void);
extern int fx_card_port_card_mounted(void);
extern FxResult fx_card_port_claim_workers(void);
extern FxResult fx_card_port_close_start_window(void);
extern FxResult fx_card_port_confirm_workers(void);
extern int fx_card_port_can_start_workers(void);
extern int fx_card_port_workers_confirmed(void);
extern int fx_card_port_workers_can_run(void);

static _Atomic uint32_t media_removed_early;
static _Atomic uint32_t media_epoch_early;
static _Atomic uint32_t card_io_rejected_early;
static _Atomic uint32_t media_first_error_early;
static _Atomic uint32_t media_stop_early;

/* Worker slots = boot-time plugin count + spares for hot loads. The owner /
 * menu binding tables hold 32 entries, so slots never exceed 32 either. */
enum { HOT_SPARE_SLOTS = 8u, HOT_MAX_SLOTS = 32u };
static uint32_t hot_capacity;

int fx_z63_port_can_start_workers(void) {
    return fx_card_port_can_start_workers() && fx_card_port_card_mounted();
}

int fx_z63_port_admits_modules(void) {
    return fx_z63_data_service_guard_active() && fx_card_port_workers_can_run() && fx_card_port_card_mounted();
}

static int safe_mode_requested(void) {
    /* The dedicated DISP/BACK key is sampled by the stock early input path and
     * is not used by card mount. Platform-specific builds may override this. */
    extern int fx_card_boot_safe_key_held(void) __attribute__((weak));
    return fx_card_boot_safe_key_held && fx_card_boot_safe_key_held();
}

static void signal_stop(FxZ63PortState *state) {
    uint32_t n=atomic_load_explicit(&state->worker_count,memory_order_acquire);
    if (!state->workers) return;
    for(uint32_t i=0u;i<n;++i)fx_z63_worker_request_stop(state->workers[i]);
}

void fx_z63_port_merge_early_media(FxZ63PortState *state) {
    if (!state) return;
    const uint32_t epoch = atomic_exchange_explicit(&media_epoch_early, 0u, memory_order_acq_rel);
    const uint32_t rejected = atomic_exchange_explicit(&card_io_rejected_early, 0u, memory_order_acq_rel);
    const uint32_t first_error = atomic_exchange_explicit(&media_first_error_early, 0u, memory_order_acq_rel);
    const uint32_t removed = atomic_exchange_explicit(&media_removed_early, 0u, memory_order_acq_rel);
    const uint32_t stop = atomic_exchange_explicit(&media_stop_early, 0u, memory_order_acq_rel);
    if (epoch) atomic_fetch_add_explicit(&state->media_epoch, epoch, memory_order_acq_rel);
    if (rejected) atomic_fetch_add_explicit(&state->card_io_rejected, rejected, memory_order_relaxed);
    if (first_error) {
        uint32_t empty = 0u;
        (void)atomic_compare_exchange_strong_explicit(&state->media_first_error, &empty, first_error,
                                                      memory_order_release, memory_order_relaxed);
        atomic_store_explicit(&state->media_error_observed, first_error, memory_order_release);
    }
    if (removed || stop) {
        atomic_store_explicit(&state->media_removed, 1u, memory_order_release);
        atomic_fetch_or_explicit(&state->settings, FX_Z63_SETTINGS_STOP, memory_order_acq_rel);
        signal_stop(state);
    }
}

int fx_z63_port_media_removed(void) {
    FxZ63PortState *state = fx_z63_port_state();
    return state ? atomic_load_explicit(&state->media_removed, memory_order_acquire) != 0u :
        atomic_load_explicit(&media_removed_early, memory_order_acquire) != 0u;
}

void fx_z63_port_media_latch(FxZ63PortState *state, uint32_t error) {
    if (!state) state = fx_z63_port_state();
    if (!state) {
        uint32_t expected = 0u;
        if (atomic_compare_exchange_strong_explicit(&media_removed_early, &expected, 1u,
                                                   memory_order_acq_rel, memory_order_acquire)) {
            atomic_fetch_add_explicit(&media_epoch_early, 1u, memory_order_acq_rel);
            atomic_store_explicit(&media_first_error_early, error, memory_order_release);
        }
        atomic_store_explicit(&media_stop_early, 1u, memory_order_release);
        return;
    }
    uint32_t expected = 0u;
    if (atomic_compare_exchange_strong_explicit(&state->media_removed, &expected, 1u,
                                               memory_order_acq_rel,
                                               memory_order_acquire)) {
        atomic_fetch_add_explicit(&state->media_epoch, 1u, memory_order_acq_rel);
        atomic_store_explicit(&state->media_first_error, error, memory_order_release);
    }
    atomic_store_explicit(&state->media_error_observed, error, memory_order_release);
    atomic_fetch_or_explicit(&state->settings, FX_Z63_SETTINGS_STOP, memory_order_acq_rel);
    signal_stop(state);
}

void fx_z63_port_media_reinsert(FxZ63PortState *state) {
    if (!state) state = fx_z63_port_state();
    if (!state) {
        if (atomic_exchange_explicit(&media_removed_early, 0u, memory_order_acq_rel))
            atomic_fetch_add_explicit(&media_epoch_early, 1u, memory_order_acq_rel);
        atomic_store_explicit(&media_stop_early, 0u, memory_order_release);
        return;
    }
    if (atomic_exchange_explicit(&state->media_removed, 0u, memory_order_acq_rel))
        atomic_fetch_add_explicit(&state->media_epoch, 1u, memory_order_acq_rel);
    /* The stock error word may be sticky across a successful mount. Treat the
     * current first error as already observed so a stale value cannot relatch
     * the Port before a later CardRemove event arrives. */
    atomic_store_explicit(&state->media_error_observed,
                          atomic_load_explicit(&state->media_first_error, memory_order_acquire),
                          memory_order_release);
}

void fx_z63_port_card_io_rejected(void) {
    FxZ63PortState *state = fx_z63_port_state();
    if (state) atomic_fetch_add_explicit(&state->card_io_rejected, 1u, memory_order_relaxed);
    else atomic_fetch_add_explicit(&card_io_rejected_early, 1u, memory_order_relaxed);
}

static FxResult wait_for_window(void) {
    for(uint32_t i=0u;i<1000u;++i) {
        FxResult r=fx_card_port_claim_workers();
        if(r!=FX_STATE)return r;
        if(fx_card_port_boot_aborted())return FX_INTERRUPTED;
        r=fx_card_boot_wait_ms(0,5u);
        if(r!=FX_OK)return r;
    }
    return FX_TIMEOUT;
}

/* One shared budget for every entry: a late or stuck plugin never adds its
 * own timeout to the others, and at worst is isolated below. 25s matches
 * the loader stage deadline when 23 plugins contend on a slow real-card FS. */
enum { ENTRY_WAIT_TICKS=5000u, ENTRY_WAIT_MS=5u };

static FxZ63StartupDiag s_startup_diag;

void fx_z63_startup_diag(FxZ63StartupDiag *out) {
    if (out) *out = s_startup_diag;
}

static void record(FxZ63PortState *state,uint32_t index,const char *name,uint32_t stage,FxResult result,
                   uint32_t phase,uint64_t began,const FxZ63PluginFail *fail) {
    if(!state->plugin_results)return;
    FxZ63PluginResult *out=&state->plugin_results[index];
    for(uint32_t i=0u;name[i] && i+1u<sizeof(out->name);++i)out->name[i]=name[i];
    out->result=(uint32_t)result;
    out->phase=phase;
    out->elapsed_ms=(uint32_t)(fx_card_boot_clock_ms(0)-began);
    if(fail)out->fail=*fail;
    /* Payload first, stage last: a reader that sees a non-zero stage sees a
     * complete record. */
    atomic_store_explicit(&out->stage,stage,memory_order_release);
}

static uint32_t recorded(const FxZ63PortState *state,uint32_t index) {
    return state->plugin_results && atomic_load_explicit(&state->plugin_results[index].stage,memory_order_acquire);
}

/* The debug bridge is the only way to read a boot back, so it must not sit
 * behind another plugin's card reads. Moved to the front, order of the rest
 * kept. */
static void bridge_ahead(FxModuleInventory *inventory) {
    FxDiscoveredModule *entries=inventory->entries;
    if(!entries)return;
    for(uint32_t i=1u;i<inventory->count;++i) {
        /* id is a NUL-padded 32-byte name, so a sized compare is an exact match. */
        if(memcmp(entries[i].id,"debug_bridge",sizeof("debug_bridge")) &&
           memcmp(entries[i].id,"dbgbrdg",sizeof("dbgbrdg")))continue;
        FxDiscoveredModule bridge=entries[i];
        memmove(&entries[1u],&entries[0u],i*sizeof(*entries));
        entries[0u]=bridge;
        break;
    }
}

/* Each worker loads its package on its own task; starting them all before
 * waiting overlaps the per-module card reads instead of serialising them.
 * A failed create is recorded and the remaining plugins still start. */
static void start_workers(FxZ63PortState *state,const FxModuleInventory *inventory,uint32_t *started,uint64_t began) {
    for(uint32_t i=0u;i<inventory->count;++i) {
        const FxDiscoveredModule *entry=&inventory->entries[i];
        if(entry->entry_abi!=FX_MODULE_ENTRY_SERVICES)continue;
        uint32_t index=*started;
        /* A feature switched off at boot keeps its catalog/menu row but does
         * not start a worker or claim runtime memory. Its package mapping is
         * recorded now so the background load works when it is enabled. */
        int deferred=0;
        if(atomic_load_explicit(&state->fenestra_booted,memory_order_acquire)) {
            uint32_t feature=fx_z63_catalog_feature_for_file(entry->file);
            if(feature) {
                (void)fx_z63_worker_remember_feature_file(feature,entry->file);
                if(!fx_z63_fenestra_gate_feature_enabled(state,feature))deferred=1;
            }
        }
        if(deferred) {
            record(state,index,entry->file,FX_Z63_PLUGIN_DEFERRED,FX_OK,0u,began,0);
            ++*started;
            continue;
        }
        FxZ63PluginFail fail={0};
        FxResult r=fx_z63_worker_start(entry,index+1u,1u,&state->workers[index],&fail);
        /* How many workers already existed when this one was refused. */
        uint32_t created=0u;
        for(uint32_t j=0u;j<index;++j)created+=state->workers[j]!=0;
        fail.created=created;
        if(state->workers[index])atomic_store_explicit(&state->worker_count,index+1u,memory_order_release);
        if(r!=FX_OK)record(state,index,entry->file,FX_Z63_PLUGIN_CREATE_FAILED,r,
                           fx_z63_worker_phase(state->workers[index]),began,&fail);
        ++*started;
    }
}

/* Waits for every started worker inside one shared budget. A worker that
 * faulted, stopped or did not enter in time is isolated on its own; the rest
 * keep running. Returns FX_OK when at least one plugin entered.
 *
 * Stop exactly the failing plugin. Its task may still be loading or parking:
 * the stack, buffers and session stay owned by the worker until reboot and
 * the worker's own finish() releases its service state, so nothing is freed
 * here and no lock is left held. */
static FxResult wait_entries(FxZ63PortState *state,uint32_t started,uint64_t began) {
    uint32_t entered=0u,done=0u,timed_out=0u,interrupted=0u,deferred=0u;
    for(uint32_t i=0u;i<started;++i)if(recorded(state,i)) {
        ++done;
        if(state->plugin_results &&
           atomic_load_explicit(&state->plugin_results[i].stage,memory_order_acquire)==FX_Z63_PLUGIN_DEFERRED)
            ++deferred;
    }
    for(uint32_t tick=0u;tick<ENTRY_WAIT_TICKS && done<started;++tick) {
        if(!fx_z63_port_can_start_workers()) {
            interrupted=1u;
            break;
        }
        for(uint32_t i=0u;i<started;++i) {
            if(recorded(state,i))continue;
            FxZ63ModuleWorker *worker=state->workers[i];
            uint32_t phase=fx_z63_worker_phase(worker);
            if(phase==FX_Z63_WORKER_FAULT || phase==FX_Z63_WORKER_STOPPED) {
                fx_z63_worker_request_stop(worker);
                record(state,i,fx_z63_worker_name(worker),FX_Z63_PLUGIN_ISOLATED,fx_z63_worker_result(worker),phase,began,0);
                ++done;
            } else if(fx_z63_worker_entered(worker)) {
                record(state,i,fx_z63_worker_name(worker),FX_Z63_PLUGIN_ENTERED,FX_OK,phase,began,0);
                ++done;++entered;
            }
        }
        FxResult r=fx_card_boot_wait_ms(0,ENTRY_WAIT_MS);
        if(r!=FX_OK) { interrupted=1u; break; }
    }
    for(uint32_t i=0u;i<started;++i) {
        if(recorded(state,i))continue;
        ++timed_out;
        fx_z63_worker_request_stop(state->workers[i]);
        record(state,i,fx_z63_worker_name(state->workers[i]),FX_Z63_PLUGIN_ISOLATED,
               interrupted?FX_INTERRUPTED:FX_TIMEOUT,
               fx_z63_worker_phase(state->workers[i]),began,0);
    }
    s_startup_diag.entered_count=entered;
    s_startup_diag.failed_count=started>=entered+deferred?started-entered-deferred:0u;
    s_startup_diag.timed_out=timed_out;
    /* Keep already-entered healthy plugins running if only slow/late ones missed
     * the budget; tear down all only when boot was aborted or media removed. */
    if(interrupted && (fx_card_port_boot_aborted() || fx_z63_port_media_removed()))
        return FX_INTERRUPTED;
    return (entered||deferred)?FX_OK:(interrupted?FX_INTERRUPTED:FX_IO);
}

uint32_t fx_z63_plugin_result_count(const FxZ63PortState *state) {
    return state?atomic_load_explicit(&state->plugin_result_count,memory_order_acquire):0u;
}

int fx_z63_plugin_result_get(const FxZ63PortState *state,uint32_t index,FxZ63PluginResult *out) {
    if(!out || index>=fx_z63_plugin_result_count(state) || !state->plugin_results ||
       !atomic_load_explicit(&state->plugin_results[index].stage,memory_order_acquire))return 0;
    const FxZ63PluginResult *in=&state->plugin_results[index];
    memset(out,0,sizeof(*out));
    for(uint32_t i=0u;in->name[i];++i)out->name[i]=in->name[i];
    out->stage=atomic_load_explicit(&in->stage,memory_order_relaxed);
    out->result=in->result;
    out->phase=in->phase;
    out->elapsed_ms=in->elapsed_ms;
    out->fail=in->fail;
    return 1;
}

/* Only the offline probe calls this; the debug backend keeps the reference so
 * --gc-sections retains it without changing section retain semantics. */
int fx_z63_plugin_stack_water(const FxZ63PortState *state,uint32_t index,
                              uint32_t *native_used,uint32_t *user_used) {
    if(native_used)*native_used=0u;
    if(user_used)*user_used=0u;
    if(!state || !state->workers || index>=atomic_load_explicit(&state->worker_count,memory_order_acquire))return 0;
    fx_z63_worker_stack_water(state->workers[index],native_used,user_used);
    return state->workers[index]!=0;
}

static FxResult start_inventory(FxZ63PortState *state,FxModuleInventory *inventory) {
    uint32_t count=0u;
    for(uint32_t i=0u;i<inventory->count;++i)
        if(inventory->entries[i].entry_abi==FX_MODULE_ENTRY_SERVICES)++count;
    if(!count)return FX_EMPTY;
    if(count>FX_MODULE_OWNER_LIMIT)return FX_BUDGET;
    /* Spare slots let plugins that arrive on the card later be hot-loaded. */
    hot_capacity=count+HOT_SPARE_SLOTS;
    if(hot_capacity>HOT_MAX_SLOTS)hot_capacity=HOT_MAX_SLOTS;
    uint32_t bytes=hot_capacity*(uint32_t)sizeof(*state->workers);
    state->workers=fx_card_boot_allocate(0,bytes);
    if(!state->workers){hot_capacity=0u;return FX_BUDGET;}
    memset(state->workers,0,bytes);
    /* Best effort: isolation works without the record table. */
    state->plugin_results=fx_card_boot_allocate(0,count*(uint32_t)sizeof(*state->plugin_results));
    if(state->plugin_results)memset(state->plugin_results,0,count*(uint32_t)sizeof(*state->plugin_results));
    FxResult r=fx_z63_startup_arm(state);
    s_startup_diag.arm_rc=(uint32_t)r;
    if(r!=FX_OK) {
        fx_card_boot_release(0,state->workers);
        state->workers=0;
        if(state->plugin_results)fx_card_boot_release(0,state->plugin_results);
        state->plugin_results=0;
        return r;
    }
    if (fx_z63_port_can_start_workers()) {
        /* Admit the first worker before run() checks module admission. */
        atomic_store_explicit(&state->nvm_guard_latched, 1u, memory_order_release);
    }
    uint32_t started=0u;
    uint64_t began=fx_card_boot_clock_ms(0);
    if(state->plugin_results)
        atomic_store_explicit(&state->plugin_result_count,count,memory_order_release);
    bridge_ahead(inventory);
    start_workers(state,inventory,&started,began);
    r=wait_entries(state,started,began);
    if(r==FX_OK) {
        /* Publish the journal state before the gate can hand it to shutdown. */
        fx_startup_running(&state->startup);
        r=fx_card_port_confirm_workers();
    }
    uint32_t live=0u;
    for(uint32_t i=0u;i<started;++i)live+=state->workers[i]!=0;
    if(r!=FX_OK && !live) {
        fx_card_boot_release(0,state->workers);
        state->workers=0;
        hot_capacity=0u;
        if(state->plugin_results)fx_card_boot_release(0,state->plugin_results);
        state->plugin_results=0;
    }
    return r;
}

void fx_z63_startup_activate(FxZ63PortState *state) {
    if (safe_mode_requested()) {
        atomic_store_explicit(&state->journal_status, FX_Z63_JOURNAL_OFF, memory_order_release);
        atomic_store_explicit(&state->maintenance_ticks, 0x0f0u, memory_order_release);
        return;
    }
    if(atomic_load_explicit(&state->journal_status,memory_order_acquire)!=FX_Z63_JOURNAL_ON)
        return;
    atomic_store_explicit(&state->maintenance_ticks, 0x110u, memory_order_release);
    memset(&s_startup_diag, 0, sizeof(s_startup_diag));
    fx_z63_timing_begin();
    FxResult window = wait_for_window();
    fx_z63_timing_end(FX_T_WAIT_WINDOW);
    s_startup_diag.window_rc=(uint32_t)window;
    atomic_store_explicit(&state->maintenance_ticks, 0x120u | (uint32_t)window, memory_order_release);
    if(window!=FX_OK)return;
    FxModuleInventory inventory={0};
    atomic_store_explicit(&state->maintenance_ticks, 0x130u, memory_order_release);
    fx_z63_timing_begin();
    FxResult r=fx_z63_catalog_collect(&inventory);
    fx_z63_timing_end(FX_T_CATALOG);
    s_startup_diag.catalog_rc=(uint32_t)r;
    atomic_store_explicit(&state->maintenance_ticks, 0x140u | (uint32_t)r, memory_order_release);
    if(r==FX_OK) {
        atomic_store_explicit(&state->maintenance_ticks, 0x150u, memory_order_release);
        fx_z63_timing_begin();
        r=start_inventory(state,&inventory);
        fx_z63_timing_end(FX_T_WORKERS);
        s_startup_diag.start_rc=(uint32_t)r;
        atomic_store_explicit(&state->maintenance_ticks, 0x160u | (uint32_t)r, memory_order_release);
    }
    fx_modules_destroy(&inventory);
    if(r==FX_EMPTY)(void)fx_card_port_close_start_window();
    if(r==FX_CLOSE)atomic_store_explicit(&state->journal_status,FX_Z63_JOURNAL_CLOSE,memory_order_release);
    if(r!=FX_OK)signal_stop(state);
    atomic_store_explicit(&state->maintenance_ticks, 0x1ffu, memory_order_release);
}

void fx_z63_startup_stop(FxZ63PortState *state) {
    if(!state)return;
    atomic_fetch_or_explicit(&state->settings,FX_Z63_SETTINGS_STOP,memory_order_acq_rel);
    signal_stop(state);
    if(atomic_exchange_explicit(&state->cleanup_claimed,1u,memory_order_acq_rel))return;
    int confirmed=fx_card_port_workers_confirmed();
    uint32_t count=confirmed?atomic_load_explicit(&state->worker_count,memory_order_acquire):0u;
    for(uint32_t i=0u;i<100u;++i) {
        uint32_t stopped=0u;
        for(uint32_t j=0u;j<count;++j) {
            uint32_t phase=fx_z63_worker_phase(state->workers[j]);
            /* A faulted plugin already ran finish() and only parks, so it cannot hold the shutdown flag hostage. */
            if(phase==FX_Z63_WORKER_FAULT || phase==FX_Z63_WORKER_STOPPED)++stopped;
        }
        if(stopped==count) {
            /* Own the card until shutdown completes, including flag removal. */
            uint32_t unlocked=0u;
            if(!atomic_compare_exchange_strong(&state->catalog_lock,&unlocked,1u)) {
                if(fx_card_boot_wait_ms(0,5u)!=FX_OK)return;
                continue;
            }
            if(confirmed && atomic_load_explicit(&state->journal_status,memory_order_acquire)!=FX_Z63_JOURNAL_CLOSE)
                (void)fx_z63_startup_clean_shutdown(state);
            return;
        }
        if(fx_card_boot_wait_ms(0,5u)!=FX_OK)return;
    }
}

/* ---- Hot plugin lifecycle ------------------------------------------------
 *
 * Menu rows and the USB DevTool only latch a request (fx_z63_hot_request);
 * the settings worker does the card I/O and the worker hand-off in
 * fx_z63_hot_tick, 33 ms apart, so the menu thread never waits or reads the
 * card. One transition runs at a time: a load is "in flight" from the hand-off
 * until the worker entered, faulted or the shared entry budget expired.
 *
 * Stop = fx_z63_worker_request_stop(). The worker's own finish() runs
 * fx_service_stop -> fx_platform_stop, which detaches every hook, device and
 * provider lease the plugin owns and restores each preimage: the same
 * registry boot-time rollback uses, nothing is tracked a second time. The
 * carrier task then parks the worker and the next tick releases its scope
 * block and record (fx_z63_worker_reclaim). Nothing is released while any
 * task, hook, callback or continuation can still reference it.
 */
#define HOT_IDLE UINT32_MAX
static _Atomic uint32_t hot_reload_all;
/* Bit per catalog feature (0..63): hot_want = load it, hot_restart = stop the
 * running copy first. RELOAD_ALL restarts everything that is running. */
static _Atomic uint64_t hot_want, hot_restart;
/* Bit per feature whose card package passed fx_z63_catalog_verify in this
 * request; the following load skips a second full package read. */
static _Atomic uint64_t hot_verified;
/* A feature switched off is stopped only after this grace period, so a
 * plugin that polls the gate can finish its own restore (config write-back,
 * RESTORE call) before its hooks are detached for it. The worker's idle poll
 * is at most 100 ms, so one second gives about ten poll slices. */
#define HOT_STOP_GRACE_MS 1000u
static _Atomic uint64_t hot_stop_deadline[64u];
static struct {
    uint32_t slot;
    _Atomic uint32_t active;
    uint64_t began;
} hot_flight;

uint32_t fx_z63_hot_busy(const FxZ63PortState *state) {
    if (!state || !atomic_load_explicit(&state->app_ready, memory_order_acquire) ||
        !fx_card_port_card_mounted() || fx_z63_port_media_removed() ||
        fx_card_port_boot_aborted() || !fx_z63_port_admits_modules())
        return FX_Z63_HOT_ERR_NOT_READY;
    if ((atomic_load_explicit(&state->settings, memory_order_acquire) & FX_Z63_SETTINGS_STOP) ||
        atomic_load_explicit(&state->cleanup_claimed, memory_order_acquire) ||
        atomic_load_explicit(&state->debug_lock, memory_order_acquire) ||
        atomic_load_explicit(&state->catalog_lock, memory_order_acquire) ||
        atomic_load_explicit(&state->fn3_cfg_lock, memory_order_acquire) ||
        atomic_load_explicit(&state->raw_quality_lock, memory_order_acquire) ||
        atomic_load_explicit(&state->video_lock, memory_order_acquire) ||
        atomic_load_explicit(&state->color_lock, memory_order_acquire) ||
        atomic_load_explicit(&state->assets_lock, memory_order_acquire) ||
        atomic_load_explicit(&state->photo.lock, memory_order_acquire) ||
        atomic_load_explicit(&state->photo_enhance.lock, memory_order_acquire) ||
        atomic_load_explicit(&state->photo.routeb_buffer, memory_order_acquire) != 0u ||
        state->precapture.used != 0u)
        return FX_Z63_HOT_ERR_BUSY;
    if (fx_z63_item51_record_busy() ||
        atomic_load_explicit(&state->record.requested, memory_order_acquire) ||
        atomic_load_explicit(&state->record.bound, memory_order_acquire) != 0u)
        return FX_Z63_HOT_ERR_BUSY;
    return FX_Z63_HOT_OK;
}

/* Read-only view for DIAG, the USB DevTool and the QEMU harness: the five
 * counters plus live workers, parked-but-unreleased workers and the heap the
 * parked ones still hold. Written fields are read with plain loads; every
 * writer stores whole 32-bit words, so a reader sees an old or new value. */
void fx_z63_hot_snapshot(const FxZ63PortState *state, FxZ63HotSnapshot *out) {
    if (!out) return;
    memset(out, 0, sizeof(*out));
    if (!state) return;
    out->loads = state->hot_loads;
    out->stops = state->hot_stops;
    out->reclaims = state->hot_reclaims;
    out->failed = state->hot_failed;
    out->last_rc = state->hot_last_rc;
    out->heap_reserved = fx_z63_worker_heap_reserved();
    uint32_t count = state->workers ? atomic_load_explicit(&state->worker_count, memory_order_acquire) : 0u;
    for (uint32_t i = 0u; i < count; ++i) {
        FxZ63ModuleWorker *worker = state->workers[i];
        if (!worker) continue;
        ++out->workers;
        if (fx_z63_worker_stopping(worker)) ++out->stopping;
        if (fx_z63_worker_parked(worker)) ++out->parked;
        if (fx_z63_worker_needs_reboot(worker)) ++out->needs_reboot;
    }
    out->flight = atomic_load_explicit(&hot_flight.active, memory_order_acquire) ? 1u : 0u;
}

static uint32_t hot_note(FxZ63PortState *state, uint32_t rc) {
    state->hot_last_rc = rc;
    if (rc != FX_Z63_HOT_OK) ++state->hot_failed;
    return rc;
}

int fx_z63_hot_stop_feature(FxZ63PortState *state, uint32_t feature_id) {
    if (!state || !feature_id || feature_id > 63u) return 0;
    if (!fx_z63_worker_for_feature(feature_id)) return 0;
    uint64_t now = fx_card_boot_clock_ms(0), at = now + HOT_STOP_GRACE_MS;
    uint64_t existing = atomic_load_explicit(&hot_stop_deadline[feature_id], memory_order_acquire);
    if (!existing) atomic_store_explicit(&hot_stop_deadline[feature_id], at, memory_order_release);
    return 1;
}

uint32_t fx_z63_hot_request(FxZ63PortState *state, uint32_t op, uint32_t feature_id) {
    uint32_t rc = fx_z63_hot_busy(state);
    if (rc != FX_Z63_HOT_OK) return rc;
    if (op == FX_Z63_HOT_OP_RELOAD_ALL) {
        atomic_store_explicit(&hot_reload_all, 1u, memory_order_release);
        return FX_Z63_HOT_OK;
    }
    if ((op != FX_Z63_HOT_OP_LOAD && op != FX_Z63_HOT_OP_RELOAD) || !feature_id || feature_id > 63u)
        return FX_Z63_HOT_ERR_ARGUMENT;
    if (!fx_z63_worker_feature_file(feature_id)) return FX_Z63_HOT_ERR_ARGUMENT;
    if (atomic_load_explicit(&state->fenestra_booted, memory_order_acquire) &&
        !fx_z63_fenestra_gate_feature_enabled(state, feature_id))
        return FX_Z63_HOT_ERR_ARGUMENT;
    if (op == FX_Z63_HOT_OP_RELOAD)
        atomic_fetch_or_explicit(&hot_restart, UINT64_C(1) << feature_id, memory_order_acq_rel);
    atomic_fetch_or_explicit(&hot_want, UINT64_C(1) << feature_id, memory_order_release);
    return FX_Z63_HOT_OK;
}

void fx_z63_hot_latch_load(FxZ63PortState *state, uint32_t feature_id) {
    if (!state || !feature_id || feature_id > 63u) return;
    if (!fx_z63_worker_feature_file(feature_id)) return;
    atomic_fetch_or_explicit(&hot_want, UINT64_C(1) << feature_id, memory_order_release);
}

/* Releases every parked worker. Returns how many were reclaimed. */
static uint32_t hot_reclaim(FxZ63PortState *state) {
    uint32_t count = atomic_load_explicit(&state->worker_count, memory_order_acquire), reclaimed = 0u;
    for (uint32_t i = 0u; i < count; ++i) {
        FxZ63ModuleWorker *worker = state->workers[i];
        if (worker && fx_z63_worker_stopping(worker) && !fx_z63_worker_needs_reboot(worker))
            reclaimed += (uint32_t)fx_z63_worker_reclaim(&state->workers[i]);
    }
    state->hot_reclaims += reclaimed;
    return reclaimed;
}

/* RELOAD_ALL: packages to start again once their running copy parked. */
enum { HOT_ALL_FILES = 32u, HOT_ENTRY_BUDGET_MS = ENTRY_WAIT_TICKS * ENTRY_WAIT_MS };
static char hot_all_files[HOT_ALL_FILES][FX_MODULE_FILE_BYTES];
static uint32_t hot_all_count;

static int file_running(FxZ63PortState *state, const char *file) {
    uint32_t count = atomic_load_explicit(&state->worker_count, memory_order_acquire);
    for (uint32_t i = 0u; i < count; ++i) {
        FxZ63ModuleWorker *worker = state->workers[i];
        if (!worker) continue;
        const char *name = fx_z63_worker_name(worker);
        uint32_t k = 0u;
        while (name[k] && name[k] == file[k]) ++k;
        if (!name[k] && !file[k]) return 1;
    }
    return 0;
}

/* Verifies the package on the card, then hands it to a free worker slot. The
 * catalog is collected fresh, so a replaced file is what gets loaded. */
static uint32_t hot_load_file(FxZ63PortState *state, const char *file, int preverified) {
    uint32_t bytes = 0u;
    uint8_t digest[32];
    if (!preverified) {
        FxResult verified = fx_z63_catalog_verify(file, &bytes, digest);
        if (verified != FX_OK) return hot_note(state, FX_Z63_HOT_ERR_START);
    }
    FxModuleInventory inventory = {0};
    FxResult collected = fx_z63_catalog_collect(&inventory);
    if (collected != FX_OK) return hot_note(state, FX_Z63_HOT_ERR_START);
    uint32_t rc = FX_Z63_HOT_ERR_ARGUMENT;
    for (uint32_t i = 0u; i < inventory.count && rc != FX_Z63_HOT_OK; ++i) {
        const FxDiscoveredModule *entry = &inventory.entries[i];
        const char *name = entry->file;
        uint32_t k = 0u;
        while (name[k] && name[k] == file[k]) ++k;
        if (name[k] || file[k] || entry->entry_abi != FX_MODULE_ENTRY_SERVICES) continue;
        for (uint32_t slot = 0u; slot < hot_capacity; ++slot) {
            if (state->workers[slot]) continue;
            FxZ63PluginFail fail = {0};
            FxResult started = fx_z63_worker_start(entry, slot + 1u, 1u, &state->workers[slot], &fail);
            if (started != FX_OK) {
                rc = fail.kind == FX_Z63_PLUGIN_FAIL_BUDGET ? FX_Z63_HOT_ERR_MEMORY : FX_Z63_HOT_ERR_START;
                break;
            }
            if (slot >= atomic_load_explicit(&state->worker_count, memory_order_acquire))
                atomic_store_explicit(&state->worker_count, slot + 1u, memory_order_release);
            hot_flight.slot = slot;
            hot_flight.began = fx_card_boot_clock_ms(0);
            atomic_store_explicit(&hot_flight.active, 1u, memory_order_release);
            rc = FX_Z63_HOT_OK;
            break;
        }
        if (rc != FX_Z63_HOT_OK && !atomic_load_explicit(&hot_flight.active, memory_order_acquire))
            rc = FX_Z63_HOT_ERR_MEMORY; /* no free slot */
    }
    fx_modules_destroy(&inventory);
    return hot_note(state, rc);
}

/* Waits for the in-flight load inside the shared entry budget. */
static void hot_flight_tick(FxZ63PortState *state) {
    if (!atomic_load_explicit(&hot_flight.active, memory_order_acquire)) return;
    FxZ63ModuleWorker *worker = state->workers[hot_flight.slot];
    uint32_t phase = fx_z63_worker_phase(worker);
    uint64_t now = fx_card_boot_clock_ms(0);
    int done = 0u;
    if (phase == FX_Z63_WORKER_FAULT || phase == FX_Z63_WORKER_STOPPED) {
        fx_z63_worker_request_stop(worker);
        if (!fx_z63_worker_entered(worker)) (void)hot_note(state, FX_Z63_HOT_ERR_START);
        done = 1u;
    }
    else if (fx_z63_worker_entered(worker)) {
        ++state->hot_loads;
        done = 1u;
    } else if (now < hot_flight.began || now - hot_flight.began >= HOT_ENTRY_BUDGET_MS) {
        fx_z63_worker_request_stop(worker);
        hot_note(state, FX_Z63_HOT_ERR_START);
        done = 1u;
    }
    if (done) atomic_store_explicit(&hot_flight.active, 0u, memory_order_release);
}

void fx_z63_hot_tick(FxZ63PortState *state) {
    if (!state || !state->workers) return;
    hot_reclaim(state);
    hot_flight_tick(state);
    /* One transition at a time; requests stay latched until the gates open. */
    if (atomic_load_explicit(&hot_flight.active, memory_order_acquire) ||
        fx_z63_hot_busy(state) != FX_Z63_HOT_OK)
        return;
    /* Grace expired: stop the feature's worker. The park and the release
     * follow in later ticks. */
    {
        uint64_t now = fx_card_boot_clock_ms(0);
        for (uint32_t feature = 1u; feature < 64u; ++feature) {
            uint64_t at = atomic_load_explicit(&hot_stop_deadline[feature], memory_order_acquire);
            if (!at || (int64_t)(now - at) < 0) continue;
            atomic_store_explicit(&hot_stop_deadline[feature], 0u, memory_order_release);
            /* Switched back on inside the grace period: keep the live copy. */
            if (!atomic_load_explicit(&state->fenestra_booted, memory_order_acquire) ||
                fx_z63_fenestra_gate_feature_enabled(state, feature)) continue;
            if (fx_z63_worker_stop_feature(feature)) ++state->hot_stops;
        }
    }
    /* RELOAD_ALL: verify every running package on the card before stopping
     * any of them. A package that fails manifest/hash/version checks keeps
     * its running copy; verified packages are remembered for reload. */
    if (atomic_exchange_explicit(&hot_reload_all, 0u, memory_order_acq_rel)) {
        hot_all_count = 0u;
        uint32_t count = atomic_load_explicit(&state->worker_count, memory_order_acquire);
        for (uint32_t i = 0u; i < count && hot_all_count < HOT_ALL_FILES; ++i) {
            FxZ63ModuleWorker *worker = state->workers[i];
            if (!worker || fx_z63_worker_stopping(worker)) continue;
            const char *name = fx_z63_worker_name(worker);
            uint32_t bytes = 0u;
            uint8_t digest[32];
            if (fx_z63_catalog_verify(name, &bytes, digest) != FX_OK) {
                (void)hot_note(state, FX_Z63_HOT_ERR_START);
                continue;
            }
            char *dst = hot_all_files[hot_all_count];
            uint32_t k = 0u;
            for (; k < FX_MODULE_FILE_BYTES - 1u && name[k]; ++k) dst[k] = name[k];
            dst[k] = 0;
            fx_z63_worker_request_stop(worker);
            ++hot_all_count;
            ++state->hot_stops;
        }
    }
    /* Feature RELOAD: verify the replacement first; the running copy stays
     * untouched when the new package does not verify. */
    uint64_t restart = atomic_load_explicit(&hot_restart, memory_order_acquire);
    while (restart) {
        uint32_t feature = (uint32_t)__builtin_ctzll(restart);
        restart &= restart - 1u;
        atomic_fetch_and_explicit(&hot_restart, ~(UINT64_C(1) << feature), memory_order_acq_rel);
        uint32_t bytes = 0u;
        uint8_t digest[32];
        if (fx_z63_catalog_verify(fx_z63_worker_feature_file(feature), &bytes, digest) != FX_OK) {
            atomic_fetch_and_explicit(&hot_want, ~(UINT64_C(1) << feature), memory_order_acq_rel);
            atomic_fetch_and_explicit(&hot_verified, ~(UINT64_C(1) << feature), memory_order_acq_rel);
            (void)hot_note(state, FX_Z63_HOT_ERR_START);
            continue;
        }
        atomic_fetch_or_explicit(&hot_verified, UINT64_C(1) << feature, memory_order_acq_rel);
        /* Verified: stop the old copy now. The want bit stays set, so the
         * load follows once the old copy parked and was released. */
        if (fx_z63_worker_stop_feature(feature)) ++state->hot_stops;
    }
    /* Loads: every feature whose copy is neither running nor parked. */
    uint64_t want = atomic_load_explicit(&hot_want, memory_order_acquire);
    while (want) {
        uint32_t feature = (uint32_t)__builtin_ctzll(want);
        want &= want - 1u;
        if (atomic_load_explicit(&state->fenestra_booted, memory_order_acquire) &&
            !fx_z63_fenestra_gate_feature_enabled(state, feature)) {
            atomic_fetch_and_explicit(&hot_want, ~(UINT64_C(1) << feature), memory_order_acq_rel);
            atomic_fetch_and_explicit(&hot_verified, ~(UINT64_C(1) << feature), memory_order_acq_rel);
            continue;
        }
        FxZ63ModuleWorker *running = fx_z63_worker_for_feature(feature);
        if (running) {
            if (fx_z63_worker_needs_reboot(running)) {
                /* Never load a second copy beside hooks a faulted plugin may
                 * still own; the feature stays unavailable until reboot. */
                atomic_store_explicit(&hot_stop_deadline[feature], 0u, memory_order_release);
                atomic_fetch_and_explicit(&hot_want, ~(UINT64_C(1) << feature), memory_order_acq_rel);
                atomic_fetch_and_explicit(&hot_verified, ~(UINT64_C(1) << feature), memory_order_acq_rel);
                continue;
            }
            /* Live copy: the arm was redundant, drop the latch. A stopping
             * or parked copy keeps the latch so the reload follows reclaim. */
            if (!fx_z63_worker_stopping(running) && !fx_z63_worker_parked(running)) {
                atomic_store_explicit(&hot_stop_deadline[feature], 0u, memory_order_release);
                atomic_fetch_and_explicit(&hot_want, ~(UINT64_C(1) << feature), memory_order_acq_rel);
                atomic_fetch_and_explicit(&hot_verified, ~(UINT64_C(1) << feature), memory_order_acq_rel);
            }
            continue;
        }
        const char *file = fx_z63_worker_feature_file(feature);
        if (file_running(state, file)) continue;
        atomic_fetch_and_explicit(&hot_want, ~(UINT64_C(1) << feature), memory_order_acq_rel);
        int preverified = (atomic_load_explicit(&hot_verified, memory_order_acquire) &
                           (UINT64_C(1) << feature)) != 0u;
        atomic_fetch_and_explicit(&hot_verified, ~(UINT64_C(1) << feature), memory_order_acq_rel);
        if (hot_load_file(state, file, preverified) != FX_Z63_HOT_OK) continue;
        if (atomic_load_explicit(&hot_flight.active, memory_order_acquire)) return;
    }
    /* RELOAD_ALL loads: one per tick once its old copy is gone. */
    for (uint32_t i = 0u; i < hot_all_count; ++i) {
        if (!hot_all_files[i][0] || file_running(state, hot_all_files[i])) continue;
        uint32_t rc = hot_load_file(state, hot_all_files[i], 1);
        hot_all_files[i][0] = 0;
        if (rc != FX_Z63_HOT_OK) continue;
        return;
    }
}

uint32_t fx_z63_hot_probe_max_free(uint32_t limit) {
    uint32_t lo = 0u, hi = limit;
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo + 1u) / 2u;
        void *probe = fx_card_boot_allocate(0, mid);
        if (probe) {
            fx_card_boot_release(0, probe);
            lo = mid;
        } else {
            hi = mid - 1u;
        }
    }
    return lo;
}
