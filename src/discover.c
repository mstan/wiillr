/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Original-image runner; native code is preferred, with counted CPU fallback. */
#include "wiillr/dol.h"
#include "wiillr/program.h"
#include "gcnllr/native_share.h"
#include "wiillr/machine.h"
#include "wiillr/boot.h"
#include "wiillr/native_ios.h"
#include "wiillr/disc.h"
#include "wiillr/gx.h"
#include "wiillr/gx_output.h"
#include "wiillr/gx_session.h"
#include "wiillr/control.h"
#include "wiillr/probe.h"
#include "wiillr/diagnostics.h"
#include "wiillr/host_session.h"
#include "wiillr/guest_fault.h"
#include "wiillr/review_hook.h"
#if WIILLR_VISUAL_REMIX
#include "wiillr/remix.h"
#endif
#ifdef RECOMP_LAUNCHER
#include "wiillr/launcher.h"
#include "state.h"
#include "wiillr/package.h"
#include <SDL3/SDL.h>
static WiiPackage* package;
#ifdef _WIN32
/* Reuse SDL's supported Windows entry shim for the GUI subsystem. Explicit
 * command-line QA still receives its inherited stdout/stderr pipes. */
#undef SDL_MAIN_HANDLED
#include <SDL3/SDL_main.h>
#endif
#endif
#include "debug/cost_ring.h"
#include "wiillr/audio_host.h"
#include "vi/yuy2.h"
#include <retro_presentation/png.h>
#include "memory/memory.h"
#include "cpu/interpreter.h"
#if WIILLR_PPC_STATIC
#include "wiillr/native.h"
#endif
#include "debug/rings.h"
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <sys/stat.h>
#ifdef _WIN32
#include <io.h>
#else
#include <unistd.h>
#endif

#ifdef WIILLR_SESSION_POLICY
#include WIILLR_SESSION_POLICY
#else
static void product_fs_attach(WiiFs* fs){(void)fs;}
#ifdef RECOMP_LAUNCHER
static bool product_before_gx(WiiMachine* m,CPUState* cpu,bool launcher,const char* window,const char* image){
    (void)m;(void)cpu;(void)launcher;(void)window;(void)image;return true;
}
#endif
#endif

static int dump(const char* path, const void* bytes, size_t size) {
    /* The Windows CRT used by MinGW does not support fopen's C11 x mode. */
#ifdef _WIN32
    int fd = _open(path, _O_CREAT | _O_EXCL | _O_WRONLY | _O_BINARY, _S_IREAD | _S_IWRITE);
    FILE* stream = fd < 0 ? NULL : _fdopen(fd, "wb");
    if (fd >= 0 && !stream) _close(fd);
#else
    int fd = open(path, O_CREAT | O_EXCL | O_WRONLY, 0666);
    FILE* stream = fd < 0 ? NULL : fdopen(fd, "wb");
    if (fd >= 0 && !stream) close(fd);
#endif
    if (!stream) return 0;
    int ok = fwrite(bytes, 1, size, stream) == size;
    if (fclose(stream)) ok = 0;
    return ok;
}

/* Decode the VI scanout (XFB YUY2) and encode it with the shared
 * recomp-presentation-core PNG writer. Like dump(), never replace a file. */
static int capture_scanout_png(const char* path, const u8* yuy2, u32 width, u32 height, u32 stride) {
    if (!width || !height || (width & 1u)) return 0;
    uint32_t* argb = malloc((size_t)width * height * sizeof *argb);
    if (!argb) return 0;
    for (u32 y = 0; y < height; ++y) {
        const u8* row = yuy2 + (size_t)y * stride;
        uint32_t* out = argb + (size_t)y * width;
        for (u32 x = 0; x < width; x += 2) {
            u8 left[3], right[3];
            gcn_yuy2_pair_to_rgb(row + x * 2u, left, right);
            out[x] = 0xff000000u | (uint32_t)left[0] << 16 | (uint32_t)left[1] << 8 | left[2];
            out[x + 1] = 0xff000000u | (uint32_t)right[0] << 16 | (uint32_t)right[1] << 8 | right[2];
        }
    }
#ifdef _WIN32
    int fd = _open(path, _O_CREAT | _O_EXCL | _O_WRONLY | _O_BINARY, _S_IREAD | _S_IWRITE);
    FILE* stream = fd < 0 ? NULL : _fdopen(fd, "wb");
    if (fd >= 0 && !stream) _close(fd);
#else
    int fd = open(path, O_CREAT | O_EXCL | O_WRONLY, 0666);
    FILE* stream = fd < 0 ? NULL : fdopen(fd, "wb");
    if (fd >= 0 && !stream) close(fd);
#endif
    int ok = stream && rp_png_write_argb_sink(rp_png_file_sink, stream, argb, (int)width, (int)height, (int)width) == 0;
    if (stream && fclose(stream)) ok = 0;
    free(argb);
    return ok;
}

static bool write_cost_report(const CPUState* cpu,const WiiMachine* machine,const WiiGx* gx) {
#if GCN_COST_RING_ENABLED
#if WIILLR_PPC_STATIC
    const char* static_native_cpu="true";
#else
    const char* static_native_cpu="false";
#endif
#if WIILLR_NATIVE_CHAIN
    const char* native_chain="true";
#else
    const char* native_chain="false";
#endif
    const char* path=getenv("WIILLR_COST_REPORT");
    const bool requested=path && *path;
    bool saved=!requested;
    if(requested) {
        FILE* output=fopen(path,"wb");
        if(!output)perror("Cannot open review cost report");
        else {
            fprintf(output,"{\"path_audit\":{\"cost_ring\":true,\"collection\":\"review-only\","
                    "\"static_native_cpu\":%s,\"native_ios\":%s,\"native_chain\":%s,"
                    "\"scripted_input\":%s,\"live_input\":%s,"
                    "\"guest_attribution\":\"whole-program-unclassified\","
                    "\"renderer_classifier_registered\":%s,"
                    "\"renderer_exclusion\":\"certified-synchronous-execution-only\","
                    "\"picture_marker\":\"submitted-native-display-copy-publication\"},"
                    "\"run_end\":{\"cycles\":%llu,\"vi_fields\":%llu,\"halted\":%s},\"cost\":",
                    static_native_cpu,WIILLR_IOS_NATIVE?"true":"false",
                    native_chain,gx->scripted_input?"true":"false",
                    gx->visible && !gx->scripted_input?"true":"false",
                    wii_review_hook_classifier_registered()?"true":"false",
                    (unsigned long long)cpu->cycles,(unsigned long long)machine->fields,
                    cpu->halted?"true":"false");
            gcn_cost_write_json(output,GCN_COST_RING_CAPACITY);
            fputs("}\n",output);
            saved=!ferror(output);
            if(fclose(output))saved=false;
            if(!saved)fprintf(stderr,"Cannot finish review cost report\n");
        }
    }
    printf("{\"cost_observability\":{\"enabled\":true,\"capacity\":%u,"
           "\"report_requested\":%s,\"report_saved\":%s}}\n",
           GCN_COST_RING_CAPACITY,requested?"true":"false",saved && requested?"true":"false");
    return saved;
#else
    (void)cpu;(void)machine;(void)gx;
    printf("{\"cost_observability\":{\"enabled\":false,\"reason\":\"compiled-off\"}}\n");
    return true;
#endif
}

