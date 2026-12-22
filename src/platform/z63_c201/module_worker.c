#include "storage_paths.h"
#include "module_worker.h"
#include "module_session.h"
#include "port.h"
#include "sdk.h"
#include "task.h"
#include "../../card_boot_native.h"
#include "fenestra_memory.h"
#include "fenestra_worker_pace.h"

#if !defined(__aarch64__)
__attribute__((weak)) const uint8_t *fx_z63_session_package_digest(const FxZ63ModuleSession *session)
{
    (void)session;
    return 0;
}
#endif

/* Present only in the ProRes-enabled Port build. */
extern void fx_z63_prores_service(FxZ63PortState *) __attribute__((weak));

enum { MENU_BINDINGS=32u };

struct FxZ63ModuleWorker {
    _Atomic uint32_t phase,stop,entered,ui_puts,resume_uncertain,runtime_enabled;
    _Atomic uint32_t pending_action,parked;
    FxResult result;
    _Atomic uint32_t load_ms;
    FxPlatformOwner platform;
    FxServiceOwner service;
    FxZ63ModuleSession *session;
    FxZ63SessionBuffers buffers;
    FxDiscoveredModule entry;
    void *scope;
    uint32_t scope_bytes;
    struct FxZ63Slot *slot;
};

static _Atomic uint32_t heap_reserved;

/* Hot-load carrier tasks. The stock RTOS exposes no verified task delete or
 * exit, so a worker task is never destroyed: each slot keeps one small
 * permanent task that waits on its own 8 KiB stack. A load hands the slot a
 * freshly allocated scope block; the task switches onto that block's 32 KiB
 * native stack (the EL0 gate requires the SP inside the session block), runs
 * the plugin, and switches back once finish() returned. Only then is `parked`
 * published, after which the scope block and worker record are unreferenced
 * and can be released. Per slot the residue is one RTOS task object plus the
 * 8 KiB carrier stack, independent of how many plugins it carried. */
enum { SLOT_COUNT = MENU_BINDINGS, SLOT_STACK_BYTES = 8192u };
struct FxZ63Slot {
    _Atomic(uintptr_t) request; /* worker* handed to the carrier; 0 = idle */
    _Atomic uint32_t busy;      /* 1 from hand-off until the carrier parked it */
    FxZ63TaskScope task;
    void *stack;
};
static struct FxZ63Slot slots[SLOT_COUNT];

/* Fixed menu-action registry. Owner ids are assigned by fx_z63_worker_start,
 * which records owner -> worker here; z63.menu REGISTER then records which
 * catalog feature that owner owns. Both tables are static, so FxZ63PortState
 * keeps its layout. Lookups only read. */
static struct { _Atomic(uintptr_t) worker; uint32_t feature; } menu_bindings[MENU_BINDINGS];
static struct { _Atomic(uint32_t) owner; _Atomic(uintptr_t) worker; } owner_slots[MENU_BINDINGS];

/* Which package serves a catalog feature. Learned the first time a plugin
 * registers that feature through z63.menu; it survives the plugin being
 * stopped and reclaimed, so the feature can be loaded again by file name
 * without guessing the mapping from ids. */
enum { FEATURE_FILES=64u };
static struct { _Atomic uint32_t feature; char file[FX_MODULE_FILE_BYTES]; } feature_files[FEATURE_FILES];

static void feature_file_remember(uint32_t feature,const char *file) {
    for(uint32_t i=0u;i<FEATURE_FILES;++i) {
        uint32_t expected=0u;
        if(atomic_load_explicit(&feature_files[i].feature,memory_order_acquire)==feature)return;
        if(atomic_compare_exchange_strong_explicit(&feature_files[i].feature,&expected,feature,
               memory_order_acq_rel,memory_order_acquire)) {
            for(uint32_t k=0u;k<FX_MODULE_FILE_BYTES-1u && file[k];++k)feature_files[i].file[k]=file[k];
            return;
        }
    }
}

static const char *feature_file_lookup(uint32_t feature) {
    for(uint32_t i=0u;i<FEATURE_FILES;++i)
        if(atomic_load_explicit(&feature_files[i].feature,memory_order_acquire)==feature)
            return feature_files[i].file;
    return 0;
}

