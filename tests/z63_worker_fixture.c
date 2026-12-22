#define _CRT_SECURE_NO_WARNINGS
#include "module_session.h"
#include "module_worker.h"
#include "port.h"
#include "sdk.h"
#include "storage_paths.h"
#include "task.h"
#include <assert.h>
#include <setjmp.h>
#include <stdlib.h>
#include <string.h>

void fx_z63_worker_test_reset(void);

/* Every carrier task the stub created: entry/context pairs, in create order. */
static uint8_t tasks[40][56];
static uint32_t task_count;
static jmp_buf parked;
static FxServiceExchange exchange;
static void *allocated[200];
static uint32_t allocations,releases,creates,resumes,invocations,stops;
static uint32_t delays,delayed_ticks;
static uint32_t requested_bytes;
static uint32_t scope_block_bytes=65536u;
static int admitted,create_failure,resume_failure,close_on_create,primary;
static FxModuleStacks layout_stacks,init_stacks;
static uint32_t last_event,last_event_value,action_events;
static FxServiceModule *api_slot;
static FxZ63ModuleWorker *stop_on_action;

FxZ63PortState *fx_z63_port_state(void) { return 0; }
void fx_z63_prores_service(FxZ63PortState *state) { (void)state; }

int fx_z63_port_admits_modules(void) { return admitted; }
int fx_z63_port_can_start_workers(void) { return admitted; }
void *fx_card_boot_allocate(void *ctx,uint32_t n) {
    (void)ctx;
    assert(allocations<200u);
    requested_bytes+=n;
    return allocated[allocations++]=malloc(n);
}
void fx_card_boot_release(void *ctx,void *p) {
    (void)ctx;
    for(uint32_t i=0u;i<allocations;++i)if(allocated[i]==p)allocated[i]=0;
    ++releases;
    free(p);
}
uint64_t fx_card_boot_clock_ms(void *ctx) { (void)ctx; return 1u; }
FxResult fx_card_boot_wait_ms(void *ctx,uint32_t n) {
    (void)ctx;
    /* Only the carrier's idle wait uses 10 ms: it is where the fixture takes
     * control back after a worker parked. */
    if(n==10u)longjmp(parked,1);
    return FX_OK;
}
/* Runs every carrier once: each consumes at most one request, publishes the
 * park, then reaches its idle wait, which longjmps back here. A carrier with
 * no request only hits the idle wait. */