typedef struct {u64 at;WiiBluetoothInput input;} InputEvent;
static int load_inputs(InputEvent* events,unsigned capacity) {
    const char* path=getenv("WIILLR_INPUT_SCRIPT");if(!path)return 0;
    FILE* file=fopen(path,"rb");if(!file)return -1;
    unsigned count=0;char line[192];bool valid=true;
    while(fgets(line,sizeof line,file)) {
        if(line[0]=='#' || line[0]=='\n' || line[0]=='\r')continue;
        unsigned long long at;unsigned buttons,present=1,pairing=0,x=512,y=384,point=0;char extra;
        const int fields=sscanf(line,"%llu %x %u %u %u %u %u %c",&at,&buttons,&present,&pairing,&x,&y,&point,&extra);
        if((fields<2 || (fields>4 && fields!=7)) || x>1023 || y>767 || point>1 || count==capacity || present>1 || pairing>1 || (buttons&~0x9f1fu) ||
           (count && at<events[count-1].at)){valid=false;break;}
        events[count++]=(InputEvent){at,{(u16)buttons,{512,512,616},(u16)x,(u16)y,point!=0,present!=0,pairing!=0}};
    }
    if(ferror(file))valid=false;fclose(file);return valid?(int)count:-1;
}
static bool validate_launch(void* user,WiiTitleLaunch* launch) {
    WiiMachine* machine=user;
    u32 entry;
    bool direct=false;
    const unsigned long long title=(unsigned long long)launch->title;
    if(!wii_native_ios_profile(launch->ios)) {
        if(launch->ios>>32==1)fprintf(stderr,"title launch rejected: unsupported IOS %u for %016llx\n",(u32)launch->ios,title);
        else fprintf(stderr,"title launch rejected: unsupported IOS title %016llx for %016llx\n",(unsigned long long)launch->ios,title);
        return false;
    }
    if(!wii_program_prepare(machine->ios.fs,launch,&direct)) {
        fprintf(stderr,"title launch rejected: original program could not be prepared for %016llx\n",title);return false;
    }
    if(!wii_dol_validate(machine->cpu,launch->image,launch->size,&entry)) {
        fprintf(stderr,"title launch rejected: boot program layout is invalid for %016llx\n",title);return false;
    }
    launch->native_entry=direct;
    return true;
}
typedef struct {WiiMachine* machine;u32 cia;bool ok;} GuestStep;
static void execute_guest(CPUState* cpu,void* user) {
    GuestStep* step=user;
#if WIILLR_PPC_STATIC
    if(wii_native_call(cpu,step->cia)){step->ok=true;return;}
#endif
    step->machine->executing_interpreted=true;
    gcn_interpreter_note_native_miss(cpu);
#if WIILLR_PPC_STATIC && WIILLR_PPC_QA_STRICT
    fprintf(stderr,"static PPC miss pc=%08x cycles=%llu lr=%08x ctr=%08x sp=%08x r3=%08x r4=%08x r12=%08x r30=%08x r31=%08x\n",
        step->cia,(unsigned long long)cpu->cycles,cpu->lr,cpu->ctr,cpu->gpr[1],cpu->gpr[3],cpu->gpr[4],cpu->gpr[12],cpu->gpr[30],cpu->gpr[31]);
    cpu->halted=true;
#else
    step->ok=gcn_interpreter_step(cpu)!=0;
#endif
}
static bool guest_step(CPUState* cpu,WiiMachine* machine,u32 cia) {
    GuestStep step={machine,cia,false};machine->executing_interpreted=false;
    if(!wii_guest_execute(cpu,execute_guest,&step)) {
        if(machine->executing_interpreted)
            gcn_ring_event(GCN_EV_INTERP_EDGE,cia,cpu->pc,cia);
#if WIILLR_PPC_STATIC
        else wii_native_fault_unwind();
#endif
        machine->executing_interpreted=false;
        return true; /* The guest exception handler owns the next instruction. */
    }
    machine->executing_interpreted=false;
    return step.ok;
}
/* Both compiled execution paths use one host turn. The active native
 * bank can stay on its guest stack while the host pumps controls and
 * devices. An already consumed deadline is never serviced again on exit. */
typedef struct {
    CPUState* cpu;
    WiiMachine* machine;
    WiiGx* gx;
    WiiControl* control;
    InputEvent* inputs;
    WiiBluetoothInput* input_state;
    bool* input_pending;
    u64 limit,sync_at;
    u64* exceptions;
    unsigned input_count,input_next;
    bool sync_pending,open,return_menu,stopping;
#if GCN_COST_RING_ENABLED
    unsigned turn_scope;
    u64 field_before;
#endif
} WiiHostTurn;

static bool turn_begin(WiiHostTurn* turn) {
    CPUState* cpu=turn->cpu;
    WiiMachine* machine=turn->machine;
    WiiGx* gx=turn->gx;
    WiiControl* control=turn->control;
    if(gx->state_request)return false;
    while(!wii_control_poll(control)) {
        if(gx->state_request)return false;
        if(wii_control_quit_requested(control) || cpu->halted || gx->quit)return false;
    }
    if(wii_control_quit_requested(control))return false;
    if(turn->sync_pending && cpu->cycles>=turn->sync_at && machine->ios.bluetooth) {
        if(!wii_bluetooth_press_sync(machine->ios.bluetooth)) {
            fprintf(stderr,"Bluetooth sync request failed pc=%08x\n",cpu->pc);cpu->halted=true;return false;
        }
        fprintf(stderr,"console Sync button cycles=%llu\n",(unsigned long long)cpu->cycles);
        turn->sync_pending=false;
    }
    /* Once a paused review switches to physical input, never reapply
     * later scripted commands from the preparation journal. */
    if(turn->input_next<(unsigned)turn->input_count && !gx->scripted_input && gx->visible)
        turn->input_next=(unsigned)turn->input_count;
    while(turn->input_next<(unsigned)turn->input_count && turn->inputs[turn->input_next].at<=cpu->cycles) {
        turn->inputs[turn->input_next].input.nunchuk=turn->input_state->nunchuk;
        *turn->input_state=turn->inputs[turn->input_next++].input;*turn->input_pending=true;
    }
    if(*turn->input_pending && machine->ios.bluetooth) {
        wii_home_menu_mod_filter(&machine->ios,turn->input_state);
        if(!wii_bluetooth_set_input(machine->ios.bluetooth,turn->input_state)) {
            fprintf(stderr,"Bluetooth input submission failed pc=%08x\n",cpu->pc);cpu->halted=true;return false;
        }
        /* Use the same deferred handshake as launcher/loopback controls.
         * A script's explicit pairing request can precede WPAD startup. */
        if(turn->input_count>0 && turn->input_state->present && turn->input_state->pairing &&
           !wii_bluetooth_pair_remote(machine->ios.bluetooth,0)) {
            fprintf(stderr,"Scripted Remote pairing failed pc=%08x\n",cpu->pc);cpu->halted=true;return false;
        }
        fprintf(stderr,"virtual remote input cycles=%llu buttons=%04x present=%u\n",
                (unsigned long long)cpu->cycles,turn->input_state->buttons,turn->input_state->present);
        *turn->input_pending=false;
    }
#if GCN_COST_RING_ENABLED
    gcn_cost_begin_turn(cpu->cycles,read_be32(cpu->ram+0xe4));
    gcn_cost_owner_boundary(GCN_COST_OWNER_EXECUTION);
#if WIILLR_PPC_STATIC
    turn->turn_scope=gcn_cost_enter(GCN_COST_DISPATCH);
#else
    turn->turn_scope=gcn_cost_enter(GCN_COST_GUEST);
#endif
    turn->field_before=machine->fields;
#endif
#if WIILLR_PPC_STATIC
    const u64 devices=wii_machine_deadline(machine,cpu->cycles);
#if WIILLR_SCHED_DEADLINE
    /* An MMIO observation can consume a GPU deadline in the middle of
     * a block. It cannot move the original input, debug, presentation
     * or host polling limit. Never rebase these on the MMIO timestamp. */
    u64 host=wii_control_deadline(control,cpu->cycles+WII_MACHINE_POLL_PERIOD);
    if(turn->limit<host)host=turn->limit;
    if(turn->input_next<turn->input_count && turn->inputs[turn->input_next].at<host)
        host=turn->inputs[turn->input_next].at;
    if(turn->sync_pending && turn->sync_at<host)host=turn->sync_at;
    cpu->cycle_deadline=devices<host?devices:host;
#if WIILLR_FUNCTIONS
    const u64 poll=wii_control_next_poll(control);
    const u64 graphics=gx->api?gx->last_service+WII_GX_SERVICE_PERIOD:UINT64_MAX;
    if(poll<host)host=poll;
    if(graphics<host)host=graphics;
    if(gx->api && gx->scanouts!=machine->fields)host=cpu->cycles;
    machine->renewal_limit=host;
#endif
#else
    cpu->cycle_deadline=wii_control_deadline(control,devices);
#endif
#endif
    turn->open=true;
    return true;
}