/* Records the feature->file mapping discovered from the package manifest,
 * before the plugin has run, so a feature left off at boot can be loaded
 * when the user enables it later. */
int fx_z63_worker_remember_feature_file(uint32_t feature,const char *file) {
    if(!feature || feature>63u || !file || !file[0])return 0;
    feature_file_remember(feature,file);
    return feature_file_lookup(feature)!=0;
}

static void owner_register(FxZ63ModuleWorker *w) {
    for(uint32_t i=0u;i<MENU_BINDINGS;++i) {
        uint32_t expected=0u;
        if(atomic_compare_exchange_strong_explicit(&owner_slots[i].owner,&expected,w->service.owner,
               memory_order_acq_rel,memory_order_acquire)) {
            atomic_store_explicit(&owner_slots[i].worker,(uintptr_t)w,memory_order_release);
            return;
        }
    }
}

/* Drops every registration that still points at this worker. The worker task
 * has parked, so no reader can be inside a callback of it any more. */
static void owner_unregister(FxZ63ModuleWorker *w) {
    for(uint32_t i=0u;i<MENU_BINDINGS;++i) {
        FxZ63ModuleWorker *slot=(FxZ63ModuleWorker *)(uintptr_t)
            atomic_load_explicit(&owner_slots[i].worker,memory_order_acquire);
        if(slot==w) {
            atomic_store_explicit(&owner_slots[i].worker,0u,memory_order_release);
            atomic_store_explicit(&owner_slots[i].owner,0u,memory_order_release);
        }
        slot=(FxZ63ModuleWorker *)(uintptr_t)
            atomic_load_explicit(&menu_bindings[i].worker,memory_order_acquire);
        if(slot==w) {
            menu_bindings[i].feature=0u;
            atomic_store_explicit(&menu_bindings[i].worker,0u,memory_order_release);
        }
    }
}

static FxZ63ModuleWorker *worker_from_owner(uint32_t owner) {
    for(uint32_t i=0u;i<MENU_BINDINGS;++i)
        if(atomic_load_explicit(&owner_slots[i].owner,memory_order_acquire)==owner)
            return (FxZ63ModuleWorker *)(uintptr_t)
                atomic_load_explicit(&owner_slots[i].worker,memory_order_acquire);
    return 0;
}

int fx_z63_worker_bind_menu(uint32_t owner, uint32_t feature_id) {
    FxZ63ModuleWorker *w;
    if(!owner || !feature_id)return 0;
    w=worker_from_owner(owner);
    if(!w)return 0;
    for(uint32_t i=0u;i<MENU_BINDINGS;++i) {
        uintptr_t slot=atomic_load_explicit(&menu_bindings[i].worker,memory_order_acquire);
        if(slot==(uintptr_t)w && menu_bindings[i].feature==feature_id)return 1;
        if(!slot) {
            menu_bindings[i].feature=feature_id;
            atomic_store_explicit(&menu_bindings[i].worker,(uintptr_t)w,memory_order_release);
            feature_file_remember(feature_id,w->entry.file);
            return 1;
        }
    }
    return 0;
}

int fx_z63_worker_action_feature(uint32_t feature_id, uint32_t action) {
    int delivered=0;
    if(!feature_id || !action)return 0;
    for(uint32_t i=0u;i<MENU_BINDINGS;++i) {
        FxZ63ModuleWorker *w=(FxZ63ModuleWorker *)(uintptr_t)
            atomic_load_explicit(&menu_bindings[i].worker,memory_order_acquire);
        if(!w || menu_bindings[i].feature!=feature_id)continue;
        if(atomic_load_explicit(&w->stop,memory_order_acquire))continue;
        /* Last writer wins: a menu callback is a user action and the plugin
         * re-reads authoritative state before applying anything. */
        atomic_store_explicit(&w->pending_action,action,memory_order_release);
        delivered=1;
    }
    return delivered;
}

