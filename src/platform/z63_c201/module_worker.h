#ifndef FENESTRA_Z63_MODULE_WORKER_H
#define FENESTRA_Z63_MODULE_WORKER_H

#include "fenestra_services.h"
#include "z63_debug_bridge.h"

typedef struct FxZ63ModuleWorker FxZ63ModuleWorker;
enum {FX_Z63_WORKER_LOADING, FX_Z63_WORKER_ACTIVE, FX_Z63_WORKER_FINISHED, FX_Z63_WORKER_STOPPED, FX_Z63_WORKER_FAULT};
/* Runtime (hot) lifecycle result codes, mirrored into DIAG.TXT. */
enum {
    FX_Z63_HOT_OK = 0,
    FX_Z63_HOT_ERR_ARGUMENT,   /* unknown module id or feature */
    FX_Z63_HOT_ERR_BUSY,       /* recording, burst, card write, shutdown */
    FX_Z63_HOT_ERR_NOT_READY,  /* before APP_READY or with the card unmounted */
    FX_Z63_HOT_ERR_RUNNING,    /* the plugin already runs; nothing to do */
    FX_Z63_HOT_ERR_STATE,      /* a lifecycle transition is still in flight */
    FX_Z63_HOT_ERR_START,      /* the worker could not be created or did not enter */
    FX_Z63_HOT_ERR_MEMORY,     /* the stock-heap reserve refused the load */
};

/* Which step of fx_z63_worker_start failed, for a CREATE_FAILED plugin. */
enum {
    FX_Z63_PLUGIN_FAIL_NONE = 0u,
    FX_Z63_PLUGIN_FAIL_SCOPE_MEMORY,   /* package scope block was NULL */
    FX_Z63_PLUGIN_FAIL_WORKER_MEMORY,  /* worker record was NULL */
    FX_Z63_PLUGIN_FAIL_TASK_CREATE,    /* stock task create returned <= 0 */
    FX_Z63_PLUGIN_FAIL_TASK_RESUME,    /* stock task resume returned non-zero */
    FX_Z63_PLUGIN_FAIL_BUDGET,         /* stock-heap reserve would be crossed */
    FX_Z63_PLUGIN_FAIL_OTHER,          /* argument, admission, session init */
};
/* The stock allocation or RTOS call that failed; native is the raw stock
 * value (task id or resume code, 0 for a NULL allocation). */
typedef struct {
    uint32_t kind, requested, native, created;
} FxZ63PluginFail;
/* Stock-heap reserve. The stock allocator exposes no "bytes left" call, so
 * workers stop being created once this boot's running total would cross this
 * budget; the stock tasks that allocate after us must still get memory.
 * shortcut: a fixed budget measured on C2.01, raise/lower once the real heap
 * size is documented. */
enum { FX_Z63_PLUGIN_HEAP_BUDGET = 4u * 1024u * 1024u };

/* If the RTOS owns a task after a failed resume, *out remains owned until reboot. */
/* *fail (optional) says which stock call failed and with what value. */
FxResult fx_z63_worker_start(const FxDiscoveredModule *,uint32_t owner,uint32_t generation,FxZ63ModuleWorker **out,
                             FxZ63PluginFail *fail);
/* Records the package file that serves a catalog feature before the plugin
 * runs, so a feature left off at boot can be loaded when enabled later. */
int fx_z63_worker_remember_feature_file(uint32_t feature,const char *file);
void fx_z63_worker_request_stop(FxZ63ModuleWorker *);
uint32_t fx_z63_worker_phase(const FxZ63ModuleWorker *);
/* Result recorded by finish(); meaningful once the phase is FAULT/STOPPED. */
FxResult fx_z63_worker_result(const FxZ63ModuleWorker *);
/* Package file name copied from the catalog; "" when there is no worker. */
const char *fx_z63_worker_name(const FxZ63ModuleWorker *);
int fx_z63_worker_entered(const FxZ63ModuleWorker *);
uint32_t fx_z63_worker_ui_receipts(const FxZ63ModuleWorker *);
/* Milliseconds the worker spent reading, hashing and mapping its package. */
uint64_t fx_z63_worker_load_ms(const FxZ63ModuleWorker *);
/* Read-only stack high-water estimate in bytes (0 before the stack is used). */
void fx_z63_worker_stack_water(const FxZ63ModuleWorker *,uint32_t *native_used,uint32_t *user_used);
int fx_z63_worker_snapshot(const FxZ63ModuleWorker *, FxZ63DebugModule *);
int fx_z63_worker_set_runtime_enabled(FxZ63ModuleWorker *, uint32_t enabled);
uint32_t fx_z63_worker_runtime_enabled(const FxZ63ModuleWorker *);
/* Read-only snapshot of plugin stock-heap reserve claimed during this boot. */
uint32_t fx_z63_worker_heap_reserved(void);
/* 1 once the worker task has left its own stack: finish() ran and the task
 * parked on the Port's exit trampoline, so nothing references the worker or
 * scope block any more. Only then may fx_z63_worker_reclaim() run. */
int fx_z63_worker_parked(const FxZ63ModuleWorker *);
/* Releases the scope block, the worker record, the heap claim and the
 * owner/menu registrations of a parked worker that stopped cleanly (result
 * FX_OK). A faulted worker keeps its image, leases and stack for the rest of
 * the boot: *out becomes 0 and 1 is returned only when released. */
int fx_z63_worker_reclaim(FxZ63ModuleWorker **out);
/* 1 when the worker is faulted and therefore kept until reboot. */
int fx_z63_worker_needs_reboot(const FxZ63ModuleWorker *);
/* Stable module identity of the worker ("" for none). */
const char *fx_z63_worker_id(const FxZ63ModuleWorker *);

/* Menu event return path. A Port menu callback cannot call into EL0, so it
 * posts an FX_EVENT_ACTION to the worker that registered the catalog feature.
 * The registry is static and keyed by the owner id, so no FxZ63PortState
 * layout changes. Both return 1 when a worker accepted the event. */
int fx_z63_worker_bind_menu(uint32_t owner, uint32_t feature_id);
int fx_z63_worker_action_feature(uint32_t feature_id, uint32_t action);
/* Hot lifecycle helpers. The worker serving a catalog feature, or 0 when
 * that feature is not loaded right now; the package file a feature was
 * first served from, or 0 before any plugin registered it this boot. */
FxZ63ModuleWorker *fx_z63_worker_for_feature(uint32_t feature_id);
const char *fx_z63_worker_feature_file(uint32_t feature_id);
/* Requests a stop of the worker serving a feature. Returns 1 when the stop
 * was newly requested, 0 when no live worker serves it or it already stops. */
int fx_z63_worker_stop_feature(uint32_t feature_id);
/* 1 once a stop was requested for this worker. */
int fx_z63_worker_stopping(const FxZ63ModuleWorker *);

#endif