static void turn_finish(WiiHostTurn* turn) {
    CPUState* cpu=turn->cpu;
    WiiMachine* machine=turn->machine;
    turn->open=false;
#if GCN_COST_RING_ENABLED
    gcn_cost_owner_boundary(GCN_COST_OWNER_DEVICES);
#endif
    gcn_cost_enter(GCN_COST_TIME);
    wii_machine_tick(machine,cpu);
#ifdef RECOMP_LAUNCHER
    turn->return_menu=wii_host_session_menu_requested(&machine->ios);
#endif
    if(!turn->return_menu && (!machine->ios.launch_pending || cpu->halted)) {
#if GCN_COST_RING_ENABLED
        gcn_cost_owner_boundary(GCN_COST_OWNER_GRAPHICS);
#endif
        gcn_cost_enter(GCN_COST_GRAPHICS);
        if(!wii_gx_tick(turn->gx)){fprintf(stderr,"native GX failed\n");cpu->halted=true;}
    }
#if GCN_COST_RING_ENABLED
    gcn_cost_leave(turn->turn_scope);
    gcn_cost_end_turn(cpu->cycles);
    if(machine->fields!=turn->field_before)gcn_cost_finish_field(machine->fields,cpu->cycles);
#endif
}

#if WIILLR_FUNCTIONS
static bool turn_step(void* host,u32 pc) {
    WiiHostTurn* turn=host;
    return guest_step(turn->cpu,turn->machine,pc);
}

static bool turn_renew(void* host) {
    WiiHostTurn* turn=host;
    turn_finish(turn);
    if(turn->return_menu || turn->machine->ios.launch_pending || turn->gx->quit ||
       turn->cpu->halted || turn->cpu->cycles>=turn->limit)return false;
    if(!turn_begin(turn)){turn->stopping=true;return false;}
    if(turn->cpu->exception)++*turn->exceptions;
    return true;
}
#endif