FxZ63ModuleWorker *fx_z63_worker_for_feature(uint32_t feature_id) {
    for(uint32_t i=0u;i<MENU_BINDINGS;++i) {
        FxZ63ModuleWorker *w=(FxZ63ModuleWorker *)(uintptr_t)
            atomic_load_explicit(&menu_bindings[i].worker,memory_order_acquire);
        if(w && menu_bindings[i].feature==feature_id)return w;
    }
    /* Manifest-mapped packages may not register a v1 menu row (for example
     * a plugin that only contributes a Port provider). Resolve them by the
     * mapped file name through the owner table. */
    const char *file=feature_file_lookup(feature_id);
    if(!file)return 0;
    for(uint32_t i=0u;i<MENU_BINDINGS;++i) {
        FxZ63ModuleWorker *w=(FxZ63ModuleWorker *)(uintptr_t)
            atomic_load_explicit(&owner_slots[i].worker,memory_order_acquire);
        if(!w)continue;
        uint32_t k=0u;
        while(file[k] && w->entry.file[k]==file[k])++k;
        if(!file[k] && !w->entry.file[k])return w;
    }
    return 0;
}

const char *fx_z63_worker_feature_file(uint32_t feature_id) {
    return feature_id?feature_file_lookup(feature_id):0;
}

int fx_z63_worker_stopping(const FxZ63ModuleWorker *w) {
    return w && atomic_load_explicit(&w->stop,memory_order_acquire);
}

int fx_z63_worker_stop_feature(uint32_t feature_id) {
    FxZ63ModuleWorker *w=fx_z63_worker_for_feature(feature_id);
    if(!w || fx_z63_worker_stopping(w))return 0;
    fx_z63_worker_request_stop(w);
    return 1;
}

#if defined(__aarch64__)
_Static_assert(FX_MODULE_NATIVE_STACK_MIN<=32768u,"worker native stack minimum");
_Static_assert(FX_MODULE_USER_STACK_MIN<=16384u,"worker user stack minimum");
#endif
static FxModuleStacks worker_stacks(const FxDiscoveredModule *entry) {
    if(entry->explicit_stacks)return entry->stacks;
    /* Measured max across all 22 loaded plugins: native 7,276 B, user 2,680 B.
     * Keep native at the 32 KiB SDK floor and trim user to 8 KiB (3x headroom,
     * 2x FX_MODULE_USER_STACK_MIN) to save 184 KiB across 23 plugins without
     * lowering FX_Z63_PLUGIN_HEAP_BUDGET. */
    return (FxModuleStacks){32768u,8192u};
}

static FxResult dispatch(void *context,const FxServiceRequest *q,FxServiceReply *a) {
    return fx_platform_dispatch(context,q,a);
}
static FxResult stop(void *context,uint32_t panic) { return fx_platform_stop(context,panic); }

static void finish(FxZ63ModuleWorker *w,FxResult result) {
    if(result==FX_OK) {
        result=FX_TIMEOUT;
        for(uint32_t i=0u;i<2000u;++i) {
            result=fx_service_stop(&w->service);
            if(result!=FX_BUSY)break;
            result=fx_card_boot_wait_ms(0,1u);
            if(result!=FX_OK)break;
            result=FX_TIMEOUT;
        }
    }
    if(result!=FX_OK)fx_service_fault(&w->service);
    if(w->session)(void)fx_z63_session_close(w->session);
    w->result=result;
    atomic_store_explicit(&w->phase,result==FX_OK?FX_Z63_WORKER_STOPPED:FX_Z63_WORKER_FAULT,memory_order_release);
}

static int running(FxZ63ModuleWorker *w) {
    return !atomic_load_explicit(&w->stop,memory_order_acquire) && fx_z63_port_admits_modules();
}

/* Most modules poll for a setting change every period, which costs an EL0 round
 * trip each. Once a module has settled, idle polling backs off so that a full
 * card of plugins does not compete with the stock UI. Successful work is still
 * continued at once; only the wait after an idle reply grows. */
#define FX_Z63_SETTLE_MS 3000u
#define FX_Z63_IDLE_POLL_MS 100u
static uint32_t idle_wait_ms(const FxZ63ModuleWorker *w,uint64_t active_at,uint64_t now) {
    if(w->entry.period_ms>=FX_Z63_IDLE_POLL_MS || now<active_at || now-active_at<FX_Z63_SETTLE_MS)
        return w->entry.period_ms;
    return FX_Z63_IDLE_POLL_MS;
}