static void run_until_park(void) {
    for(uint32_t i=0u;i<task_count;++i) {
        uintptr_t entry,context;
        memcpy(&context,tasks[i]+8,sizeof(context));
        memcpy(&entry,tasks[i]+16,sizeof(entry));
        if(setjmp(parked)==0) {
            ((void (*)(void *))entry)((void *)context);
            assert(0 && "carrier returned instead of idling");
        }
    }
}
int32_t fx_card_boot_open(void *ctx,const char *path,uint32_t mode) {
    (void)ctx; (void)mode;
    assert(!strcmp(path,FX_Z63_PLUGIN_PREFIX "compose.wlm"));
    return primary?1:-1;
}
uint32_t fx_card_boot_close(void *ctx,int32_t fd) { (void)ctx; (void)fd; return 0u; }
/* The carrier being created is always the newest row. */
#define task (tasks[task_count-1u])
int32_t fx_z63_native_task_create(const void *args) {
    ++creates;assert(task_count<40u);memcpy(tasks[task_count++],args,sizeof(tasks[0]));
    uintptr_t context,entry,stack;
    uint64_t stack_bytes;
    memcpy(&context,task+8,sizeof(context));
    memcpy(&entry,task+16,sizeof(entry));
    memcpy(&stack_bytes,task+32,sizeof(stack_bytes));
    memcpy(&stack,task+40,sizeof(stack));
    /* The carrier task runs on its own small stack, never on the scope. */
    assert(context && entry && stack && stack_bytes==8192u);
    if(close_on_create)admitted=0;
    return create_failure?-1:7;
}
int32_t fx_z63_native_task_resume(int32_t id) { assert(id==7); ++resumes; return resume_failure; }
int32_t fx_z63_native_task_delay(uint32_t ticks) {
    assert(ticks && ticks<=1000u);++delays;delayed_ticks+=ticks;return 0;
}
const FxPlatform *fx_z63_sdk_platform(void) { static const FxPlatform p={0}; return &p; }
int fx_service_name(const char *s,uint32_t bytes,int dot) { (void)dot; return strlen(s)<bytes; }
FxResult fx_platform_dispatch(FxPlatformOwner *o,const FxServiceRequest *q,FxServiceReply *a) {
    (void)o; (void)q; (void)a; return FX_OK;
}
FxResult fx_platform_stop(FxPlatformOwner *o,uint32_t panic) { (void)o; (void)panic; return FX_OK; }
FxResult fx_platform_init(FxPlatformOwner *o,const FxPlatform *p,uint32_t owner,uint32_t generation,uint32_t caps) {
    (void)o; (void)p; (void)owner; (void)generation; (void)caps; return FX_OK;
}
FxResult fx_platform_bind_module(FxPlatformOwner *o,const FxModule *m,void *p,uint32_t n) {
    (void)o; (void)m; (void)p; (void)n; return FX_OK;
}
void fx_service_fault(FxServiceOwner *s) { s->fault=1u; }
void fx_service_init(FxServiceOwner *s,uint32_t owner,uint32_t generation,uint32_t caps,FxServiceBackend b) {
    s->owner=owner;s->generation=generation;s->capabilities=caps;s->backend=b;
}
FxResult fx_service_event(FxServiceOwner *s,uint32_t event,uint32_t value) {
    (void)s; (void)event; (void)value; return FX_OK;
}
FxResult fx_service_dispatch(FxServiceOwner *s,const FxServiceRequest *q,FxServiceReply *a) {
    s->last_sequence=q->sequence;
    *a=(FxServiceReply){.sequence=q->sequence,.result=FX_OK};
    return FX_OK;
}
FxResult fx_service_stop(FxServiceOwner *s) { (void)s; ++stops; return FX_OK; }
FxResult fx_z63_session_layout_stacks(uint32_t package,uint32_t image,FxModuleStacks stacks,FxExecLayout *l) {
    (void)package; (void)image; layout_stacks=stacks; l->bytes=scope_block_bytes; return FX_OK;
}
FxResult fx_z63_session_init_stacks(void *p,uint32_t bytes,uint32_t package,uint32_t image,FxModuleStacks stacks,
                                   FxZ63ModuleSession **s,FxZ63SessionBuffers *b) {
    (void)bytes; (void)package; (void)image; init_stacks=stacks;
    static FxServiceModule api;
    api_slot=&api;
    *s=(FxZ63ModuleSession *)p;
    *b=(FxZ63SessionBuffers){.api=&api,.exchange=&exchange,.kernel_stack=p,.stack_bytes=layout_stacks.native_bytes};
    return FX_OK;
}
FxResult fx_z63_session_load(FxZ63ModuleSession *s,const char *native,const char *logical,uint32_t bytes,
                            const uint8_t digest[32],uint64_t caps) {
    (void)s; (void)bytes; (void)digest; (void)caps;
    assert(!strcmp(native,primary?FX_Z63_PLUGIN_PREFIX "compose.wlm":FX_Z63_PLUGIN_FALLBACK_PREFIX "compose.wlm"));
    assert(!strcmp(logical,"FENESTRA/compose.wlm"));
    return FX_OK;
}
FxResult fx_z63_session_invoke(FxZ63ModuleSession *s,uint32_t budget,int *result) {
    (void)s; (void)budget; (void)result;
    if(++invocations>=4u)return FX_TIMEOUT;
    /* The worker rebuilds *api from its own state before every invocation. */
    if(api_slot && api_slot->event==FX_EVENT_ACTION) {
        last_event=api_slot->event;
        last_event_value=api_slot->event_value;
        ++action_events;
        if(stop_on_action)fx_z63_worker_request_stop(stop_on_action);
    }
    exchange.request=(FxServiceRequest){.sequence=invocations,.operation=FX_S_UI,.arg={FX_UI_PUT}};
    return FX_OK;
}
int fx_z63_session_pending(const FxZ63ModuleSession *s) { (void)s; return 0; }
FxResult fx_z63_session_close(FxZ63ModuleSession *s) { assert(s); return FX_OK; }
void fx_z63_session_stack_water(const FxZ63ModuleSession *s,uint32_t *native_used,uint32_t *user_used) {
    assert(s); *native_used=1234u; *user_used=5678u;
}
FxResult fx_z63_session_retry_load(FxZ63ModuleSession *s) { (void)s; return FX_STATE; }