static u64 title_native_base,title_interpreted_base;
static bool bootstrap_check(bool ok,u64 title,const char* check) {
    if(!ok)fprintf(stderr,"title bootstrap refused: title=%016llx check=%s\n",(unsigned long long)title,check);
    return ok;
}
static void title_share_begin(const WiiMachine* machine) {
    title_native_base=gcn_native_retired_instructions;
    title_interpreted_base=gcn_interpreter_instruction_count()+machine->interpreted_data_faults;
}
static void title_share_report(const WiiMachine* machine,const WiiGx* gx) {
    const u64 interpreted=gcn_interpreter_instruction_count()+machine->interpreted_data_faults;
    const GcnDspEngineStats sound=machine->dsp.engine?gcn_dsp_engine_stats(machine->dsp.engine):(GcnDspEngineStats){0};
    printf("{\"native_share_title\":\"%016llx\"}\n",(unsigned long long)gx->title);
    gcn_native_share_report("Wii-PowerPC",gcn_native_retired_instructions-title_native_base,
        interpreted-title_interpreted_base,0);
    gcn_native_share_report("Wii-ARM-IOS",0,0,WIILLR_IOS_NATIVE);
    gcn_native_share_report("Wii-sound-DSP",sound.native_instructions,sound.interpreter_instructions,sound.provider==1);
    printf("{\"DSP_unsupported_hle_tasks\":%llu,\"unknown_hle_task_action\":\"stopped\","
           "\"original_dsp_hle_handover_linked\":false}\n",
           (unsigned long long)gcn_dsp_engine_unsupported_hle_tasks());
    title_share_begin(machine);
}
static bool bootstrap_launch(CPUState* cpu,WiiMachine* m,WiiGx* gx,const char* profile,
    const char* library,const char* data,const char* cache,const u8* irom,const u8* coef) {
    WiiTitleLaunch launch=m->ios.launch;memset(&m->ios.launch,0,sizeof m->ios.launch);
    /* ES accepted this exact owned image only after preparation/validation.
     * Do not reopen content after ACK or defer identity failure until teardown. */
    const bool direct_entry=launch.native_entry;
    const u64 cycles=cpu->cycles,timebase=cpu->timebase,fields=m->fields;
    const u64 reads=m->mmio_reads,writes=m->mmio_writes,operations=m->ios.operations+1;
    const u64 unsupported_requests=m->ios.unsupported_requests;
    const u64 unsupported_devices=m->ios.unsupported_devices,unsupported_commands=m->ios.unsupported_commands;
    const u64 faults=m->data_faults,interpreted_faults=m->interpreted_data_faults;
    const u64 gather_writes=m->gx_cpu_gather_writes,gather_bytes=m->gx_cpu_gather_bytes;
    const u64 gather_rejected=m->gx_cpu_gather_rejected;
    const u64 utc=m->ios.kd_utc,utc_cycles=m->ios.kd_utc_cycles;
    const bool utc_set=m->ios.kd_utc_set;
    const GcnRtc rtc=m->exi.rtc;
    const bool scripted_input=gx->scripted_input;
    void (*sink)(void*,const u8*,u32)=m->dsp.output_sink;
    void* sink_user=m->dsp.output_user;const u32 rate=m->dsp.output_rate;
    const bool dsp=m->dsp.engine!=NULL;
    if(gx->api && !bootstrap_check(gx->api->drain()!=0,launch.title,"graphics-drain")){wii_es_release_launch(&launch);return false;}
    WiiGxHandoff handoff={0};
    if(!bootstrap_check(wii_gx_handoff_begin(gx,library,&handoff)>=0,launch.title,"retain-window")) {wii_es_release_launch(&launch);return false;}
    GcnllrNativeGxStatus graphics={0};if(gx->api)gx->api->status(&graphics);
    GcnDspEngineStats sound={0};if(dsp)sound=gcn_dsp_engine_stats(m->dsp.engine);
    title_share_report(m,gx);
    printf("{\"native_title_retire\":1,\"cycles\":%llu,\"gx_fifo_bytes\":%llu,"
           "\"gx_cpu_gather_writes\":%llu,\"gx_cpu_gather_rejected\":%llu,\"gx_failed\":%u,"
           "\"dsp_interpreter\":%llu,\"dsp_misses\":%llu,\"dsp_failed\":%u}\n",
        (unsigned long long)cycles,(unsigned long long)graphics.fifo_bytes,
        (unsigned long long)gather_writes,(unsigned long long)gather_rejected,graphics.failed,
        (unsigned long long)sound.interpreter_instructions,(unsigned long long)sound.misses,sound.failed);
    /* The old title never receives a success reply: ES_Launch bootstraps PPC.
     * Retire all old GPU ownership before replacing RAM, descriptors or DSP. */
    wii_gx_stop(gx);if(!bootstrap_check(!cpu->halted,launch.title,"retire-graphics")){wii_gx_handoff_end(&handoff,false);wii_es_release_launch(&launch);return false;}
    wii_dsp_stop(&m->dsp);product_fs_attach(NULL);
    wii_ios_native_destroy(&m->ios);wii_fs_unmount(m->ios.fs);
    cpu_reset(cpu);cpu->cycles=cycles;cpu->timebase=timebase;cpu->spr[287]=PPC_BROADWAY_PVR;
    u32 entry;
    bool ok=bootstrap_check(wii_native_ios_boot_memory(cpu,(u32)launch.ios),launch.title,"native-ios-boot");
    if(ok)ok=bootstrap_check(wii_dol_load(cpu,launch.image,launch.size,&entry),launch.title,"load-program");
    if(ok && direct_entry)wii_native_program_boot(cpu);
    wii_machine_init(m,cpu);
    m->exi.rtc=rtc;
#ifdef RECOMP_LAUNCHER
    wii_host_session_bind(wii_package_standalone(package)?&m->ios:NULL);
    wii_home_menu_mod_bind(&m->ios,wii_package_home_menu_disabled(package));
#endif
    m->fields=fields;m->mmio_reads=reads;m->mmio_writes=writes;
    m->data_faults=faults;m->interpreted_data_faults=interpreted_faults;
    m->gx_cpu_gather_writes=gather_writes;m->gx_cpu_gather_bytes=gather_bytes;
    m->gx_cpu_gather_rejected=gather_rejected;
    m->vi.now_cycles=m->vi.last_cycles=m->vi.ticks_last_line_start=cycles;
    m->ios.operations=operations;m->ios.kd_utc=utc;m->ios.kd_utc_cycles=utc_cycles;m->ios.kd_utc_set=utc_set;
    m->ios.unsupported_requests=unsupported_requests;
    m->ios.unsupported_devices=unsupported_devices;m->ios.unsupported_commands=unsupported_commands;
    m->ios.validate_launch=validate_launch;m->ios.launch_user=m;
    m->ios.fs=wii_fs_mount(profile,launch.uid,launch.gid);ok=ok && bootstrap_check(m->ios.fs!=NULL,launch.title,"mount-title-nand");
    if(ok)product_fs_attach(m->ios.fs);
    if(ok && library) {
        ok=bootstrap_check(wii_gx_start(gx,m,cpu,library,data,cache),launch.title,"graphics-start");
        /* The setup journal may remain in the environment after review has
         * handed controls to the player. A title change keeps that owner. */
        if(ok)gx->scripted_input=scripted_input;
    }
#ifdef RECOMP_LAUNCHER
    if(ok && library)ok=bootstrap_check(wii_launcher_window(gx),launch.title,"launcher-window");
#endif
    if(ok && dsp)ok=bootstrap_check(wii_dsp_start(&m->dsp,cpu,irom,coef),launch.title,"sound-start");
    m->dsp.output_sink=sink;m->dsp.output_user=sink_user;m->dsp.output_rate=rate;
#if WIILLR_PPC_STATIC
    if(ok)wii_native_install();
#endif
    if(ok)cpu->pc=entry;
    if(handoff.library) {
        const u64 next_window=handoff.api->window_identity();
        printf("{\"native_title_window\":1,\"before\":%llu,\"after\":%llu,\"same\":%s}\n",
            (unsigned long long)handoff.window_identity,(unsigned long long)next_window,
            next_window==handoff.window_identity?"true":"false");
    }
    if(!bootstrap_check(wii_gx_handoff_end(&handoff,ok),launch.title,"window-identity"))ok=false;
    printf("{\"native_title_bootstrap\":\"%016llx\",\"ios\":%u,\"cycles\":%llu,\"success\":%s}\n",
        (unsigned long long)launch.title,(u32)launch.ios,(unsigned long long)cycles,ok?"true":"false");
    fflush(stdout);
    title_share_begin(m);
    wii_es_release_launch(&launch);return ok;
}
#ifdef RECOMP_LAUNCHER
static char package_error[512];
static bool package_menu_request;
static void close_package(void){wii_package_close(package);package=NULL;}
static bool package_validate(const char* image,const char* nand,unsigned uid,unsigned gid) {
    char selected[32768];return (package_menu_request?
        wii_launcher_menu_start(image,nand,uid,gid,false,true,selected,sizeof selected,0):
        wii_launcher_start(image,nand,uid,gid,false,true,selected,sizeof selected))==0;
}
static bool restart_launcher;
static bool package_request(int argc,char** argv) {
    return argc==1 || ((argc==2 || ((argc==4 || argc==5) && !strcmp(argv[2],"--cycles"))) && (!strcmp(argv[1],"--launcher") ||
        !strcmp(argv[1],"--launcher-settings") || !strcmp(argv[1],"--launcher-check") ||
        !strcmp(argv[1],"--menu-launcher") || !strcmp(argv[1],"--menu-launcher-settings") ||
        !strcmp(argv[1],"--menu-launcher-check")));
}
#endif
static int run(int argc, char** argv) {
    wii_es_native_presence_begin();
    bool launcher=false,launcher_force=false,launcher_check=false,menu_launcher=false;
#ifdef RECOMP_LAUNCHER
    if(package_request(argc,argv)) {
        const char* action=argc==1?"--launcher":argv[1];
        // The normal package UI can use the same finite guest workload as
        // direct CLI startup. This changes no input, import or Play gates.
        char* package_cycles=argc>=4?argv[3]:NULL;
        char* package_output=argc==5?argv[4]:NULL;
        if(package_cycles) {
            char* end;errno=0;const unsigned long long value=strtoull(package_cycles,&end,10);
            if(errno || !*package_cycles || *end || !value || value>62985600000000ull)return 2;
        }
        const bool check=!strcmp(action,"--launcher-check") || !strcmp(action,"--menu-launcher-check");
        const char* base=SDL_GetBasePath();const char* name=wii_package_name(base);
        package_menu_request=wii_package_system_kind(base);
        if(!strncmp(action,"--menu-launcher",15) && !package_menu_request)return 2;
        const char* user=getenv("WIILLR_USER_DIR");char* allocated=NULL;
        if(!user || !*user){allocated=SDL_GetPrefPath("RetroPortingToolKit",name);user=allocated;}
        package=wii_package_open(base,user,package_validate,package_error,sizeof package_error);
        SDL_free(allocated);
        if(!package){fprintf(stderr,"launcher: %s\n",package_error);return 2;}
        atexit(close_package);
        if(!check) {
            FILE* log=fopen(wii_package_log(package),"wb");
            if(!log){snprintf(package_error,sizeof package_error,"Cannot create the game log in the preferences folder");return 2;}
            fclose(log);
            /* GUI launches may have no standard handles, so stderr can have
             * an invalid descriptor. Initialize both streams before dup2. */
            if(!freopen(wii_package_log(package),"ab",stdout) ||
               !freopen(wii_package_log(package),"ab",stderr)) {
                snprintf(package_error,sizeof package_error,
                    "Cannot open game.log in the preferences folder: %s",strerror(errno));return 2;
            }
            /* Both streams must share one file position. Independent append
             * handles can overwrite a refusal while another stream flushes. */
            fflush(stderr);
#ifdef _WIN32
            const bool redirect_failed=_dup2(_fileno(stdout),_fileno(stderr))!=0;
#else
            const bool redirect_failed=dup2(fileno(stdout),fileno(stderr))<0;
#endif
            if(redirect_failed) {
                snprintf(package_error,sizeof package_error,
                    "Cannot connect the game log streams: %s",strerror(errno));return 2;
            }
            setvbuf(stdout,NULL,_IONBF,0);
            setvbuf(stderr,NULL,_IONBF,0);
        }
        if(package_menu_request) {
            const bool force=!strcmp(action,"--launcher-settings") ||
                             !strcmp(action,"--menu-launcher-settings");
            const int setup=wii_launcher_menu_package(package,force,check);
            if(setup)return setup==1?0:setup;
        } else {
            const int setup=wii_launcher_game_package(package,!strcmp(action,"--launcher-settings"),check);
            if(setup!=-1 && (setup || check))return setup==1?0:setup;
        }
        wii_package_arguments(package,argv[0],action,&argc,&argv);
        if(package_cycles && argc>3)argv[3]=package_cycles;
        if(package_output && argc>4)argv[4]=package_output;
    }
    if(argc>1 && (!strcmp(argv[1],"--launcher") ||
        !strcmp(argv[1],"--launcher-settings") || !strcmp(argv[1],"--launcher-check") ||
        !strcmp(argv[1],"--menu-launcher") || !strcmp(argv[1],"--menu-launcher-settings") ||
        !strcmp(argv[1],"--menu-launcher-check"))) {
        menu_launcher=!strncmp(argv[1],"--menu-launcher",15);
        launcher=true;launcher_force=!strcmp(argv[1],"--launcher-settings") || !strcmp(argv[1],"--menu-launcher-settings");
        launcher_check=!strcmp(argv[1],"--launcher-check") || !strcmp(argv[1],"--menu-launcher-check");
        for(int i=1;i<argc;++i)argv[i]=argv[i+1];
        --argc;
    }
#endif
    InputEvent inputs[1024];const int input_count=load_inputs(inputs,1024);
    if(input_count<0){fprintf(stderr,"invalid virtual remote input script\n");return 2;}
    u64 sync_at=0;bool sync_pending=false;
    const char* sync_text=getenv("WIILLR_SYNC_CYCLES");
    if(sync_text) {
        char* tail;errno=0;sync_at=strtoull(sync_text,&tail,10);
        if(errno || !*sync_text || *tail){fprintf(stderr,"invalid Sync-button cycle\n");return 2;}
        sync_pending=true;
    }
    /* --disc IMAGE [COMMON-KEY]: any container recomp-image-core reads. WIA
     * and RVZ carry their title keys; other containers need the player's own
     * common-key file to decrypt the game partition. */
    const char *disc_path=NULL,*disc_key=NULL;
    if(argc>=4 && !strcmp(argv[argc-3],"--disc")) {
        disc_path=argv[argc-2];disc_key=argv[argc-1];argc-=3;
    } else if(argc>=3 && !strcmp(argv[argc-2],"--disc")) {
        disc_path=argv[argc-1];argc-=2;
    }
    u32 ios_profile=4;
    if(argc>=3 && !strcmp(argv[argc-2],"--ios-profile")) {
        const char* arg=argv[argc-1];
        char* end=NULL;
        const unsigned long slot=strtoul(arg,&end,10);
        if(*arg<'1' || *arg>'9' || *end || slot>255 ||
           (slot!=4 && !WIILLR_IOS_NATIVE) ||
           !wii_native_ios_profile(UINT64_C(0x100000000)|slot)) {
            fprintf(stderr,"Unsupported IOS profile: %s\n",arg);
            return 2;
        }
        ios_profile=(u32)slot;
        argc-=2;
    }
    const char *gx_library=NULL,*gx_data=NULL,*gx_cache=NULL;
    if(argc>=9 && !strcmp(argv[argc-4],"--gx")) {
        gx_library=argv[argc-3];gx_data=argv[argc-2];gx_cache=argv[argc-1];argc-=4;
    }
    if (argc != 5 && argc != 7 && argc != 8 && argc != 10) {
#if WIILLR_PPC_STATIC
        fprintf(stderr,"usage: wiillr-native [--launcher|--launcher-settings|--launcher-check] ORIGINAL-DOL MAX-CYCLES MEM1-OUTPUT STOP-PC [DSP-ROM DSP-COEF] [NAND-PROFILE UID GID] [--gx LIB DATA CACHE] [--ios-profile 4|21|28|33|35|37|56|80] [--disc IMAGE [COMMON-KEY]]\n");
#else
        fprintf(stderr, "usage: wiillr-discover ORIGINAL-DOL MAX-STEPS MEM1-OUTPUT STOP-PC [DSP-ROM DSP-COEF] [NAND-PROFILE UID GID]\n"
                        "[--gx LIB DATA CACHE] [--ios-profile 4|21|28|33|35|37|56|80] [--disc IMAGE [COMMON-KEY]]\n"
                        "Discovery only; all guest instructions are interpreted. STOP-PC=0 disables.\n");
#endif
        return 2;
    }
    char* end;
    errno = 0;
    u64 limit = strtoull(argv[2], &end, 0);
    const char* visible_window=getenv("WIILLR_WINDOW");
    /* Allow a visible interactive session up to 24 hours of Broadway time. */
    const u64 maximum_limit=launcher || (visible_window && !strcmp(visible_window,"1")) ?
        62985600000000ull:500000000000ull;
    if (errno || *end || !limit || limit > maximum_limit) return 2;
    errno = 0;
    unsigned long stop = strtoul(argv[4], &end, 0);
    if (errno || *end || stop > 0xfffffffful || (stop & 3)) return 2;
#ifdef RECOMP_LAUNCHER
    char launcher_image[32768];
    if(launcher) {
        if((argc!=8 && argc!=10) || (!launcher_check && !gx_library))return 2;
        errno=0;unsigned long uid=strtoul(argv[argc-2],&end,10);
        if(errno || !*argv[argc-2] || *end || uid>0xfffffffful)return 2;
        errno=0;unsigned long gid=strtoul(argv[argc-1],&end,10);
        if(errno || !*argv[argc-1] || *end || gid>0xfffful)return 2;
        int action=menu_launcher?
            wii_launcher_menu_start(argv[1],argv[argc-3],(unsigned)uid,(unsigned)gid,
                launcher_force,launcher_check,launcher_image,sizeof launcher_image,ios_profile):
            wii_launcher_start(argv[1],argv[argc-3],(unsigned)uid,(unsigned)gid,
                launcher_force,launcher_check,launcher_image,sizeof launcher_image);
        if(action || launcher_check)return action==1?0:action;
        argv[1]=launcher_image;
#ifdef WIILLR_DISC_PRODUCT
        disc_path=launcher_image;
#endif
    }
#endif
    u8* image=NULL;
    size_t got=0;
    WiiDisc* disc=NULL;
#ifdef WIILLR_DISC_PRODUCT
    if(launcher) {
        disc=wii_launcher_read_disc(disc_path,&image,&got,package_error,sizeof package_error);
        if(!disc)return 2;
    } else
#endif
    {
        FILE* input = fopen(argv[1], "rb");
        if (!input) return 2;
        if (fseek(input, 0, SEEK_END)) { fclose(input); return 2; }
        long length = ftell(input);
        if (length < 0x100 || length > 0x5800000 || fseek(input, 0, SEEK_SET)) {
            fclose(input); return 2;
        }
        image = malloc((size_t)length);
        if (!image) { fclose(input); return 2; }
        got = fread(image, 1, (size_t)length, input);
        fclose(input);
        if(got!=(size_t)length){fprintf(stderr,"could not read the whole title image\n");free(image);wii_disc_close(disc);return 2;}
    }
#ifdef RECOMP_LAUNCHER
    if(launcher && !(menu_launcher?wii_launcher_menu_verify(image,got):wii_launcher_verify(image,got))) {
        fprintf(stderr,"launcher: boot content changed after selection\n");free(image);wii_disc_close(disc);return 2;
    }
#endif
    WiiFs* nand=NULL;
    if(argc==8 || argc==10) {
        errno=0;unsigned long uid=strtoul(argv[argc-2],&end,10);
        if(errno || !*argv[argc-2] || *end || uid>0xfffffffful){fprintf(stderr,"invalid user or group id\n");free(image);wii_disc_close(disc);return 2;}
        errno=0;unsigned long gid=strtoul(argv[argc-1],&end,10);
        if(errno || !*argv[argc-1] || *end || gid>0xfffful){fprintf(stderr,"invalid user or group id\n");free(image);wii_disc_close(disc);return 2;}
#if WIILLR_IOS_NATIVE
        nand=wii_fs_mount(argv[argc-3],(u32)uid,(u16)gid);
        if(!nand){fprintf(stderr,"invalid copied NAND profile\n");free(image);wii_disc_close(disc);return 2;}
#else
        fprintf(stderr,"filesystem needs the build-selected native IOS provider\n");free(image);wii_disc_close(disc);return 2;
#endif
    }
    bool direct_entry=false;
    if(nand && !disc_path) {
        WiiTitleLaunch original={0};original.image=image;original.size=(u32)got;
        const bool installed=wii_fs_boot_title(nand,&original.title);
        /* Without declared programs, an unresolved profile title keeps the
         * original start route; with them, it cannot be checked, so stop. */
        if(!installed && wii_program_declared()) {
            fprintf(stderr,"Cannot prepare the original game: the installed title for this profile was not found\n");
            wii_fs_unmount(nand);free(image);wii_disc_close(disc);return 2;
        }
        const bool prepared=!installed || wii_program_prepare(nand,&original,&direct_entry);
        image=original.image;got=original.size;
        if(!prepared){wii_fs_unmount(nand);free(image);wii_disc_close(disc);return 2;}
    }
    CPUState cpu;
    if (!cpu_init(&cpu)) {wii_fs_unmount(nand);free(image);wii_disc_close(disc);return 2;}
    u32 entry;
    if (!cpu_alloc_mem2(&cpu, WII_MEM2_SIZE) ||
        !wii_native_ios_boot_memory(&cpu,ios_profile) ||
        !wii_dol_load(&cpu, image, got, &entry)) {
        fprintf(stderr, "invalid or unsupported title image\n");
        wii_fs_unmount(nand);cpu_free(&cpu);free(image);wii_disc_close(disc);return 2;
    }
    if(direct_entry || (launcher && disc_path))wii_native_program_boot(&cpu);
    free(image);
    char disc_mount[32768];
    if(disc_path) {
        char disc_error[512];
        if(!disc)disc=wii_disc_open(disc_path,disc_key,disc_error,sizeof disc_error);
        if(!disc) {
            fprintf(stderr,"Wii disc: %s\n",disc_error);wii_fs_unmount(nand);cpu_free(&cpu);return 2;
        }
        if(!wii_disc_boot_memory(&cpu,disc)) {
            fprintf(stderr,"invalid disc or requested IOS differs\n");wii_disc_close(disc);wii_fs_unmount(nand);cpu_free(&cpu);return 2;
        }
#ifdef WIILLR_DISC_PRODUCT
        if(launcher && !wii_fs_bind_disc(nand,cpu.ram)) {
            fprintf(stderr,"Could not prepare the disc save directory\n");
            wii_disc_close(disc);wii_fs_unmount(nand);cpu_free(&cpu);return 2;
        }
#endif
        if(!wii_disc_mount_image(disc,NULL,disc_mount,sizeof disc_mount,disc_error,sizeof disc_error)) {
            fprintf(stderr,"Wii disc: %s\n",disc_error);wii_disc_close(disc);wii_fs_unmount(nand);cpu_free(&cpu);return 2;
        }
        printf("{\"disc_development_boundary\":true,\"partition_authentication\":false,\"apploader_executed\":false,"
               "\"container\":\"%s\",\"absent_bytes\":%llu}\n",
               wii_disc_container(disc),(unsigned long long)wii_disc_absent_bytes(disc));
    }
    printf("{\"boot_ios_profile\":%u,\"original_ARM_boot\":false}\n",ios_profile);
    gcn_rings_init();
    gcn_ring_watch_init();
    gcn_interpreter_capture_begin();
    /* Original DOLs keep their processor stub. A separately declared channel
     * program enters the SDK DOL boundary established by the native loader. */
    cpu.pc = entry;
    cpu.spr[287] = PPC_BROADWAY_PVR;
    WiiMachine machine;
    wii_machine_init(&machine, &cpu);
    machine.ios.fs=nand;
    if(nand){machine.ios.validate_launch=validate_launch;machine.ios.launch_user=&machine;}
    machine.ios.disc=disc;
    if(disc && !gcn_di_set_disc(&machine.di,disc_mount)) {
        fprintf(stderr,"disc drive mount failed\n");wii_disc_close(disc);wii_fs_unmount(nand);cpu_free(&cpu);return 2;
    }
    if(disc) {
        /* Disc launch follows an actual Read Disc ID transaction. Keep the
         * shared drive state consistent with this documented handoff. */
        gcn_di_reset_drive(&machine.di,true);
        gcn_di_write(&machine.di,&cpu,GCN_DI_BASE+GCN_DI_CMDBUF0,0xa8000040u,4);
        gcn_di_write(&machine.di,&cpu,GCN_DI_BASE+GCN_DI_MAR,0,4);
        gcn_di_write(&machine.di,&cpu,GCN_DI_BASE+GCN_DI_LENGTH,32,4);
        gcn_di_write(&machine.di,&cpu,GCN_DI_BASE+GCN_DI_CR,GCN_DI_CR_TSTART|GCN_DI_CR_DMA,4);
        gcn_di_tick(&cpu,(u32)machine.di.pending_cycles);
        if(machine.di.error_code) {wii_disc_close(disc);wii_fs_unmount(nand);cpu_free(&cpu);return 2;}
        gcn_di_write(&machine.di,&cpu,GCN_DI_BASE+GCN_DI_SR,GCN_DI_SR_TCINT|GCN_DI_SR_DEINT,4);
    }
#ifdef RECOMP_LAUNCHER
    /* Actual Menu packages seed host-local time once at process startup.
     * Direct CLI QA keeps its fixed RTC. Title handoffs preserve this state. */
    if(package && wii_package_menu(package))gcn_exi_sync_rtc_from_host(&machine.exi,cpu.cycles);
    wii_host_session_bind(wii_package_standalone(package)?&machine.ios:NULL);
    wii_home_menu_mod_bind(&machine.ios,wii_package_home_menu_disabled(package));
#endif
#ifdef RECOMP_LAUNCHER
    if(!product_before_gx(&machine,&cpu,launcher,visible_window,argv[1])) {
        wii_fs_unmount(machine.ios.fs);cpu_free(&cpu);return 2;
    }
#endif
    product_fs_attach(machine.ios.fs);
    WiiGx gx={0};
    if(gx_library) {
#if WIILLR_GX_NATIVE || WIILLR_GX_SOFTWARE
        if(!wii_gx_start(&gx,&machine,&cpu,gx_library,gx_data,gx_cache)
#ifdef RECOMP_LAUNCHER
            || !wii_launcher_window(&gx)
#endif
           ) {
            fprintf(stderr,"native GX start failed\n");wii_gx_stop(&gx);wii_fs_unmount(machine.ios.fs);cpu_free(&cpu);return 2;
        }
#else
        fprintf(stderr,"GX needs a build-selected provider\n");wii_fs_unmount(machine.ios.fs);cpu_free(&cpu);return 2;
#endif
    }
#if defined(WIILLR_ARENA_SCANOUT) && defined(WIILLR_DISC_PRODUCT) && WIILLR_IOS_NATIVE && WIILLR_GX_NATIVE
    /* Where the SDK takes consecutive framebuffers from arena low, let
     * the original allocator start on a host page boundary. Otherwise a
     * read of the previous buffer can retire the current GPU image. Keep
     * IOS-reserved memory, physical bank size and the upper limit intact. */
    if(disc_path && gx.output) {
        const struct {u32 start,bytes,count;} layout={WIILLR_ARENA_SCANOUT};
        const u32 page=wii_gx_output_allocation_alignment(&gx);
        const u32 low=read_be32(cpu.ram+0x3124),high=read_be32(cpu.ram+0x3128);
        if(low==layout.start && low>=0x90000000u && high>low && high-0x90000000u<=cpu.mem2_size &&
           page>32 && !(page&(page-1)) && layout.bytes && !(layout.bytes%page) && layout.count>1) {
            const u32 gap=(0u-low)&(page-1);
            if(gap && gap<high-low && layout.count<=(high-low-gap)/layout.bytes)
                write_be32(cpu.ram+0x3124,low+gap);
        }
    }
#endif
    u8 irom[8192], coef[4096];const u8* selected_irom=NULL;const u8* selected_coef=NULL;
    if (argc == 7 || argc==10) {
        const bool hle=!strcmp(argv[5],"@hle") && !strcmp(argv[6],"@hle");
        if(hle) {
#if WIILLR_PACKAGE_DSP_HLE
            if(!wii_dsp_start(&machine.dsp,&cpu,NULL,NULL)) {wii_gx_stop(&gx);wii_fs_unmount(machine.ios.fs);cpu_free(&cpu);return 2;}
#else
            fprintf(stderr,"This build requires original DSP resources\n");wii_gx_stop(&gx);wii_fs_unmount(machine.ios.fs);cpu_free(&cpu);return 2;
#endif
        } else {
        FILE* rom=fopen(argv[5], "rb");
        FILE* co=fopen(argv[6], "rb");
        bool loaded=rom && co && fread(irom,1,sizeof irom,rom)==sizeof irom &&
            fread(coef,1,sizeof coef,co)==sizeof coef;
        if (rom) fclose(rom);
        if (co) fclose(co);
        if (!loaded || !wii_dsp_start(&machine.dsp,&cpu,irom,coef)) {wii_gx_stop(&gx);wii_fs_unmount(machine.ios.fs);cpu_free(&cpu);return 2;}
        selected_irom=irom;selected_coef=coef;
        }
    }
    gcn_interpreter_set_cache_loop_batch_enabled(false);
    if(machine.dsp.engine && wii_audio_start(32000u)) {
        machine.dsp.output_sink=wii_audio_submit_be_s16;machine.dsp.output_rate=32000u;
        machine.dsp.output_user=&machine.ios.bluetooth;
    }
#if WIILLR_PPC_STATIC
    wii_native_set_stop_pc((u32)stop);
    wii_native_install();
    const GcnOverlayModule* native_module=wii_native_module();
#else
    const GcnOverlayModule* native_module=NULL;
#endif
    u64 steps = 0, exceptions = 0;bool input_pending=false;
    WiiBluetoothInput input_state={0};
    input_state.accel[0]=input_state.accel[1]=512;input_state.accel[2]=616;
    const char* extension=getenv("WIILLR_REMOTE_EXTENSION");
    if(gx.input.nunchuk.attached)input_state.nunchuk=gx.input.nunchuk;
    else if(extension && !strcmp(extension,"nunchuk"))input_state.nunchuk=wii_nunchuk_neutral();
    #if WIILLR_PPC_STATIC
    wii_diagnostics_begin(WIILLR_PPC_CATALOG_SHA);
    #else
    wii_diagnostics_begin("development");
    #endif
    WiiControl* control=wii_control_start(&cpu,&machine,&gx,&input_state,&input_pending,native_module);
#if WIILLR_DEVELOPMENT && WIILLR_PPC_STATIC && WIILLR_FUNCTIONS
    wii_native_probe_bind(control);
#endif
    title_share_begin(&machine);
#if WIILLR_DEVELOPMENT
    if((getenv("WIILLR_CONTROL_PORT") || getenv("RECOMP_REVIEW_ENDPOINT_FILE")) && !control) {
        wii_audio_stop();wii_dsp_stop(&machine.dsp);wii_gx_stop(&gx);
        wii_fs_unmount(machine.ios.fs);cpu_free(&cpu);return 2;
    }
#endif
#if GCN_COST_RING_ENABLED
    gcn_cost_init(cpu.cycles);
#endif
    WiiHostTurn turn={.cpu=&cpu,.machine=&machine,.gx=&gx,.control=control,.inputs=inputs,
        .input_state=&input_state,.input_pending=&input_pending,.limit=limit,.sync_at=sync_at,
        .exceptions=&exceptions,.input_count=(unsigned)input_count,.sync_pending=sync_pending};
#ifdef RECOMP_LAUNCHER
    const char* resume_path=getenv("WIILLR_REVIEW_STATE");
    if(resume_path && *resume_path)gx.state_request=2;else resume_path=NULL;
#endif
    while (
#if WIILLR_PPC_STATIC
           cpu.cycles < limit &&
#else
           steps < limit &&
#endif
           !cpu.halted && (!stop || cpu.pc != stop)) {
        u32 cia = cpu.pc;
#ifdef RECOMP_LAUNCHER
        if(gx.state_request) {
            const bool load=gx.state_request==2;
            turn.stopping=false;
            if(gx.scripted_input && !load)gx.input=input_state;
            const bool ok=wii_state_transfer(&gx,load,resume_path);
            gx.state_result=ok?1:-1;gx.state_request=0;
            if(!ok && resume_path && *resume_path){cpu.halted=true;break;}
            resume_path=NULL;
            if(load && ok) {
                input_state=gx.input;input_pending=false;turn.input_next=turn.input_count;
                turn.sync_pending=false;
                wii_pacing_reset(&machine.pacing);
            }
            continue;
        }
#endif
        if(!turn_begin(&turn)){if(gx.state_request)continue;break;}
#if WIILLR_PPC_STATIC
        do {
#if GCN_COST_RING_ENABLED
        gcn_cost_thread_boundary(cpu.cycles,read_be32(cpu.ram+0xe4));
#endif
        cia=cpu.pc;
#if WIILLR_FUNCTIONS
        /* A missing or modified instruction uses the original checked
         * page, whose guest-fault guard never spans a fiber transfer. */
        if(wii_native_session(&cpu,turn_renew,turn_step,&turn)) {
            ++steps;
            if(!turn.open || cpu.halted || cpu.exception ||
               cpu.cycles>=cpu.cycle_deadline || (stop && cpu.pc==stop))break;
            cia=cpu.pc;
        }
#endif
        if(!guest_step(&cpu,&machine,cia))break;
#if WIILLR_NATIVE_CHAIN
        steps+=1+wii_native_chained_dispatches();
#else
        ++steps;
#endif
#if WIILLR_SCHED_DEADLINE
        } while(cpu.cycles<cpu.cycle_deadline && !cpu.halted && !cpu.exception &&
                (!stop || cpu.pc!=stop));
#else
        } while(0);
#endif
#else
        if(!guest_step(&cpu,&machine,cpu.pc))break;
        ++steps;
#endif
        if(turn.open)turn_finish(&turn);
        if(turn.return_menu) {
            restart_launcher=true;printf("{\"host_menu_return\":\"launcher\"}\n");break;
        }
        if(machine.ios.launch_pending && !cpu.halted) {
            if(!bootstrap_launch(&cpu,&machine,&gx,argv[argc-3],gx_library,gx_data,gx_cache,selected_irom,selected_coef)) {
                fprintf(stderr,"native title bootstrap failed\n");cpu.halted=true;
            }
            input_pending=true;
            continue;
        }
        if(gx.state_request)continue;
        if(gx.quit || turn.stopping)break;
        if (cpu.exception) {
            if (exceptions < 8)
                fprintf(stderr, "exception delivered=%08x vector=%08x instruction_pc=%08x\n",
                        cpu.exception, cpu.pc, cia);
            ++exceptions;
            /* This is the dispatcher latch, not architectural SRR/MSR. The
             * guest-installed vector must execute normally, including rfi. */
            cpu.exception = 0;
        }
    }
    /* Export completed review intervals before capture/teardown adds host work.
     * The ring explicitly discloses any unflushed partial final interval. */
    const bool cost_saved=write_cost_report(&cpu,&machine,&gx);
    /* Kernel file I/O cannot fault guarded resident pages back into RAM.
     * A complete snapshot is an explicit CPU observer of every MEM1 byte. */
    const bool dump_requested=argv[3] && *argv[3];
    int saved = !dump_requested || (wii_gx_output_prepare(&gx,0,cpu.ram_size) && dump(argv[3], cpu.ram, cpu.ram_size));
    wii_control_stop(control);
    wii_diagnostics_end();
    title_share_report(&machine,&gx);
    printf("{\"ios_provider\":\"%s\",\"native_operations\":%llu,\"ARM_interpreter_instructions\":0,"
           "\"unsupported_requests\":%llu,\"unsupported_devices\":%llu,\"unsupported_commands\":%llu,"
           "\"stm_event_waiting\":%s}\n",
           WIILLR_IOS_NATIVE ? "native-hle":"none",(unsigned long long)machine.ios.operations,
           (unsigned long long)machine.ios.unsupported_requests,(unsigned long long)machine.ios.unsupported_devices,
           (unsigned long long)machine.ios.unsupported_commands,
           machine.ios.event_waiting ? "true":"false");
    if (machine.ipc.x & 1) {
        u32 available;
        const u8* command=gcn_mem_resolve(&cpu,machine.ipc.ppc_message,&available);
        if(command && available>=32) {
            printf("{\"ios_command\":%u,\"ios_fd\":%u,\"ios_arg0\":%u,\"ios_arg1\":%u}\n",
                   read_be32(command),read_be32(command+8),read_be32(command+12),read_be32(command+16));
            u32 path_address=read_be32(command+12);
            if(read_be32(command)==1) {
                const u8* path=gcn_mem_resolve(&cpu,path_address,&available);
                if(path && memchr(path,0,available<64 ? available:64))
                    fprintf(stderr,"IOS open path=%s\n",(const char*)path);
            }
        }
    }
    printf("{\"exceptions\":%llu,\"vi_fields\":%llu,\"mmio_reads\":%llu,\"mmio_writes\":%llu,\"last_unsupported\":%u}\n",
           (unsigned long long)exceptions,(unsigned long long)machine.fields,
           (unsigned long long)machine.mmio_reads,(unsigned long long)machine.mmio_writes,
           machine.unsupported_address);
    printf("{\"ave_transactions\":%llu,\"ave_register_writes\":%llu,\"ave_failed\":%s}\n",
           (unsigned long long)machine.ave.transactions,(unsigned long long)machine.ave.writes,
           machine.ave.failed ? "true":"false");
    printf("{\"ppc_msr\":%u,\"ppc_lr\":%u,\"pi_cause\":%u,\"pi_mask\":%u,\"pe_token_pending\":%d,\"pe_finish_pending\":%d,\"gp_staged\":%u,\"cp_distance\":%u,\"vi_control\":%u,\"vi_irq\":%d,\"vi_halfline\":%u,\"vi_di\":[%u,%u,%u,%u]}\n",
           cpu.msr,cpu.lr,machine.pi.reg[0],machine.pi.reg[1],machine.pe.signal_token_interrupt,
           machine.pe.signal_finish_interrupt,machine.gp.count,gcn_cp_fifo_rw_distance(&machine.cp),
           machine.vi.reg[GCN_VI_DCR>>1],machine.vi.irq_level,machine.vi.half_line_count,
           (u32)machine.vi.reg[0x18]<<16|machine.vi.reg[0x19],(u32)machine.vi.reg[0x1a]<<16|machine.vi.reg[0x1b],
           (u32)machine.vi.reg[0x1c]<<16|machine.vi.reg[0x1d],(u32)machine.vi.reg[0x1e]<<16|machine.vi.reg[0x1f]);
    WiiAudioStats audio_stats;wii_audio_get_stats(&audio_stats);
    printf("{\"audio_dma_frames\":%llu,\"audio_dma_nonzero_bytes\":%llu,\"audio_output_open\":%s,\"audio_muted\":%s,\"audio_rate\":%u,\"audio_capture_frames\":%llu,\"audio_capture_signal_frames\":%llu,\"audio_capture_peak\":%u,\"audio_capture_failed\":%s,"
           "\"audio_device_rate\":%u,\"audio_pushed_frames\":%llu,\"audio_pulled_frames\":%llu,\"audio_underruns\":%llu,"
           "\"audio_overflow_drops\":%llu,\"audio_recoveries\":%llu,\"audio_skipped_frames\":%llu}\n",
           (unsigned long long)machine.dsp.audio_frames,(unsigned long long)machine.dsp.audio_nonzero_bytes,
           audio_stats.device_open?"true":"false",audio_stats.output_muted?"true":"false",audio_stats.sample_rate,
           (unsigned long long)audio_stats.capture_frames,(unsigned long long)audio_stats.capture_signal_frames,
           audio_stats.capture_peak,audio_stats.capture_failed?"true":"false",audio_stats.device_rate,
           (unsigned long long)audio_stats.pushed_frames,(unsigned long long)audio_stats.pulled_frames,
           (unsigned long long)audio_stats.underrun_events,(unsigned long long)audio_stats.overflow_drops,
           (unsigned long long)audio_stats.recoveries,(unsigned long long)audio_stats.skipped_frames);
    wii_audio_stop();
    if (machine.dsp.engine) {
        GcnDspEngineStats stats=gcn_dsp_engine_stats(machine.dsp.engine);
        printf("{\"dsp_provider\":%u,\"native\":%llu,\"interpreter\":%llu,\"misses\":%llu,\"failed\":%u}\n",
               stats.provider,(unsigned long long)stats.native_instructions,
               (unsigned long long)stats.interpreter_instructions,(unsigned long long)stats.misses,stats.failed);
        wii_dsp_stop(&machine.dsp);
    }
    wii_ios_native_destroy(&machine.ios);
    wii_fs_unmount(machine.ios.fs);
    if(gx.api) {
        GcnllrNativeGxStatus status={0};gx.api->drain();gx.api->status(&status);
        printf("{\"gx_fifo_bytes\":%llu,\"gx_draws\":%llu,\"gx_display_copies\":%llu,\"gx_presents\":%llu,\"gx_failed\":%u,\"gx_cpu_gather_writes\":%llu,\"gx_cpu_gather_bytes\":%llu,\"gx_cpu_gather_rejected\":%llu,\"gx_native_owner\":\"%s\"}\n",
            (unsigned long long)status.fifo_bytes,(unsigned long long)status.draws,
            (unsigned long long)status.display_copies,(unsigned long long)status.presents,status.failed,
            (unsigned long long)machine.gx_cpu_gather_writes,(unsigned long long)machine.gx_cpu_gather_bytes,
            (unsigned long long)machine.gx_cpu_gather_rejected,machine.gx_native_owner?machine.gx_native_owner:"");
        if(dump_requested && gx.scanout_width && gx.scanout_height) {
            const u32 size=gx.scanout_stride*(gx.scanout_height-1)+gx.scanout_width*2;
            u32 available;const u8* pixels=gcn_mem_resolve(&cpu,gx.scanout_address,&available);
            char capture[4096];const int n=snprintf(capture,sizeof capture,"%s/scanout.png",gx_data);
            const int captured=pixels && available>=size && n>0 && n<(int)sizeof capture &&
                capture_scanout_png(capture,pixels,gx.scanout_width,gx.scanout_height,gx.scanout_stride);
            printf("{\"scanout_address\":%u,\"width\":%u,\"height\":%u,\"stride\":%u,\"scanout_saved\":%s}\n",
                gx.scanout_address,gx.scanout_width,gx.scanout_height,gx.scanout_stride,captured?"true":"false");
        }
    }
    wii_gx_stop(&gx);