/* Referenced only from the inline asm of run_on_scope_stack on aarch64. */
static void run_once(void *context) __attribute__((used));

#if defined(__aarch64__)
/* x0 = worker, x1 = top of the worker's native stack inside the scope block.
 * SP and the callee-saved x19 are kept on the carrier's own small stack
 * across the call; run_once has returned (and finish() has completed) before
 * they are restored, so nothing on the released block is live when the caller
 * publishes `parked`. x19 is callee-saved in AAPCS64: slot_main keeps `slot`
 * there across this call, so it must be restored, not left pointing at SP. */
__attribute__((naked)) static void run_on_scope_stack(FxZ63ModuleWorker *w,void *top) {
    __asm__ volatile(
        "stp x29, x30, [sp, #-32]!\n"
        "str x19, [sp, #16]\n"
        "mov x29, sp\n"
        "mov x19, sp\n"
        "mov sp, x1\n"
        "adrp x16, run_once\n"
        "add x16, x16, :lo12: run_once\n"
        "blr x16\n"
        "mov sp, x19\n"
        "ldr x19, [sp, #16]\n"
        "ldp x29, x30, [sp], #32\n"
        "ret");
}
#else
static void run_on_scope_stack(FxZ63ModuleWorker *w,void *top) {
    (void)top;
    run_once(w);
}
#endif

static void slot_main(void *context) {
    struct FxZ63Slot *slot=context;
    for(;;) {
        FxZ63ModuleWorker *w=(FxZ63ModuleWorker *)(uintptr_t)
            atomic_exchange_explicit(&slot->request,0u,memory_order_acq_rel);
        if(!w) {
            (void)fx_card_boot_wait_ms(0,10u);
            continue;
        }
        run_on_scope_stack(w,(uint8_t *)w->buffers.kernel_stack+w->buffers.stack_bytes);
        /* Back on the carrier stack: the scope block is no longer in use.
         * This store is the last access through `w`. */
        atomic_store_explicit(&w->parked,1u,memory_order_release);
        atomic_store_explicit(&slot->busy,0u,memory_order_release);
    }
}

/* Match the C2.01 catalog and module_stage paths() limit, including NUL. */
enum { NAME_BYTES=32u };
_Static_assert(FX_Z63_NAME_OFFSET+NAME_BYTES<=64u && FX_Z63_FALLBACK_NAME_OFFSET+NAME_BYTES<=64u,
               "native plugin paths fit");