/* stack_bytes sits at offset 32 of the FxZ63NativeTask the worker hands to
 * fx_z63_native_task_create (see the create stub below). */
static uint64_t created_stack_bytes(void) {
    uint64_t bytes=0;memcpy(&bytes,task+32,sizeof(bytes));return bytes;
}
#undef task

static void reset(void) {
    for(uint32_t i=0u;i<allocations;++i)free(allocated[i]);
    memset(allocated,0,sizeof(allocated));
    fx_z63_worker_test_reset();
    allocations=releases=creates=resumes=invocations=stops=0u;
    delays=delayed_ticks=0u;
    requested_bytes=0u;
    scope_block_bytes=65536u;
    admitted=create_failure=resume_failure=close_on_create=0;
}

int main(void) {
    const FxDiscoveredModule entry={.file="sample.wlm",.bytes=512u,.image_bytes=4096u,.required=FX_Z63_SDK_CAPS,
        .enabled=1u,.period_ms=33u,.budget_ms=100u,.entry_abi=FX_MODULE_ENTRY_SERVICES,
        .stacks={FX_MODULE_STACK_DEFAULT,FX_MODULE_STACK_DEFAULT}};
    FxZ63ModuleWorker *worker=0;
    FxZ63PluginFail fail={0};
    assert(fx_z63_task_delay_ticks(0u)==FX_ARGUMENT);
    assert(fx_z63_task_delay_ticks(2501u)==FX_OK);
    assert(delays==3u && delayed_ticks==2501u);
    assert(fx_z63_worker_start(&entry,1u,1u,&worker,&fail)==FX_CAPABILITY && !worker && !allocations && !creates);
    assert(fx_z63_worker_start(&entry,1u,1u,&worker,0)==FX_CAPABILITY && !worker && !allocations && !creates);
    admitted=create_failure=1;
    assert(fx_z63_worker_start(&entry,1u,1u,&worker,&fail)==FX_IO && !worker);
    /* scope, worker record and the carrier stack are asked for; the two
     * worker blocks go back, the carrier stack stays with its dead slot. */
    assert(allocations==3u && releases==2u && creates==1u && !resumes && !invocations);
    assert(fail.kind==FX_Z63_PLUGIN_FAIL_TASK_CREATE && fail.native==UINT32_MAX && fail.created==0u);

    reset();admitted=close_on_create=1;
    assert(fx_z63_worker_start(&entry,1u,1u,&worker,0)==FX_INTERRUPTED && !worker);
    /* Never handed to the carrier, so both blocks are returned at once. */
    assert(releases==2u && resumes==1u && !invocations && fx_z63_worker_heap_reserved()==0u);

    reset();admitted=resume_failure=1;worker=0;
    assert(fx_z63_worker_start(&entry,1u,1u,&worker,&fail)==FX_IO && !worker);
    assert(fail.kind==FX_Z63_PLUGIN_FAIL_TASK_RESUME && resumes==1u);
    /* The carrier never started: the worker blocks were not handed over. */
    assert(releases==2u && resumes==1u && fx_z63_worker_heap_reserved()==0u);

    reset();admitted=1;worker=0;
    assert(fx_z63_worker_start(&entry,1u,1u,&worker,0)==FX_OK && worker);
    assert(layout_stacks.native_bytes==32768u && layout_stacks.user_bytes==8192u);
    assert(init_stacks.native_bytes==32768u && init_stacks.user_bytes==8192u);
    assert(created_stack_bytes()==8192u);
    assert(!strcmp(fx_z63_worker_id(worker),"") && !strcmp(fx_z63_worker_name(worker),"sample.wlm"));
    assert(!fx_z63_worker_parked(worker) && !fx_z63_worker_reclaim(&worker) && worker);
    assert(fx_z63_worker_runtime_enabled(worker)==1u);
    /* Menu return path: bind feature 21 to owner 1, post an action, and let
     * the worker loop hand it to EL0 as FX_EVENT_ACTION exactly once. */
    assert(fx_z63_worker_bind_menu(0u,21u)==0 && fx_z63_worker_bind_menu(1u,0u)==0);
    assert(fx_z63_worker_bind_menu(99u,21u)==0);
    assert(fx_z63_worker_bind_menu(1u,21u)==1 && fx_z63_worker_bind_menu(1u,21u)==1);
    assert(fx_z63_worker_action_feature(21u,0u)==0);
    assert(fx_z63_worker_action_feature(22u,7u)==0);
    assert(fx_z63_worker_action_feature(21u,7u)==1);
    assert(api_slot->event==0u && !action_events);
    assert(fx_z63_worker_set_runtime_enabled(worker,0u)==1);
    assert(fx_z63_worker_runtime_enabled(worker)==0u);
    assert(fx_z63_worker_set_runtime_enabled(worker,1u)==1);
    fx_z63_worker_request_stop(worker);
    run_until_park();
    assert(!action_events);
    assert(fx_z63_worker_phase(worker)==FX_Z63_WORKER_STOPPED && stops==1u && !invocations);
    /* Parked: the registration is gone once reclaimed and both blocks return. */
    assert(fx_z63_worker_parked(worker) && !releases && fx_z63_worker_heap_reserved()>0u);
    assert(fx_z63_worker_reclaim(&worker)==1 && !worker && releases==2u);
    assert(fx_z63_worker_heap_reserved()==0u);
    assert(fx_z63_worker_bind_menu(1u,21u)==0 && fx_z63_worker_action_feature(21u,7u)==0);

    FxDiscoveredModule compose=entry;
    FxDiscoveredModule explicit_v3=entry;
    explicit_v3.explicit_stacks=1u;
    explicit_v3.stacks=(FxModuleStacks){49152u,8192u};
    reset();admitted=1;worker=0;
    assert(fx_z63_worker_start(&explicit_v3,1u,1u,&worker,0)==FX_OK && worker);
    assert(layout_stacks.native_bytes==49152u && layout_stacks.user_bytes==8192u);
    assert(init_stacks.native_bytes==49152u && init_stacks.user_bytes==8192u);
    assert(created_stack_bytes()==8192u);
    fx_z63_worker_request_stop(worker);
    run_until_park();
    assert(fx_z63_worker_parked(worker) && fx_z63_worker_reclaim(&worker)==1 && !worker);
    assert(fx_z63_worker_heap_reserved()==0u);
    reset();admitted=1;worker=0;
    strcpy(compose.file,"1234567890123456789012345678.wlm");
    assert(fx_z63_worker_start(&compose,4u,1u,&worker,&fail)==FX_ARGUMENT && !allocations && fail.kind==FX_Z63_PLUGIN_FAIL_OTHER);
    memset(compose.file,0,sizeof(compose.file));
    strcpy(compose.file,"compose.wlm");
    for(primary=0;primary<=1;++primary) {
        reset();admitted=1;worker=0;
        assert(fx_z63_worker_start(&compose,4u,1u,&worker,0)==FX_OK && worker);
        run_until_park();
        assert(invocations==4u && fx_z63_worker_entered(worker));
        assert(fx_z63_worker_ui_receipts(worker)==3u);
        uint32_t native_used=9u,user_used=9u;
        fx_z63_worker_stack_water(worker,&native_used,&user_used);
        assert(native_used==1234u && user_used==5678u);
        assert(fx_z63_worker_phase(worker)==FX_Z63_WORKER_FAULT && !stops);
        /* A faulted plugin parks, but its panic stop may still be referenced
         * by hooks/image: it must stay allocated until reboot. */
        assert(fx_z63_worker_parked(worker) && fx_z63_worker_needs_reboot(worker));
        assert(fx_z63_worker_reclaim(&worker)==0 && worker);
        assert(releases==0u && fx_z63_worker_heap_reserved()>0u);
    }
    uint32_t native_used=9u,user_used=9u;
    fx_z63_worker_stack_water(0,&native_used,&user_used);
    assert(!native_used && !user_used);
    /* With the worker running, the posted action reaches the module API. */
    reset();admitted=1;worker=0;
    assert(fx_z63_worker_start(&compose,1u,1u,&worker,0)==FX_OK && worker);
    assert(fx_z63_worker_bind_menu(1u,21u)==1);
    assert(fx_z63_worker_action_feature(21u,7u)==1);
    stop_on_action=worker;
    run_until_park();
    stop_on_action=0;
    assert(action_events==1u && last_event==FX_EVENT_ACTION && last_event_value==7u);
    /* A stopped worker no longer accepts menu actions. */
    assert(fx_z63_worker_action_feature(21u,8u)==0);
    assert(fx_z63_worker_reclaim(&worker)==1 && !worker && releases==2u);

    /* Hot lifecycle: 20 rounds on the same carrier. Each round hands the
     * carrier a new scope block, stops it, waits for the park and reclaims.
     * Every round returns exactly the two blocks it took, the heap claim ends
     * at zero, no owner or menu binding survives, and only one carrier task
     * was ever created. */
    uint32_t carriers_before=creates;
    for(uint32_t round=0u;round<20u;++round) {
        worker=0;
        assert(fx_z63_worker_start(&compose,1u,1u,&worker,0)==FX_OK && worker);
        assert(fx_z63_worker_bind_menu(1u,21u)==1);
        assert(fx_z63_worker_runtime_enabled(worker)==1u);
        fx_z63_worker_set_runtime_enabled(worker,0u);
        fx_z63_worker_request_stop(worker);
        run_until_park();
        assert(fx_z63_worker_parked(worker));
        assert(fx_z63_worker_reclaim(&worker)==1 && !worker);
        assert(fx_z63_worker_heap_reserved()==0u);
        assert(fx_z63_worker_bind_menu(1u,21u)==0);
    }
    /* Twenty loads, one carrier: the parked slot is reused, never re-created. */
    assert(creates==carriers_before && resumes==carriers_before);

    /* The stock-heap reserve: once the running total would cross the budget a
     * worker is refused before the stock allocator is asked, and named as a
     * budget refusal rather than a task failure. */
    reset();admitted=1;
    static FxZ63ModuleWorker *held[80];
    uint32_t started=0u,refused=0u;
    /* Reach the heap budget before the 32 fixed carrier slots run out. */
    scope_block_bytes=131072u;
    /* One accepted start asks the allocator for scope + worker record. */
    uint32_t unit=0u;
    for(uint32_t i=0u;i<80u;++i) {
        worker=0;
        requested_bytes=0u;
        FxResult r=fx_z63_worker_start(&compose,4u,1u,&worker,&fail);
        if(r==FX_OK) {
            if(!started)unit=fx_z63_worker_heap_reserved();
            held[started++]=worker;
            /* Let the carrier finish and park this one so the same carrier
             * serves the next load; the claim is kept until reclaim. */
            fx_z63_worker_request_stop(worker);
            run_until_park();
        }
        else {
            assert(r==FX_BUDGET && !worker && fail.kind==FX_Z63_PLUGIN_FAIL_BUDGET &&
                   fail.requested==unit && !requested_bytes);
            ++refused;
        }
        if(refused)break;
    }
    /* scope (131072+4096) plus the worker record; the one-time carrier stack
     * is outside the plugin heap claim. */
    assert(unit>69632u);
    /* The claim of every parked worker is still held, so the budget is what
     * refused the next one, exactly as before the hot lifecycle existed. */
    assert(started==FX_Z63_PLUGIN_HEAP_BUDGET/unit && refused==1u && releases==0u);
    assert(fx_z63_worker_heap_reserved()==started*unit);
    /* Reclaiming all of them returns the reserve to zero. */
    for(uint32_t i=0u;i<started;++i)
        assert(fx_z63_worker_parked(held[i]) && fx_z63_worker_reclaim(&held[i])==1 && !held[i]);
    assert(fx_z63_worker_heap_reserved()==0u && releases==2u*started);
    reset();
    return 0;
}