#if WIILLR_VISUAL_REMIX
    /* Nothing presents any more. Early error exits leave it to the process. */
    wii_remix_shutdown();
#endif
    if(disc && (cpu.halted || (stop && cpu.pc==stop))) {
        if(gcn_watch_len)gcn_ring_watch_dump_stderr(64);
        fprintf(stderr,"disc discovery state pc=%08x lr=%08x ctr=%08x\n",cpu.pc,cpu.lr,cpu.ctr);
        for(unsigned n=0;n<32;n+=4)fprintf(stderr,"r%u=%08x r%u=%08x r%u=%08x r%u=%08x\n",
            n,cpu.gpr[n],n+1,cpu.gpr[n+1],n+2,cpu.gpr[n+2],n+3,cpu.gpr[n+3]);
    }
#if WIILLR_PPC_STATIC
    wii_native_summary();
#if WIILLR_PPC_DISCOVERY
    const char* execution="static-native-with-discovery";
#else
    const char* execution="native-AOT-with-counted-fallback";
#endif
#else
    const char* execution="discovery-interpreter";
#endif
    const u64 interpreted=gcn_interpreter_instruction_count()+machine.interpreted_data_faults;
    wii_es_native_presence_summary();
    printf("{\"data_faults\":%llu,\"interpreted_fault_instructions\":%llu}\n",
        (unsigned long long)machine.data_faults,(unsigned long long)machine.interpreted_data_faults);
    printf("{\"execution\":\"%s\",\"entry\":%u,\"pc\":%u,"
           "\"steps\":%llu,\"interpreter_instructions\":%llu,\"unique_native_misses\":%llu,"
           "\"cycles\":%llu,\"halted\":%s,\"stop_reached\":%s,\"mem1_saved\":%s}\n",
           execution, entry, cpu.pc, (unsigned long long)steps,
           (unsigned long long)gcn_interpreter_instruction_count(),
           (unsigned long long)gcn_interpreter_unique_miss_count(),
           (unsigned long long)cpu.cycles, cpu.halted ? "true":"false",
           stop && cpu.pc == stop ? "true":"false", dump_requested && saved ? "true":"false");
    gcn_exi_free(&machine.exi);
    gcn_di_free(&machine.di);
    wii_disc_close(disc);
    cpu_free(&cpu);
    return !saved || !cost_saved ? 2 : cpu.halted ? 1 : 0;
}
int main(int argc,char** argv) {
#if WIILLR_IOS_LLE
    /* The native title handoff cannot stand in for original kernel startup. */
    fprintf(stderr,"Original IOS requires a firmware context; the native NAND-title handoff is unavailable in this build.\n");
    return 2;
#endif
    int result;
#ifdef RECOMP_LAUNCHER
    char* return_argv[]={argv[0],"--launcher-settings",NULL};bool returning=false;
    do {
        restart_launcher=false;
        result=run(returning?2:argc,returning?return_argv:argv);
        returning=restart_launcher && result==0;
        if(returning)close_package();
    } while(returning);
#else
    result=run(argc,argv);
#endif
#ifdef RECOMP_LAUNCHER
    const char* hidden=getenv("GCNLLR_RENDER_HIDDEN");const char* test=getenv("LNG_TEST_HIDDEN");
    const bool check=argc==2 && (!strcmp(argv[1],"--launcher-check") ||
                                !strcmp(argv[1],"--menu-launcher-check"));
    if(result && package_request(argc,argv) && !check &&
       !(hidden && !strcmp(hidden,"1")) && !(test && !strcmp(test,"1")))
        SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR,wii_package_name(SDL_GetBasePath()),
            *package_error?package_error:"The game could not start. See game.log in its preferences folder for details.",NULL);
#endif
    return result;
}