static void run_once(void *context) {
    FxZ63ModuleWorker *w=context;
    if(!running(w)){finish(w,FX_OK); return;}
    char native[64]=FX_Z63_PLUGIN_PREFIX,logical[9u+NAME_BYTES]="FENESTRA/";
    extern int fx_z63_catalog_uses_fallback(void) __attribute__((weak));
    int use_fb = fx_z63_catalog_uses_fallback ? fx_z63_catalog_uses_fallback() : 0;
    memcpy(logical+9u,w->entry.file,NAME_BYTES);
    if(use_fb) {
        char fallback[64]=FX_Z63_PLUGIN_FALLBACK_PREFIX;
        memcpy(fallback+FX_Z63_FALLBACK_NAME_OFFSET,w->entry.file,NAME_BYTES);
        memcpy(native,fallback,sizeof(fallback));
    } else {
        memcpy(native+FX_Z63_NAME_OFFSET,w->entry.file,NAME_BYTES);
        int32_t probe_fd=fx_card_boot_open(0,native,FX_TEXT_READ);
        if(probe_fd>=0) {
            (void)fx_card_boot_close(0,probe_fd);
        } else {
            char fallback[64]=FX_Z63_PLUGIN_FALLBACK_PREFIX;
            memcpy(fallback+FX_Z63_FALLBACK_NAME_OFFSET,w->entry.file,NAME_BYTES);
            memcpy(native,fallback,sizeof(fallback));
        }
    }
    uint64_t load_began=fx_card_boot_clock_ms(0);
    /* Preflighted entries carry no boot-time pin; the session verifies the
     * embedded body SHA-256 on the single pass that reads the package. */
    const uint8_t *pin=w->entry.preflight_only?NULL:w->entry.digest;
    FxResult r=fx_z63_session_load(w->session,native,logical,w->entry.bytes,pin,w->service.capabilities);
    /* Single automatic retry on transient FX_TIMEOUT before any module code
     * runs, reusing the worker's own session buffer (zero extra heap). */
    if(r==FX_TIMEOUT && running(w) && fx_z63_session_retry_load(w->session)==FX_OK) {
        load_began=fx_card_boot_clock_ms(0);
        r=fx_z63_session_load(w->session,native,logical,w->entry.bytes,pin,w->service.capabilities);
    }
    if(r==FX_OK) {
        const uint8_t *digest=fx_z63_session_package_digest(w->session);
        if(digest)memcpy(w->entry.digest,digest,sizeof(w->entry.digest));
        atomic_store_explicit(&w->load_ms,(uint32_t)(fx_card_boot_clock_ms(0)-load_began),memory_order_release);
    }
    if(r==FX_OK)r=fx_platform_bind_module(&w->platform,w->buffers.module,w->buffers.image,w->buffers.image_bytes);
    if(r==FX_OK)r=fx_service_event(&w->service,FX_EVENT_INIT,0u);
    if(r!=FX_OK){finish(w,r); return;}
    atomic_store_explicit(&w->phase,FX_Z63_WORKER_ACTIVE,memory_order_release);
    FxWorkerPace pace={0};
    const uint64_t active_at=fx_card_boot_clock_ms(0);
    FxServiceModule *api=w->buffers.api;
    FxServiceExchange *exchange=w->buffers.exchange;
    while(running(w)) {
        /* Deferred ProRes restores are handed off here when no service request
         * arrives after a lock timeout or a stop drain. */
        if (fx_z63_prores_service) fx_z63_prores_service(fx_z63_port_state());
        if(atomic_load_explicit(&w->phase,memory_order_acquire)==FX_Z63_WORKER_FINISHED) {
            if((r=fx_card_boot_wait_ms(0,w->entry.period_ms))!=FX_OK)break;
            continue;
        }
        if(!atomic_load_explicit(&w->runtime_enabled,memory_order_acquire)) {
            if((r=fx_card_boot_wait_ms(0,w->entry.period_ms))!=FX_OK)break;
            continue;
        }
        uint64_t now=fx_card_boot_clock_ms(0);
        if(!fx_z63_session_pending(w->session)) {
            uint32_t action=atomic_exchange_explicit(&w->pending_action,0u,memory_order_acq_rel);
            *api=(FxServiceModule){.base={.abi=FX_ABI,.bytes=sizeof(*api)},.service_abi=FX_SERVICE_ABI,
                .owner=w->service.owner,.generation=w->service.generation,.capabilities=w->service.capabilities,
                .time_ms=now,.exchange=exchange,
                .event=action?FX_EVENT_ACTION:0u,.event_value=action};
        }
        int module_result=0;
        r=fx_z63_session_invoke(w->session,w->entry.budget_ms,&module_result);
        if(r==FX_INTERRUPTED) {
            if((r=fx_card_boot_wait_ms(0,1u))!=FX_OK)break;
            continue;
        }
        if(r!=FX_OK)break;
        if(module_result || w->service.fault){r=FX_INTEGRITY;break;}
        if(!running(w))break;
        atomic_store_explicit(&w->entered,1u,memory_order_release);
        FxServiceRequest q;
        FxServiceReply a;
        fx_ram_copy(&q,&exchange->request,sizeof(q));
        w->service.time_ms=now;
        uint32_t prev=w->service.last_sequence;
        (void)fx_service_dispatch(&w->service,&q,&a);
        fx_ram_copy(&exchange->reply,&a,sizeof(a));
        if(w->service.fault){r=FX_INTEGRITY;break;}
        if(a.result==FX_OK && prev!=w->service.last_sequence) {
            if(q.operation==FX_S_UI && q.arg[0]==FX_UI_PUT)atomic_fetch_add_explicit(&w->ui_puts,1u,memory_order_release);
            if(q.operation==FX_S_LIFECYCLE && q.arg[0]==FX_LIFE_FINISH)
                atomic_store_explicit(&w->phase,FX_Z63_WORKER_FINISHED,memory_order_release);
        }
        uint32_t pacing=fx_worker_pace_reply(&pace,prev,q.sequence,&a);
        if(pacing!=FX_WORKER_CONTINUE && (r=fx_card_boot_wait_ms(0,pacing==FX_WORKER_YIELD?1u:idle_wait_ms(w,active_at,now)))!=FX_OK)break;
    }
    finish(w,r);
}

/* Picks an idle carrier. A slot whose task does not exist yet gets one; the
 * 8 KiB carrier stack is allocated once and kept for the life of the boot. */
static FxResult slot_take(struct FxZ63Slot **out,FxZ63PluginFail *fail) {
    for(uint32_t i=0u;i<SLOT_COUNT;++i) {
        struct FxZ63Slot *s=&slots[i];
        uint32_t expected=0u;
        if(!atomic_compare_exchange_strong_explicit(&s->busy,&expected,1u,memory_order_acq_rel,memory_order_acquire))
            continue;
        if(s->task.magic) {
            *out=s;
            return FX_OK;
        }
        void *allocation=fx_card_boot_allocate(0,SLOT_STACK_BYTES+15u);
        if(!allocation) {
            atomic_store_explicit(&s->busy,0u,memory_order_release);
            fail->kind=FX_Z63_PLUGIN_FAIL_SCOPE_MEMORY;fail->requested=SLOT_STACK_BYTES+15u;
            return FX_BUDGET;
        }
        s->stack=allocation;
        FxResult r=fx_z63_task_create(&s->task,slot_main,s,
            (void *)(((uintptr_t)allocation+15u)&~(uintptr_t)15u),SLOT_STACK_BYTES,100u,1u,UINT32_MAX);
        if(r!=FX_OK) {
            /* The RTOS may retain the stack after create: keep it, never
             * reuse a half-created slot. */
            atomic_store_explicit(&s->busy,1u,memory_order_release);
            fail->kind=FX_Z63_PLUGIN_FAIL_TASK_CREATE;
            fail->native=s->task.native_error;
            return r;
        }
        if(fx_z63_task_resume(&s->task)!=FX_OK) {
            atomic_store_explicit(&s->busy,1u,memory_order_release);
            fail->kind=FX_Z63_PLUGIN_FAIL_TASK_RESUME;
            fail->native=s->task.native_error;
            return FX_IO;
        }
        *out=s;
        return FX_OK;
    }
    fail->kind=FX_Z63_PLUGIN_FAIL_OTHER;
    return FX_BUDGET;
}

FxResult fx_z63_worker_start(const FxDiscoveredModule *entry,uint32_t owner,uint32_t generation,FxZ63ModuleWorker **out,
                             FxZ63PluginFail *fail) {
    FxZ63PluginFail local={0};
    if(!fail)fail=&local;
    *fail=(FxZ63PluginFail){.kind=FX_Z63_PLUGIN_FAIL_OTHER};
    if(!out || *out || !entry || !owner || owner>FX_MODULE_OWNER_LIMIT || !generation ||
       !entry->enabled || entry->entry_abi!=FX_MODULE_ENTRY_SERVICES || (entry->required&~FX_Z63_SDK_CAPS) ||
       !fx_service_name(entry->file,sizeof(entry->file),1) || entry->file[NAME_BYTES-1u] ||
       !entry->budget_ms || entry->budget_ms>100u ||
       entry->period_ms<10u || entry->period_ms>1000u)return FX_ARGUMENT;
    if(!fx_z63_port_can_start_workers())return FX_CAPABILITY;
    FxModuleStacks stacks=worker_stacks(entry);
    FxExecLayout layout;
    FxResult r=fx_z63_session_layout_stacks(entry->bytes,entry->image_bytes,stacks,&layout);
    if(r!=FX_OK)return r;
    const uint32_t scope_bytes=layout.bytes+4096u, worker_bytes=(uint32_t)sizeof(FxZ63ModuleWorker);
    /* Refuse before asking the stock allocator, so the heap is never drained
     * to the point where a stock task gets NULL. */
    uint32_t reserved=atomic_load_explicit(&heap_reserved,memory_order_acquire);
    if(reserved>FX_Z63_PLUGIN_HEAP_BUDGET || scope_bytes>FX_Z63_PLUGIN_HEAP_BUDGET-reserved ||
       worker_bytes>FX_Z63_PLUGIN_HEAP_BUDGET-reserved-scope_bytes) {
        fail->kind=FX_Z63_PLUGIN_FAIL_BUDGET;fail->requested=scope_bytes+worker_bytes;
        return FX_BUDGET;
    }
    /* Claim first: workers start in parallel with nothing else allocating on
     * this path, and a failed start below returns its claim. */
    atomic_store_explicit(&heap_reserved,reserved+scope_bytes+worker_bytes,memory_order_release);
    void *scope=fx_card_boot_allocate(0,scope_bytes);
    if(!scope) {
        fail->kind=FX_Z63_PLUGIN_FAIL_SCOPE_MEMORY;fail->requested=scope_bytes;
        r=FX_BUDGET;
    }
    FxZ63ModuleWorker *w=r==FX_OK?fx_card_boot_allocate(0,worker_bytes):0;
    if(r==FX_OK && !w) {
        fail->kind=FX_Z63_PLUGIN_FAIL_WORKER_MEMORY;fail->requested=worker_bytes;
        r=FX_BUDGET;
    }
    if(r==FX_OK) {
        memset(w,0,sizeof(*w));
        memset(scope,0,layout.bytes+4096u);
        w->entry=*entry;
        w->scope=scope;
        w->scope_bytes=scope_bytes;
        atomic_store_explicit(&w->runtime_enabled,1u,memory_order_release);
        uint32_t caps=(entry->required|entry->optional)&FX_Z63_SDK_CAPS;
        r=fx_platform_init(&w->platform,fx_z63_sdk_platform(),owner,generation,caps);
        if(r==FX_OK)r=fx_z63_session_init_stacks(scope,layout.bytes+4096u,entry->bytes,entry->image_bytes,
            stacks,&w->session,&w->buffers);
        if(r==FX_OK) {
            fx_service_init(&w->service,owner,generation,caps,(FxServiceBackend){&w->platform,dispatch,stop});
            owner_register(w);
            if(fx_z63_port_can_start_workers()) {
                struct FxZ63Slot *slot=0;
                r=slot_take(&slot,fail);
                if(r==FX_OK) {
                    if(!fx_z63_port_can_start_workers()) {
                        /* Admission closed after the carrier was taken: the
                         * worker was never handed over, so nothing runs it
                         * and the carrier returns to the idle pool. */
                        atomic_store_explicit(&slot->busy,0u,memory_order_release);
                        r=FX_INTERRUPTED;
                    } else {
                        w->slot=slot;
                        *out=w;
                        /* The worker owns both blocks from here until it parks. */
                        atomic_store_explicit(&slot->request,(uintptr_t)w,memory_order_release);
                        return FX_OK;
                    }
                }
            } else r=FX_INTERRUPTED;
        }
    }
    if(w) {
        owner_unregister(w);
        fx_card_boot_release(0,w);
    }
    if(scope)fx_card_boot_release(0,scope);
    /* Nothing was created: give the claim back. *out set above keeps its claim. */
    if(!*out)atomic_fetch_sub_explicit(&heap_reserved,scope_bytes+worker_bytes,memory_order_release);
    return r;
}

int fx_z63_worker_parked(const FxZ63ModuleWorker *w) {
    return w && atomic_load_explicit(&w->parked,memory_order_acquire);
}

int fx_z63_worker_needs_reboot(const FxZ63ModuleWorker *w) {
    return w && fx_z63_worker_phase(w)==FX_Z63_WORKER_FAULT;
}

const char *fx_z63_worker_id(const FxZ63ModuleWorker *w) {
    return w?w->entry.id:"";
}

int fx_z63_worker_reclaim(FxZ63ModuleWorker **out) {
    if(!out || !*out)return 0;
    FxZ63ModuleWorker *w=*out;
    /* A faulted finish() ran the panic stop: hooks, GUI references or IO may
     * still point into the image. Keep the scope, worker record and claim for
     * the rest of this boot instead of freeing memory the camera may enter. */
    if(!fx_z63_worker_parked(w) ||
       fx_z63_worker_phase(w)!=FX_Z63_WORKER_STOPPED || w->result!=FX_OK)return 0;
    /* The carrier parked it from its own stack: nothing else holds `w`, the
     * session, the EL0 stacks or the owner any more. */
    owner_unregister(w);
    void *scope=w->scope;
    const uint32_t claim=w->scope_bytes+(uint32_t)sizeof(*w);
    *out=0;
    fx_card_boot_release(0,w);
    fx_card_boot_release(0,scope);
    atomic_fetch_sub_explicit(&heap_reserved,claim,memory_order_release);
    return 1;
}

#ifdef FX_Z63_TEST_PARK
/* Host fixtures reuse one process across independent boot scenarios; a
 * simulated reboot clears the static carrier/owner tables without touching
 * the production build. */
void fx_z63_worker_test_reset(void) {
    memset(slots,0,sizeof(slots));
    memset(menu_bindings,0,sizeof(menu_bindings));
    memset(owner_slots,0,sizeof(owner_slots));
    memset(feature_files,0,sizeof(feature_files));
    atomic_store_explicit(&heap_reserved,0u,memory_order_release);
}
#endif

void fx_z63_worker_request_stop(FxZ63ModuleWorker *w) {
    if(w)atomic_store_explicit(&w->stop,1u,memory_order_release);
}

uint32_t fx_z63_worker_phase(const FxZ63ModuleWorker *w) {
    if(!w)return FX_Z63_WORKER_STOPPED;
    if(atomic_load_explicit(&w->resume_uncertain,memory_order_acquire))return FX_Z63_WORKER_FAULT;
    return atomic_load_explicit(&w->phase,memory_order_acquire);
}

FxResult fx_z63_worker_result(const FxZ63ModuleWorker *w) {
    /* Valid once finish() published FAULT/STOPPED. */
    return w?w->result:FX_STATE;
}

const char *fx_z63_worker_name(const FxZ63ModuleWorker *w) {
    return w?w->entry.file:"";
}

uint32_t fx_z63_worker_ui_receipts(const FxZ63ModuleWorker *w) {
    return w?atomic_load_explicit(&w->ui_puts,memory_order_acquire):0u;
}

uint64_t fx_z63_worker_load_ms(const FxZ63ModuleWorker *w) {
    return w?atomic_load_explicit(&w->load_ms,memory_order_acquire):0u;
}

void fx_z63_worker_stack_water(const FxZ63ModuleWorker *w,uint32_t *native_used,uint32_t *user_used) {
    if(native_used)*native_used=0u;
    if(user_used)*user_used=0u;
    if(w)fx_z63_session_stack_water(w->session,native_used,user_used);
}

int fx_z63_worker_entered(const FxZ63ModuleWorker *w) {
    return w && atomic_load_explicit(&w->entered,memory_order_acquire);
}

int fx_z63_worker_snapshot(const FxZ63ModuleWorker *w, FxZ63DebugModule *out) {
    if (!w || !out) return 0;
    memset(out, 0, sizeof(*out));
    for (uint32_t i = 0u; i + 1u < sizeof(out->name) && w->entry.file[i]; ++i)
        out->name[i] = w->entry.file[i];
    memcpy(out->digest, w->entry.digest, sizeof(out->digest));
    out->phase = atomic_load_explicit(&w->phase, memory_order_acquire);
    out->entered = atomic_load_explicit(&w->entered, memory_order_acquire);
    out->ui_puts = atomic_load_explicit(&w->ui_puts, memory_order_acquire);
    out->bytes = w->entry.bytes;
    return 1;
}

int fx_z63_worker_set_runtime_enabled(FxZ63ModuleWorker *w, uint32_t enabled) {
    if (!w || atomic_load_explicit(&w->stop,memory_order_acquire) ||
        atomic_load_explicit(&w->resume_uncertain,memory_order_acquire))
        return 0;
    atomic_store_explicit(&w->runtime_enabled,enabled?1u:0u,memory_order_release);
    return 1;
}

uint32_t fx_z63_worker_runtime_enabled(const FxZ63ModuleWorker *w) {
    return w?atomic_load_explicit(&w->runtime_enabled,memory_order_acquire):0u;
}

uint32_t fx_z63_worker_heap_reserved(void) {
    return atomic_load_explicit(&heap_reserved,memory_order_acquire);
}
