/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "wiillr/ios.h"
#include "wiillr/native_ios.h"
#include "wiillr/guest_fault.h"
#include "wiillr/host_session.h"
#include "wiillr/network_profile.h"
#include "peripherals_internal.h"
#include "memory/memory.h"
#include "debug/cost_ring.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <stdatomic.h>

enum { IOS_DEFERRED = 4 }; /* Preserve existing 2/3 asynchronous ACK results. */
static WiiIosNative* host_session_owner;
static bool host_menu_return;
static WiiIosNative* home_menu_mod_owner;
void wii_host_session_bind(WiiIosNative* ios){host_session_owner=ios;host_menu_return=false;}
bool wii_host_session_menu_requested(const WiiIosNative* ios){return ios && host_session_owner==ios && host_menu_return;}
void wii_home_menu_mod_bind(WiiIosNative* ios,bool enabled){
    home_menu_mod_owner=enabled?ios:NULL;
    if(home_menu_mod_owner)fprintf(stderr,"[input-mod] disable-home-menu=1\n");
}
void wii_home_menu_mod_filter(const WiiIosNative* ios,WiiBluetoothInput* input) {
    if(ios && home_menu_mod_owner==ios && input)input->buttons&=~0x8000u;
}

typedef struct {u32 message;u64 ready_at;} IpcRequest;
typedef struct IpcRequests {
    WiiIosNative* owner;struct IpcRequests* next;
    unsigned head,count;IpcRequest values[64];
    WiiNetwork* network;
    WiiKeyboardReport keyboard_report;
    WiiKeyboard* keyboards[24];
    bool keyboard_cancel[24];
    WiiPeripherals* peripherals;
    u32 sd_event_kind;
} IpcRequests;
/* Private provider state keeps caller-owned machine storage independent of
 * the queued transport. Each IOS instance retains its own request order. */
static IpcRequests* request_queues;
static atomic_flag request_lock=ATOMIC_FLAG_INIT;
static void lock_requests(void){while(atomic_flag_test_and_set_explicit(&request_lock,memory_order_acquire)){} }
static void unlock_requests(void){atomic_flag_clear_explicit(&request_lock,memory_order_release);}
static IpcRequests* find_requests(const WiiIosNative* owner) {
    IpcRequests* q=request_queues;while(q && q->owner!=owner)q=q->next;return q;
}
static void forget_requests(WiiIosNative* owner) {
    lock_requests();IpcRequests** at=&request_queues;
    while(*at && (*at)->owner!=owner)at=&(*at)->next;
    if(*at){IpcRequests* q=*at;*at=q->next;wii_network_destroy(q->network);wii_peripherals_destroy(q->peripherals);for(unsigned n=0;n<24;n++)free(q->keyboards[n]);free(q);}unlock_requests();
}
static IpcRequests* keyboard_requests(WiiIosNative* ios) {
    IpcRequests* q=find_requests(ios);
    if(!q){q=calloc(1,sizeof *q);if(q){q->owner=ios;q->next=request_queues;request_queues=q;}}
    return q;
}
static int keyboard_flush(IpcRequests* q) {
    int result=1;
    WiiKeyboardReport report=q->keyboard_report;
    wii_peripherals_keyboard_input(q->peripherals,&report);
    if(!wii_peripherals_keyboard(q->peripherals))memset(&report,0,sizeof report);
    for(unsigned n=0;n<24;n++)if(q->keyboards[n] && !q->keyboard_cancel[n]) {
        WiiKeyboard* keyboard=q->keyboards[n];
        if(keyboard->head>=32 || keyboard->count>32)return -1;
        if(!wii_keyboard_update(keyboard,&report))result=0;
    }
    return result;
}
bool wii_ios_native_configure_peripherals_commit(WiiIosNative* ios,const WiiPeripheralsConfig* c,WiiPeripheralsCommit commit,void* user,char* error,size_t n) {
    if(!ios || !c)return false;
    lock_requests();IpcRequests* q=keyboard_requests(ios);
    if(q && !q->peripherals)q->peripherals=wii_peripherals_create();
    const bool ok=q && q->peripherals && wii_peripherals_configure_commit(q->peripherals,c,commit,user,error,n);
    if(ok)keyboard_flush(q);
    unlock_requests();return ok;
}
bool wii_ios_native_configure_peripherals(WiiIosNative* ios,const WiiPeripheralsConfig* c,char* error,size_t n) {
    return wii_ios_native_configure_peripherals_commit(ios,c,NULL,NULL,error,n);
}
bool wii_ios_native_get_peripherals(const WiiIosNative* ios,WiiPeripheralsConfig* c) {
    if(!ios || !c)return false;lock_requests();const IpcRequests* q=find_requests(ios);
    wii_peripherals_get(q?q->peripherals:NULL,c);unlock_requests();return true;
}
bool wii_ios_native_flush_peripherals(WiiIosNative* ios,char* error,size_t n) {
    if(!ios)return false;lock_requests();IpcRequests* q=find_requests(ios);
    const bool ok=wii_peripherals_flush(q?q->peripherals:NULL,error,n);unlock_requests();return ok;
}
bool wii_ios_native_eject_peripheral(WiiIosNative* ios,unsigned slot,char* error,size_t n) {
    if(!ios)return false;lock_requests();IpcRequests* q=keyboard_requests(ios);
    if(q && !q->peripherals)q->peripherals=wii_peripherals_create();
    const bool ok=q && q->peripherals && wii_peripherals_eject(q->peripherals,slot,error,n);
    if(ok)keyboard_flush(q);unlock_requests();return ok;
}
int wii_ios_native_keyboard_input(WiiIosNative* ios,const WiiKeyboardReport* report) {
    if(!ios || !report)return -1;
    lock_requests();IpcRequests* q=keyboard_requests(ios);
    int result=-1;
    if(q){q->keyboard_report=*report;result=keyboard_flush(q);}
    unlock_requests();return result;
}
static bool network_ready(WiiIosNative* ios) {
    if(ios->network)return true;
    u8 mac[6]={0};if(ios->fs && !wii_fs_network_mac(ios->fs,mac))return false;
    lock_requests();IpcRequests* q=find_requests(ios);
    if(!q){q=calloc(1,sizeof *q);if(q){q->owner=ios;q->next=request_queues;request_queues=q;}}
    if(q && !q->network)q->network=wii_network_create(mac);
    ios->network=q?q->network:NULL;unlock_requests();return ios->network!=NULL;
}
bool wii_ios_native_request(WiiIosNative* owner,u32 message,u64 cycles) {
#if GCN_COST_RING_ENABLED
    gcn_cost_renderer_scope_invalidate(GCN_COST_RENDERER_IOS);
#endif
    if(!owner || cycles>UINT64_MAX-6000)return false;
    lock_requests();IpcRequests* q=find_requests(owner);
    if(!q) {
        q=calloc(1,sizeof *q);
        if(!q){unlock_requests();return false;}
        q->owner=owner;q->next=request_queues;request_queues=q;
    }
    if(q->count==64){unlock_requests();return false;}
    q->values[(q->head+q->count)%64]=(IpcRequest){message,cycles+6000};++q->count;
    unlock_requests();return true;
}
u64 wii_ios_native_request_deadline(const WiiIosNative* owner,u64 cycles) {
    lock_requests();const IpcRequests* q=find_requests(owner);u64 delay=UINT64_MAX;
    if(q && q->count)delay=q->values[q->head].ready_at>cycles?q->values[q->head].ready_at-cycles:1;
    unlock_requests();return delay;
}
/* 0: empty; 1: captured but not due; 2: due request transferred to owner. */
static unsigned take_request(WiiIosNative* owner,u64 cycles,IpcRequest* request) {
    lock_requests();IpcRequests* q=find_requests(owner);unsigned state=0;
    if(q && q->count) {
        state=1;
        if(q->values[q->head].ready_at<=cycles) {
            *request=q->values[q->head];q->head=(q->head+1)%64;--q->count;state=2;
        }
    }
    unlock_requests();return state;
}

enum {
    ES_GET_STORED_CONTENT_COUNT=0x10,ES_GET_STORED_CONTENTS=0x11,
    ES_GET_TICKET_VIEW_COUNT=0x12,ES_GET_TICKET_VIEWS=0x13,
    ES_GET_TMD_VIEW_SIZE=0x14,ES_GET_TMD_VIEW=0x15
};

static u8* ios_memory(CPUState* cpu,u32 address,u32* available) {
    const u32 physical=gcn_reservation_key(address);
    if(!(physical<cpu->ram_size || (physical>=0x10000000u && physical-0x10000000u<cpu->mem2_size))) {
        if(available)*available=0;return NULL;
    }
    return gcn_mem_resolve(cpu,address,available);
}

/* Host file I/O cannot resolve guest page guards. Stage reads outside guest
 * RAM and publish only bytes actually returned, with normal bus semantics. */
static s32 read_to_guest(WiiFs* fs,CPUState* cpu,u32 handle,u32 address,u32 size,
                         s32 (*read_file)(WiiFs*,u32,u8*,u32)) {
    u8* buffer=malloc(size ? size : 1);
    if(!buffer)return -22;
    const s32 count=read_file(fs,handle,buffer,size);
    for(s32 i=0;i<count;i++)mem_write8_cia(cpu,address+(u32)i,buffer[i],cpu->pc);
    free(buffer);
    return count;
}

static void report_es_refusal(WiiIosNative* ios,CPUState* cpu) {
    u32 available;
    const u8* request=ios_memory(cpu,ios->message,&available);
    if(!request || available<32 || read_be32(request)!=7 || ios->result>=0)return;
    const u32 fd=read_be32(request+8);
    if(fd>=24 || ios->descriptors[fd]!=6)return;
    const u32 operation=read_be32(request+12),inputs=read_be32(request+16),outputs=read_be32(request+20);
    u64 title=0;u32 first=0,second=0,last=0;
    const u8* vectors=ios_memory(cpu,read_be32(request+24),&available);
    if(inputs<=8 && outputs<=8 && vectors && available>=(inputs+outputs)*8 && inputs+outputs) {
        first=read_be32(vectors+4);last=read_be32(vectors+(inputs+outputs-1)*8+4);
        if(inputs+outputs>1)second=read_be32(vectors+12);
        if(inputs && first>=8 && (operation==8 || (operation>=0x10 && operation<=0x15) || operation==0x21 || operation==0x24)) {
            const u8* id=ios_memory(cpu,read_be32(vectors),&available);
            if(id && available>=8)title=(u64)read_be32(id)<<32|read_be32(id+4);
        }
    }
    fprintf(stderr,"ES request refused: check=ioctlv-contract operation=%02x title=%016llx result=%d inputs=%u outputs=%u first_size=%u second_size=%u last_size=%u\n",
        operation,(unsigned long long)title,ios->result,inputs,outputs,first,second,last);
}

void wii_ios_native_init(WiiIosNative* ios) {
    if(host_session_owner==ios)wii_host_session_bind(NULL);
    if(home_menu_mod_owner==ios)wii_home_menu_mod_bind(NULL,false);
    forget_requests(ios);
    memset(ios,0,sizeof *ios);
    // Sample the host clock once. Subsequent native KD time advances only
    // with retired Broadway cycles; a host pause also pauses this clock.
    const time_t now=time(NULL);
    if(now!=(time_t)-1) {
        ios->kd_utc=(u64)now;ios->kd_utc_set=true;ios->kd_utc_cycles=UINT64_MAX;
        if(getenv("WIILLR_IOS_TRACE"))fprintf(stderr,"native IOS UTC seed=%llu epoch=unix clock=729000000\n",(unsigned long long)ios->kd_utc);
    }
}
void wii_ios_native_destroy(WiiIosNative* ios){if(host_session_owner==ios)wii_host_session_bind(NULL);if(home_menu_mod_owner==ios)wii_home_menu_mod_bind(NULL,false);forget_requests(ios);wii_es_release_launch(&ios->launch);wii_bluetooth_destroy(ios->bluetooth);ios->bluetooth=NULL;}
static void di_registers(WiiIosNative* ios,CPUState* cpu) {
    gcn_di_write(ios->di,cpu,GCN_DI_BASE+GCN_DI_SR,
        GCN_DI_SR_TCINT|GCN_DI_SR_DEINT|GCN_DI_SR_TCINTMASK|GCN_DI_SR_DEINTMASK,4);
    gcn_di_write(ios->di,cpu,GCN_DI_BASE+GCN_DI_CVR,0,4);
}
static int unsupported_request(WiiIosNative* ios,s32 result,bool device,const char* service) {
    ++ios->unsupported_requests;
    if(device)++ios->unsupported_devices;else ++ios->unsupported_commands;
    if(ios->unsupported_requests<=8)
        fprintf(stderr,"native IOS request declined: service=%s command=%u result=%d count=%llu\n",
                service,ios->command,result,(unsigned long long)ios->unsupported_requests);
    ios->result=result;
    return 1; /* A real error reply follows the ordinary IPC ACK/reply path. */
}
/* Reopen only the same mounted game after an IOS restart. The original
 * image reader remains the owner of all partition reads. Other partitions
 * and external ticket/certificate inputs require separate handling. */
static int di_reopen_game(WiiIosNative* ios,CPUState* cpu,const u8* request) {
    if(ios->di_waiting || ios->di->cmd_pending)return IOS_DEFERRED;
    ios->result=32;
    if(!ios->disc || !ios->di->disc_present || !ios->fs ||
       read_be32(request+16)!=3 || read_be32(request+20)!=2)return 1;
    u32 available,size;
    const u8* v=ios_memory(cpu,read_be32(request+24),&available);
    if(v && available>=40 && getenv("WIILLR_IOS_TRACE"))
        fprintf(stderr,"DI reopen packet=%u ticket=%u cert=%u metadata=%u result=%u\n",
                read_be32(v+4),read_be32(v+12),read_be32(v+20),read_be32(v+28),read_be32(v+36));
    if(!v || available<40 || read_be32(v+4)!=32 || read_be32(v+8) || read_be32(v+16))return 1;
    const u8* packet=ios_memory(cpu,read_be32(v),&available);
    if(!packet || available<32 || packet[0]!=0x8b ||
       (u64)read_be32(packet+4)*4!=wii_disc_partition(ios->disc))return 1;
    const u8* tmd=wii_disc_tmd(ios->disc,&size);
    const u32 out=read_be32(v+24),capacity=read_be32(v+28),status=read_be32(v+32);
    if(!tmd || capacity<size || read_be32(v+36)<4 || !out || !status ||
       !ios_memory(cpu,out,&available) || available<capacity ||
       !ios_memory(cpu,status,&available) || available<4)return 1;
    u64 title;
    u8 boot[0x440];
    if(!wii_disc_boot_header(ios->disc,boot,sizeof boot) ||
       !wii_fs_boot_title(ios->fs,&title) || read_be32(boot)!=(u32)title ||
       read_be32(tmd+0x18c)!=(u32)(title>>32) || read_be32(tmd+0x190)!=(u32)title ||
       read_be32(tmd+0x188)!=(read_be32(cpu->ram+0x3140)>>16)) {
        ios->result=2;return 1;
    }
    for(u32 n=0;n<size;n++)mem_write8_cia(cpu,out+n,tmd[n],cpu->pc);
    mem_write32_cia(cpu,status,0,cpu->pc);
    ios->di_partition_closed=false;
    ios->result=1;
    return 1;
}
static int di_ioctl(WiiIosNative* ios,CPUState* cpu,const u8* request) {
    const u32 command=read_be32(request+12),input=read_be32(request+16),input_size=read_be32(request+20);
    const u32 output=read_be32(request+24),output_size=read_be32(request+28);
    u32 available;
    const u8* packet=ios_memory(cpu,input,&available);
    if(input_size!=32 || !packet || available<32) {ios->result=32;return 1;}
    u32 value;
    switch(command) {
    case 0x8c:
        if(ios->di_waiting || ios->di->cmd_pending)return IOS_DEFERRED;
        ios->di_partition_closed=true;ios->result=1;return 1;
    case 0x71: {
        if(ios->di_partition_closed){ios->result=2;return 1;}
        if(ios->di_waiting || ios->di->cmd_pending)return IOS_DEFERRED;
        /* Development partition route. No fake successful empty-drive read.
         * Timing and partition authentication remain unqualified. */
        const u32 size=read_be32(packet+4);
        if(!ios->disc || read_be32(packet)>>24!=command || size!=output_size ||
           size>0x1000000u || (output&31) ||
           !ios_memory(cpu,output,&available) || available<size) {ios->result=32;return 1;}
        u8* data=malloc(size?size:1);
        if(!data)return 0;
        const bool ok=wii_disc_read(ios->disc,(u64)read_be32(packet+8)*4,data,size);
        if(ok) {
            for(u32 n=0;n<size;++n)mem_write8_cia(cpu,output+n,data[n],cpu->pc);
            ++ios->partition_reads;
            ios->partition_bytes+=size;
        }
        free(data);ios->result=ok?1:2;return 1;
    }
    case 0x12:case 0x70:case 0x8d:case 0xa4:case 0xe0: {
        if(ios->di_waiting || ios->di->cmd_pending)return IOS_DEFERRED;
        const u32 need=command==0xe0?4:command==0x8d?read_be32(packet+4):32;
        if(need>0x1000000u || (command==0xe0 ? output_size<4 || (output&3):output_size!=need || (output&31)) ||
           !ios_memory(cpu,output,&available) || available<need ||
           read_be32(packet)>>24!=command) {ios->result=32;return 1;}
        if(command==0x8d) {
            const u64 begin=(u64)read_be32(packet+8)*4,end=begin+need;
            if(!((begin<=0x50000ull && end<=0x50000ull) ||
                 (begin>=0x118280000ull && end<=0x118280020ull) ||
                 (begin>=0x1fb500000ull && end<=0x1fb500020ull))) {ios->result=32;return 1;}
        }
        di_registers(ios,cpu);
        for(unsigned n=0;n<3;n++)gcn_di_write(ios->di,cpu,GCN_DI_BASE+GCN_DI_CMDBUF0+4*n,read_be32(packet+4*n),4);
        if(command==0x70)gcn_di_write(ios->di,cpu,GCN_DI_BASE+GCN_DI_CMDBUF0,0xa8000040u,4);
        if(command==0xa4) {
            gcn_di_write(ios->di,cpu,GCN_DI_BASE+GCN_DI_CMDBUF0,0xa4000000u|((u32)packet[7]<<16),4);
            gcn_di_write(ios->di,cpu,GCN_DI_BASE+GCN_DI_CMDBUF0+4,read_be32(packet+8)&0xffffffu,4);
            gcn_di_write(ios->di,cpu,GCN_DI_BASE+GCN_DI_CMDBUF0+8,0,4);
        }
        if(command==0x8d) {
            gcn_di_write(ios->di,cpu,GCN_DI_BASE+GCN_DI_CMDBUF0,0xa8000000u,4);
            gcn_di_write(ios->di,cpu,GCN_DI_BASE+GCN_DI_CMDBUF0+4,read_be32(packet+8),4);
            gcn_di_write(ios->di,cpu,GCN_DI_BASE+GCN_DI_CMDBUF0+8,need,4);
        }
        gcn_di_write(ios->di,cpu,GCN_DI_BASE+GCN_DI_MAR,output&0x1fffffffu,4);
        gcn_di_write(ios->di,cpu,GCN_DI_BASE+GCN_DI_LENGTH,need,4);
        gcn_di_write(ios->di,cpu,GCN_DI_BASE+GCN_DI_CR,GCN_DI_CR_TSTART|(command==0xe0?0:GCN_DI_CR_DMA),4);
        ios->di_immediate=command==0xe0;ios->di_output=output;
        ios->di_message=ios->message;ios->di_fd=read_be32(request+8);ios->di_waiting=true;ios->di_wait_kind=1;
        return 2; /* IPC ACK now, reply after actual shared-device completion */
    }
    case 0x79:
        if(ios->di_waiting || ios->di->cmd_pending)return IOS_DEFERRED;
        ios->di_message=ios->message;ios->di_fd=read_be32(request+8);ios->di_waiting=true;ios->di_wait_kind=2;
        return 2; /* stay pending while the shared drive's cover is open */
    case 0x7a:value=gcn_di_read(ios->di,cpu,GCN_DI_BASE+GCN_DI_CVR,4);break;
    case 0x84:value=gcn_di_read(ios->di,cpu,GCN_DI_BASE+GCN_DI_IMMBUF,4);break;
    case 0x88:value=ios->di->disc_present ? 2:1;break;
    case 0x95:value=gcn_di_read(ios->di,cpu,GCN_DI_BASE+GCN_DI_SR,4);break;
    case 0x96:value=gcn_di_read(ios->di,cpu,GCN_DI_BASE+GCN_DI_CR,4);break;
    case 0x7e:di_registers(ios,cpu);ios->result=1;return 1;
    case 0x85:case 0x86:case 0x89: {
        const u32 old=gcn_di_read(ios->di,cpu,GCN_DI_BASE+GCN_DI_CVR,4);
        value=old&GCN_DI_CVR_CVRINTMASK;
        if(command==0x85)value=0;
        if(command==0x86)value|=GCN_DI_CVR_CVRINT;
        if(command==0x89)value|=GCN_DI_CVR_CVRINTMASK;
        gcn_di_write(ios->di,cpu,GCN_DI_BASE+GCN_DI_CVR,value,4);
        ios->result=1;return 1;
    }
    case 0x8a:
        gcn_di_reset_drive(ios->di,read_be32(packet+4)!=0);
        di_registers(ios,cpu);ios->result=1;return 1;
    default:
        return unsupported_request(ios,-4,false,"DI ioctl");
    }
    if(output_size<4 || !ios_memory(cpu,output,&available) || available<4) {
        ios->result=32;return 1;
    }
    mem_write32_cia(cpu,output,value,cpu->pc);ios->result=1;
    return 1;
}
enum { IOS_RELOAD_ACK=5 };
/* A disc's startup code can restart its boot IOS before opening the
 * controller devices. Keep the running Broadway title and mounted media.
 * Never handle a different slot, installed IOS, or a live device reload
 * through this startup path. */
static bool restart_boot_ios(WiiIosNative* ios,CPUState* cpu,u64 title,const u8* view) {
    const WiiNativeIosProfile* profile=wii_native_ios_profile(title);
    if(!profile || !ios->disc || wii_disc_ios(ios->disc)!=(u32)title ||
       ios->bluetooth || ios->di_waiting || ios->sd_event_message ||
       !wii_es_native_ios_view(ios->fs,title,view))return false;
    for(unsigned i=0;i<24;i++)
        if(ios->descriptors[i]>8 || ios->descriptors[i]==5 || ios->keyboard_messages[i])return false;
    lock_requests();
    IpcRequests* q=find_requests(ios);
    if(q && q->count){unlock_requests();return false;}
    WiiNetwork* network=q?q->network:NULL;
    if(q)q->network=NULL;
    ios->network=NULL;
    unlock_requests();
    wii_network_destroy(network);
    memset(ios->descriptors,0,sizeof ios->descriptors);
    memset(ios->es_uids,0,sizeof ios->es_uids);
    ios->event_waiting=ios->event_ready=false;
    ios->event_message=ios->event_output=ios->event_fd=0;
    ios->di_initialized=false;
    ios->di_partition_closed=true;
    ios->kd_suspend_count=ios->kd_shutdown_event=0;
    ios->kd_shutdown_requested=false;
    mem_write32_cia(cpu,0x80003140u,((u32)title<<16)|profile->revision,cpu->pc);
    if(getenv("WIILLR_IOS_TRACE"))fprintf(stderr,"ES restarted native boot IOS %u\n",(u32)title);
    return true;
}
static int execute(WiiIosNative* ios,CPUState* cpu) {
    u32 available;
    const u8* request=ios_memory(cpu,ios->message,&available);
    if(!request || available<32 || (ios->message&3))return false;
    ios->command=read_be32(request);
    const u32 fd=read_be32(request+8);
    if(ios->command==6 && fd<24 && ios->descriptors[fd]==3 &&
       (ios->di_waiting || (ios->di && ios->di->cmd_pending))) {
        const u32 operation=read_be32(request+12);
        if(operation==0x12 || operation==0x70 || operation==0x71 || operation==0x79 ||
           operation==0x8d || operation==0xa4 || operation==0xe0)return IOS_DEFERRED;
    }
    if(getenv("WIILLR_IOS_TRACE")) {
        fprintf(stderr,"IOS request command=%u fd=%u argument=%08x\n",ios->command,fd,read_be32(request+12));
        if(ios->command==7 && fd<24 && ios->descriptors[fd]==6) {
            const u32 inputs=read_be32(request+16),outputs=read_be32(request+20);
            const u8* vectors=ios_memory(cpu,read_be32(request+24),&available);
            if(inputs<=8 && outputs<=8 && vectors && available>=(inputs+outputs)*8)
                for(u32 n=0;n<inputs+outputs;n++)fprintf(stderr,"ES vector%u address=%08x size=%u\n",n,
                    read_be32(vectors+n*8),read_be32(vectors+n*8+4));
            if(inputs && vectors && available>=8 && read_be32(vectors+4)==8 &&
               (read_be32(request+12)==8 || read_be32(request+12)==0x17 || read_be32(request+12)==0x18)) {
                const u8* title=ios_memory(cpu,read_be32(vectors),&available);
                if(title && available>=8)fprintf(stderr,"ES %s title=%08x%08x\n",
                    read_be32(request+12)==8?"launch":"deletion",read_be32(title),read_be32(title+4));
            }
        }
    }
    if(ios->command==1) {
        const u8* path=ios_memory(cpu,read_be32(request+12),&available);
        if(!path || !memchr(path,0,available<64 ? available:64))return false;
        u8 device=0;
        if(!strcmp((const char*)path,"/dev/stm/immediate"))device=1;
        if(!strcmp((const char*)path,"/dev/stm/eventhook"))device=2;
        if(!strcmp((const char*)path,"/dev/di") && ios->di)device=3;
        if(!strcmp((const char*)path,"/dev/fs") && ios->fs)device=4;
        /* ES descriptors bind to this boot's real copied NAND. Individual ES
         * operations remain unsupported until their actual contracts exist. */
        if(!strcmp((const char*)path,"/dev/es") && ios->fs)device=6;
        if(!strcmp((const char*)path,"/dev/net/kd/request") && ios->fs)device=7;
        if(!strcmp((const char*)path,"/dev/net/kd/time") && ios->fs)device=8;
        if(!strcmp((const char*)path,"/dev/net/ncd/manage") && ios->fs)device=10;
        if(!strcmp((const char*)path,"/dev/usb/oh1/57e/305"))device=9;
        if(!strcmp((const char*)path,"/dev/usb/kbd"))device=11;
        if(!strcmp((const char*)path,"/dev/net/ip/top"))device=12;
        if(!strcmp((const char*)path,"/dev/sdio/slot0"))device=13;
        if(!strcmp((const char*)path,"/dev/usb/oh0"))device=15;
        if(!strcmp((const char*)path,"/dev/usb/oh0/1209/5740"))device=16;
        if(!strcmp((const char*)path,"/dev/usb/oh0/1209/5741"))device=17;
        if(!strcmp((const char*)path,"/dev/net/wd/command"))device=14;
        if(path[0]=='/' && strncmp((const char*)path,"/dev/",5) && ios->fs)device=5;
        if(!device) {
            return unsupported_request(ios,-6,true,"device open");
        }
        if(device>=15) {
            lock_requests();IpcRequests* q=keyboard_requests(ios);
            if(q && !q->peripherals)q->peripherals=wii_peripherals_create();
            WiiPeripheralsConfig config;wii_peripherals_get(q?q->peripherals:NULL,&config);
            const bool present=q && q->peripherals && (device==15 || config.usb[device-16].kind!=WII_USB_NONE);
            unlock_requests();if(!present){ios->result=-6;return true;}
        }
        if(getenv("WIILLR_IOS_TRACE"))fprintf(stderr,"IOS open device=%u path=%s\n",device,(const char*)path);
        if(device!=14 && read_be32(request+16)>3) {ios->result=-4;return true;}
        ios->result=-5;
        for(u32 n=0;n<24;n++)if(!ios->descriptors[n]) {
            if(device==11) {
                lock_requests();IpcRequests* q=keyboard_requests(ios);
                if(!q || q->keyboard_cancel[n]){unlock_requests();ios->result=-22;return true;}
                free(q->keyboards[n]);q->keyboards[n]=calloc(1,sizeof *q->keyboards[n]);
                if(!q->keyboards[n]){unlock_requests();ios->result=-22;return true;}
                keyboard_flush(q);unlock_requests();
            }
            if(device==14) {
                if(!network_ready(ios)){ios->result=-22;return true;}
                const s32 opened=wii_network_wireless_open(ios->network,n,read_be32(request+16));
                if(opened<0){ios->result=opened;return true;}
            }
            if(device==9 && !ios->bluetooth) {
                const WiiBluetoothStore store={ios->fs,wii_fs_bt_read,wii_fs_bt_write};
                ios->bluetooth=wii_bluetooth_create(cpu,ios->gpio_out,ios->fs?&store:NULL);if(!ios->bluetooth)return 0;
                if((host_session_owner==ios || ios->disc) && !wii_bluetooth_pair_first_remote(ios->bluetooth))return 0;
            }
            if(device==5) {
                const s32 opened=wii_fs_open(ios->fs,(const char*)path,read_be32(request+16));
                if(opened<0) {ios->result=opened;return true;}
                ios->fs_handles[n]=(u32)opened;
            }
            if(device==3 && !ios->di_initialized) {di_registers(ios,cpu);ios->di_initialized=true;}
            if(device==6)ios->es_uids[n]=wii_fs_uid(ios->fs);
            if(device>=15){lock_requests();IpcRequests* q=find_requests(ios);if(q)wii_peripherals_open(q->peripherals,n,device);unlock_requests();}
            ios->descriptors[n]=device;ios->result=(s32)n;break;
        }
        return true;
    }
    if(ios->command==6 && fd<24 && ios->descriptors[fd]==3 && ios->di)
        return di_ioctl(ios,cpu,request);
    if(ios->command==7 && fd<24 && ios->descriptors[fd]==3 && ios->di && read_be32(request+12)==0x8b)
        return di_reopen_game(ios,cpu,request);
    if((ios->command==6 || ios->command==7) && fd<24 && ios->descriptors[fd]==12) {
        if(!network_ready(ios)){ios->result=-22;return 1;}
        const int status=wii_network_submit(ios->network,cpu,ios->message,&ios->result);
        return status?status:unsupported_request(ios,-4,false,"IP command");
    }
    if(ios->command==7 && fd<24 && ios->descriptors[fd]==14 && ios->network) {
        const int status=wii_network_wireless_submit(ios->network,cpu,ios->message,&ios->result);
        return status?status:unsupported_request(ios,-4,false,"wireless command");
    }
    if(ios->command==7 && fd<24 && ios->descriptors[fd]==9 && ios->bluetooth)
        return wii_bluetooth_submit(ios->bluetooth,ios->message)?2:0;
    if(ios->command==6 && fd<24 && ios->descriptors[fd]==13 && read_be32(request+12)==7) {
        const u32 size=read_be32(request+20),output=read_be32(request+24),out_size=read_be32(request+28);
        const u8* sd=ios_memory(cpu,read_be32(request+16),&available);
        ios->result=-4;
        if(!sd || size<36 || available<size || (out_size && (!ios_memory(cpu,output,&available) || available<out_size)))return 1;
        const u32 command=read_be32(sd),event=read_be32(sd+12);
        if(getenv("WIILLR_IOS_TRACE"))fprintf(stderr,"SDIO command=%02x event=%u\n",command,event);
        if(command==0x40) {
            if(event!=1 && event!=2)return 1;
            if(ios->sd_event_message){ios->result=-2;return 1;}
            lock_requests();IpcRequests* q=keyboard_requests(ios);
            if(!q){unlock_requests();ios->result=-22;return 1;}
            q->sd_event_kind=event;const bool present=wii_peripherals_sd_present(q->peripherals);unlock_requests();
            if(present==(event==1)){ios->result=(s32)event;return 1;}
            ios->sd_event_message=ios->message;ios->sd_event_fd=fd;
            return 2; /* insertion wait: ACK now, complete only on an event or cancellation */
        }
        if(command==0x41) {
            if(!ios->sd_event_message || ios->sd_event_fd!=fd)return 1;
            ios->sd_event_cancelled=true;ios->result=0;return 1;
        }
        /* All ordinary card commands continue through the image device. */
    }
    if(fd<24 && (ios->descriptors[fd]==13 || (ios->descriptors[fd]>=15 && ios->descriptors[fd]<=17)) && (ios->command==6 || ios->command==7)) {
        lock_requests();IpcRequests* q=keyboard_requests(ios);
        if(q && !q->peripherals)q->peripherals=wii_peripherals_create();
        if(q)wii_peripherals_keyboard_input(q->peripherals,&q->keyboard_report);
        const int status=q && q->peripherals?wii_peripherals_submit(q->peripherals,cpu,request,ios->message,ios->descriptors[fd],&ios->result):0;
        unlock_requests();return status;
    }
    if(fd<24 && ios->descriptors[fd]==11) {
        if(ios->command==4) {
            /* The Menu SDK writes its naturally padded {u32 device;u8 leds;}
             * (8 bytes); retain the packed 5-byte form too. Padding is not
             * part of the command. Consume LED changes for virtual device0
             * without changing the host's physical keyboard LEDs. */
            const u8* command=ios_memory(cpu,read_be32(request+12),&available);
            ios->result=-4;
            const u32 size=read_be32(request+16);
            if((size!=5 && size!=8) || !command || available<size || read_be32(command)!=0)return 1;
            ios->result=0;return 1;
        }
        if(ios->command==6) {
            /* Reads block until this descriptor's next real connection or
             * full HID report; no empty successful event is fabricated. */
            ios->result=-4;
            const u32 output=read_be32(request+24),size=read_be32(request+28);
            if(size<16 || !ios_memory(cpu,output,&available) || available<size)return 1;
            if(ios->keyboard_messages[fd]){ios->result=-2;return 1;}
            ios->keyboard_messages[fd]=ios->message;return 2;
        }
        if(ios->command==3 || ios->command==5 || ios->command==7){ios->result=-4;return 1;}
    }
    if(ios->command==7 && fd<24 && ios->descriptors[fd]==10 &&
       (read_be32(request+12)==1 || read_be32(request+12)==2)) {
        ios->result=-4;const bool locking=read_be32(request+12)==1;
        if(read_be32(request+16)!=(locking?0u:1u) || read_be32(request+20)!=1)return 1;
        const u8* vectors=ios_memory(cpu,read_be32(request+24),&available);
        if(!vectors || available<(locking?8u:16u))return 1;
        u32 handle=0;
        if(!locking){const u8* input=ios_memory(cpu,read_be32(vectors),&available);
            if(read_be32(vectors+4)<4 || !input || available<read_be32(vectors+4))return 1;handle=read_be32(input);vectors+=8;}
        const u32 output=read_be32(vectors),size=read_be32(vectors+4);
        if(size<(locking?8u:4u) || !ios_memory(cpu,output,&available) || available<size)return 1;
        s32 result=0;
        if(locking){if(ios->ncd_lock)result=-4;else{
            ios->ncd_serial=(ios->ncd_serial+1)&0x7fffffffu;if(!ios->ncd_serial)ios->ncd_serial=1;
            ios->ncd_lock=ios->ncd_serial;mem_write32_cia(cpu,output+4,ios->ncd_lock,cpu->pc);
        }}
        else if(!handle || handle!=ios->ncd_lock)result=-3;else ios->ncd_lock=0;
        mem_write32_cia(cpu,output,(u32)result,cpu->pc);ios->result=0;return 1;
    }
    if(ios->command==7 && fd<24 && ios->descriptors[fd]==10 && read_be32(request+12)==7) {
        ios->result=-4;
        if(read_be32(request+16)!=0 || read_be32(request+20)!=1)return 1;
        const u8* vector=ios_memory(cpu,read_be32(request+24),&available);
        if(!vector || available<8 || read_be32(vector+4)<8)return 1;
        const u32 output=read_be32(vector),size=read_be32(vector+4);
        if(!ios_memory(cpu,output,&available) || available<size)return 1;
        u8 config[WIILLR_NETWORK_CONFIG_SIZE]={0};
        if(ios->ncd_config_valid)memcpy(config,ios->ncd_config,sizeof config);
        else {ios->result=ios->fs?wii_fs_network_config(ios->fs,config):0;if(ios->result)return 1;}
        const bool link=wii_network_host_profile_selected(config,sizeof config) && network_ready(ios) && wii_network_link(ios->network);
        const u32 status=config[4]==1?(link?5u:4u):config[4]==2?(link?3u:2u):2u;
        mem_write32_cia(cpu,output,0,cpu->pc);mem_write32_cia(cpu,output+4,status,cpu->pc);
        ios->result=0;return 1;
    }
    if(ios->command==7 && fd<24 && ios->descriptors[fd]==10 && read_be32(request+12)==8 && ios->fs) {
        ios->result=-4;
        if(read_be32(request+16)!=0 || read_be32(request+20)!=2)return 1;
        const u8* vectors=ios_memory(cpu,read_be32(request+24),&available);
        if(!vectors || available<16 || read_be32(vectors+4)<4 || read_be32(vectors+12)<6)return 1;
        const u32 output=read_be32(vectors),mac_output=read_be32(vectors+8);
        if(!ios_memory(cpu,output,&available) || available<read_be32(vectors+4) ||
           !ios_memory(cpu,mac_output,&available) || available<read_be32(vectors+12))return 1;
        u8 mac[6];if(!wii_fs_network_mac(ios->fs,mac)){ios->result=-117;return 1;}
        for(u32 n=0;n<6;n++)mem_write8_cia(cpu,mac_output+n,mac[n],cpu->pc);
        mem_write32_cia(cpu,output,0,cpu->pc);ios->result=0;return 1;
    }
    if(ios->command==7 && fd<24 && ios->descriptors[fd]==10 &&
       (read_be32(request+12)==3 || read_be32(request+12)==5) && ios->fs) {
        ios->result=-4;
        if(read_be32(request+16)!=0 || read_be32(request+20)!=2)return 1;
        const u8* vectors=ios_memory(cpu,read_be32(request+24),&available);
        if(!vectors || available<16 || read_be32(vectors+4)!=WIILLR_NETWORK_CONFIG_SIZE ||
           read_be32(vectors+12)<(read_be32(request+12)==3?8u:32u))return 1;
        const u32 output=read_be32(vectors),status=read_be32(vectors+8);
        if(!ios_memory(cpu,output,&available) || available<WIILLR_NETWORK_CONFIG_SIZE ||
           !ios_memory(cpu,status,&available) || available<read_be32(vectors+12))return 1;
        if(read_be32(request+12)==5 || !ios->ncd_config_valid) {
            ios->result=wii_fs_network_config(ios->fs,ios->ncd_config);if(ios->result)return 1;ios->ncd_config_valid=true;
        }
        ios->result=0;
        if(!ios->result) {
            for(u32 n=0;n<sizeof ios->ncd_config;n++)mem_write8_cia(cpu,output+n,ios->ncd_config[n],cpu->pc);
            mem_write32_cia(cpu,status,0,cpu->pc);
            if(read_be32(request+12)==3)mem_write32_cia(cpu,status+4,0,cpu->pc);
        }
        return 1;
    }
    if(ios->command==7 && fd<24 && ios->descriptors[fd]==10 &&
       (read_be32(request+12)==4 || read_be32(request+12)==6) && ios->fs) {
        ios->result=-4;
        if(read_be32(request+16)!=1 || read_be32(request+20)!=1)return 1;
        const u8* vectors=ios_memory(cpu,read_be32(request+24),&available);
        if(!vectors || available<16 || read_be32(vectors+4)!=WIILLR_NETWORK_CONFIG_SIZE || read_be32(vectors+12)<4)return 1;
        const u32 address=read_be32(vectors),status=read_be32(vectors+8);
        const u8* config=ios_memory(cpu,address,&available);
        if(!config || available<WIILLR_NETWORK_CONFIG_SIZE ||
           !ios_memory(cpu,status,&available) || available<read_be32(vectors+12))return 1;
        ios->result=read_be32(request+12)==6?wii_fs_network_config_write(ios->fs,config):0;
        if(!ios->result){memcpy(ios->ncd_config,config,sizeof ios->ncd_config);ios->ncd_config_valid=true;mem_write32_cia(cpu,status,0,cpu->pc);}
        return 1;
    }
    if(ios->command==6 && fd<24 && ios->descriptors[fd]==7 &&
       (read_be32(request+12)==8 || read_be32(request+12)==9 || read_be32(request+12)==0x0d)) {
        // Socket and background mail workers are absent in this offline
        // profile. Never claim a socket lock or a worker's mail-cache flush.
        const u32 output=read_be32(request+24),size=read_be32(request+28);
        ios->result=-4;
        if(read_be32(request+20) || !output || (output&3) || size<4 ||
           !ios_memory(cpu,output,&available) || available<size)return 1;
        mem_write32_cia(cpu,output,(u32)-39,cpu->pc);ios->result=0;return 1;
    }
    if(ios->command==6 && fd<24 && ios->descriptors[fd]==7 && read_be32(request+12)==0x1e) {
        const u32 output=read_be32(request+24),size=read_be32(request+28);
        ios->result=-4;
        if(read_be32(request+20) || !output || (output&3) || size<16 ||
           !ios_memory(cpu,output,&available) || available<size)return 1;
        // An offline scheduler has no network permissions, active workers,
        // completed jobs or worker error history. The snapshot is 256 bytes.
        const u32 bytes=size<256 ? size:256;
        for(u32 n=0;n<bytes;n++)mem_write8_cia(cpu,output+n,0,cpu->pc);
        ios->result=0;return 1;
    }
    if(ios->command==6 && fd<24 && ios->descriptors[fd]==7 &&
       (read_be32(request+12)>=1 && read_be32(request+12)<=3)) {
        // KD returns its nesting count, including locks held while the PPC
        // accesses local WC24 files. This provider has an empty worker queue;
        // download/mail execution remains unsupported independently of this gate.
        ios->result=-4;
        const u32 operation=read_be32(request+12),input_size=read_be32(request+20);
        const u32 output=read_be32(request+24),size=read_be32(request+28);
        const u32 minimum=operation==2?4:32;
        if(!output || (output&3) || size<minimum ||
           !ios_memory(cpu,output,&available) || available<size)return 1;
        if(operation==2) {
            const u32 address=read_be32(request+16);const u8* input=ios_memory(cpu,address,&available);
            if(!address || (address&3) || input_size<4 || !input || available<input_size)return 1;
            if(read_be32(input))return unsupported_request(ios,-4,false,"WC24 try-suspend flags");
        }else if(input_size)return 1;
        if(operation==3) {
            if(ios->kd_suspend_count)--ios->kd_suspend_count;
        }else {
            if(ios->kd_suspend_count==0x7fffffffu) {
                mem_write32_cia(cpu,output,(u32)-3,cpu->pc);ios->result=0;return 1;
            }
            ++ios->kd_suspend_count;
        }
        mem_write32_cia(cpu,output,ios->kd_suspend_count,cpu->pc);ios->result=0;return 1;
    }
    if(ios->command==6 && fd<24 && ios->descriptors[fd]==1 && read_be32(request+12)==0x3002) {
        // Releasing the hook completes its original request with no event.
        // The mailbox delivers that completion before replying to this call.
        ios->result=-6; /* IPC_ENOENT */
        if(ios->event_waiting && !ios->event_ready) {
            mem_write32_cia(cpu,ios->event_output,0,cpu->pc);
            ios->event_ready=true;
            ios->result=0;
        }
        return 1;
    }
    if(ios->command==6 && fd<24 && ios->descriptors[fd]==1 && read_be32(request+12)==0x5001 && ios->hollywood) {
        ios->result=-4;
        const u32 input=read_be32(request+16),output=read_be32(request+24);
        const u8* data=ios_memory(cpu,input,&available);
        if(!input || (input&3) || read_be32(request+20)<32 || !data || available<32 ||
           !output || (output&3) || read_be32(request+28)<32 ||
           !ios_memory(cpu,output,&available) || available<32)return 1;
        u32 set[3],keep[3],old[3],flags;
        for(unsigned n=0;n<3;n++){set[n]=read_be32(data+n*4);keep[n]=read_be32(data+16+n*4);}
        if(!wii_hollywood_video_update(ios->hollywood,set,keep,old,&flags)) {
            return unsupported_request(ios,-4,false,"video control");
        }
        for(unsigned n=0;n<3;n++)mem_write32_cia(cpu,output+n*4,old[n],cpu->pc);
        mem_write32_cia(cpu,output+12,flags,cpu->pc);ios->result=0;return 1;
    }
    if(ios->command==6 && fd<24 && ios->descriptors[fd]==7 && read_be32(request+12)==0x28) {
        const u32 address=read_be32(request+16),input_size=read_be32(request+20);
        const u32 output=read_be32(request+24),output_size=read_be32(request+28);
        const u8* input=ios_memory(cpu,address,&available);
        ios->result=-4;
        if(!address || (address&3) || input_size<4 || !input || available<input_size)return 1;
        const u32 event=read_be32(input);
        if(output_size && (!output || (output&3) ||
           !ios_memory(cpu,output,&available) || available<output_size))return 1;
        /* NWC24 shutdown preparation advertises the PPC's shutdown event and
         * drains network work; it does not reset the PPC itself. This offline
         * provider owns no sockets, network workers or keyboard LEDs. Its
         * queue is already empty. The completion is the IPC result, not a
         * service-result word in the unused caller output buffer. */
        ios->kd_shutdown_event=event;ios->kd_shutdown_requested=true;
        ios->result=0;return 1;
    }
    if(ios->command==6 && fd<24 && ios->descriptors[fd]==7 && read_be32(request+12)==0x22) {
        const u32 address=read_be32(request+16),output=read_be32(request+24);
        const u8* input=ios_memory(cpu,address,&available);
        ios->result=-4;
        if(!address || (address&3) || read_be32(request+20)<4 || !input || available<4 ||
           !output || (output&3) || read_be32(request+28)<4 ||
           !ios_memory(cpu,output,&available) || available<4)return 1;
        /* NWC24 SetScriptMode. This profile has no network script engine.
         * Report WC24_ERR_DISABLED through the service result, rather than
         * acknowledging script execution or silently enabling network work. */
        const s32 result=read_be32(input)<=1 ? -39 : -3;
        mem_write32_cia(cpu,output,(u32)result,cpu->pc);ios->result=0;return 1;
    }
    if(ios->command==6 && fd<24 && ios->descriptors[fd]==7 && read_be32(request+12)==0x0f && ios->fs) {
        const u32 output=read_be32(request+24);
        ios->result=-4;
        if(read_be32(request+20) || !output || (output&3) || read_be32(request+28)<32 ||
           !ios_memory(cpu,output,&available) || available<32)return 1;
        u64 id=0;u32 stage=0;
        const s32 status=wii_fs_wc24_generate_id(ios->fs,&id,&stage);
        mem_write32_cia(cpu,output,(u32)status,cpu->pc);
        if(!status || status==-35 || status==-36) {
            mem_write32_cia(cpu,output+4,(u32)(id>>32),cpu->pc);
            mem_write32_cia(cpu,output+8,(u32)id,cpu->pc);
            mem_write32_cia(cpu,output+12,stage,cpu->pc);
        }
        ios->result=0;return 1;
    }
    if(ios->command==6 && fd<24 && ios->descriptors[fd]==8 && read_be32(request+12)==0x17) {
        const u32 address=read_be32(request+16),output=read_be32(request+24);
        const u8* input=ios_memory(cpu,address,&available);
        ios->result=-4;
        if(!address || (address&3) || read_be32(request+20)<8 || !input || available<8 ||
           !output || (output&3) || read_be32(request+28)<4 ||
           !ios_memory(cpu,output,&available) || available<4)return 1;
        /* Synchronize the network service's RTC to the actual PPC-supplied
         * counter. Universal UTC is not inferred from this counter. The
         * persistent misc.bin update has no implemented contract yet. */
        if(read_be32(input+4)!=0)return unsupported_request(ios,-4,false,"WC24 persistent RTC update");
        ios->kd_rtc=read_be32(input);ios->kd_rtc_cycles=cpu->cycles;ios->kd_rtc_set=true;
        mem_write32_cia(cpu,output,0,cpu->pc);ios->result=0;return 1;
    }
    if(ios->command==6 && fd<24 && ios->descriptors[fd]==8) {
        const u32 operation=read_be32(request+12),output=read_be32(request+24),extent=read_be32(request+28);
        if(operation==0x14 || operation==0x18) {
            ios->result=-4;
            if(read_be32(request+20) || !output || (output&3) || extent<12 ||
               !ios_memory(cpu,output,&available) || available<extent || !ios->kd_utc_set ||
               (operation==0x18 && !ios->kd_rtc_set) || cpu->cycles<ios->kd_utc_cycles ||
               (operation==0x18 && cpu->cycles<ios->kd_rtc_cycles))return 1;
            u64 value=ios->kd_utc+(cpu->cycles-ios->kd_utc_cycles)/729000000ull;
            if(operation==0x18)value-=(u32)(ios->kd_rtc+(cpu->cycles-ios->kd_rtc_cycles)/729000000ull);
            mem_write32_cia(cpu,output,0,cpu->pc);mem_write32_cia(cpu,output+4,(u32)(value>>32),cpu->pc);
            mem_write32_cia(cpu,output+8,(u32)value,cpu->pc);ios->result=0;return 1;
        }
        if(operation==0x15) {
            ios->result=-4;
            const u8* input=ios_memory(cpu,read_be32(request+16),&available);
            if(read_be32(request+20)<12 || !input || available<read_be32(request+20) || !output || (output&3) ||
               extent<4 || !ios_memory(cpu,output,&available) || available<extent)return 1;
            if(read_be32(input+8))return unsupported_request(ios,-4,false,"WC24 persistent UTC update");
            ios->kd_utc=(u64)read_be32(input)<<32|read_be32(input+4);ios->kd_utc_cycles=cpu->cycles;ios->kd_utc_set=true;
            mem_write32_cia(cpu,output,0,cpu->pc);ios->result=0;return 1;
        }
    }
    if(ios->command==6 && fd<24 && ios->descriptors[fd]==1 && read_be32(request+12)==0x6002) {
        /* STM_LEDMode is a setting, not a request to turn the LED on. The
         * PPC ABI is also exercised by libogc STM_SetLedMode. Flash/pattern
         * requests remain unsupported until their timing is implemented. */
        const u8* input=ios_memory(cpu,read_be32(request+16),&available);
        ios->result=-4;
        if(read_be32(request+20)!=32 || !input || available<32 ||
           read_be32(request+28)!=32 ||
           !ios_memory(cpu,read_be32(request+24),&available) || available<32)return 1;
        const u32 mode=read_be32(input);
        if(mode>2)return 1; /* invalid setting; keep the current LED state */
        ios->led_mode=mode;
        if(!mode && ios->gpio_out)*ios->gpio_out&=~0x20u;
        ios->result=0;return 1;
    }
    if(ios->command==7 && fd<24 && ios->descriptors[fd]==6 && ios->fs) {
        const u32 operation=read_be32(request+12);
        if(operation==8) {
            ios->result=-1017;
            if(read_be32(request+16)!=2 || read_be32(request+20))return 1;
            const u32 table=read_be32(request+24);
            const u8* vectors=ios_memory(cpu,table,&available);
            if((table&3) || !vectors || available<16 || read_be32(vectors+4)!=8 || read_be32(vectors+12)!=0xd8)return 1;
            const u8* id=ios_memory(cpu,read_be32(vectors),&available);if(!id || available<8)return 1;
            const u64 title=(u64)read_be32(id)<<32|read_be32(id+4);
            const u8* view=ios_memory(cpu,read_be32(vectors+8),&available);if(!view || available<0xd8)return 1;
            if(restart_boot_ios(ios,cpu,title,view)){ios->result=0;return IOS_RELOAD_ACK;}
            if(!ios->validate_launch)return 0;
            WiiTitleLaunch launch={0};
            if(!wii_es_prepare_launch(ios->fs,title,view,&launch,&ios->result))return 0;
            if(ios->result)return 1;
            if(!ios->validate_launch(ios->launch_user,&launch)) {
                wii_es_release_launch(&launch);ios->result=-1017;return 1;
            }
            ios->launch=launch;ios->launch_pending=true;
            cpu->cycle_deadline=cpu->cycles;
            return 3; /* ACK only; the owner bootstraps the new PPC title */
        }
        if(operation==0x45) {
            // This provider has no Korean common-key slot. IOS reports
            // ES_EINVAL for that provisioning query; it is not a region test
            // that should be answered with success for every title.
            ios->result=-1017;
            if(read_be32(request+16) || read_be32(request+20))return 1;
            return 1;
        }
        if(operation==0x24) {
            ios->result=-1017;
            if(read_be32(request+16)!=3 || read_be32(request+20)!=0)return 1;
            const u8* vectors=ios_memory(cpu,read_be32(request+24),&available);
            if(!vectors || available<24 || read_be32(vectors+4)!=8 || read_be32(vectors+12)!=0xd8 || read_be32(vectors+20)!=4)return 1;
            const u8* id=ios_memory(cpu,read_be32(vectors),&available);if(!id || available<8)return 1;
            const u64 title=(u64)read_be32(id)<<32|read_be32(id+4);
            const u8* view=ios_memory(cpu,read_be32(vectors+8),&available);if(!view || available<0xd8)return 1;
            const u8* index=ios_memory(cpu,read_be32(vectors+16),&available);if(!index || available<4)return 1;
            ios->result=wii_es_title_content_open(ios->fs,title,view,read_be32(index));return 1;
        }
        if(operation==0x21) {
            ios->result=-1017;
            if(read_be32(request+16)!=1 || read_be32(request+20)!=0)return 1;
            const u8* vector=ios_memory(cpu,read_be32(request+24),&available);
            if(!vector || available<8 || read_be32(vector+4)!=8)return 1;
            const u8* id=ios_memory(cpu,read_be32(vector),&available);
            if(!id || available<8)return 1;
            ios->result=wii_es_set_uid(ios->fs,ios->es_uids[fd],(u64)read_be32(id)<<32|read_be32(id+4));return 1;
        }
        if(operation==ES_GET_STORED_CONTENT_COUNT || operation==ES_GET_STORED_CONTENTS) {
            ios->result=-1017;
            const u32 inputs=operation==ES_GET_STORED_CONTENT_COUNT?1:2;
            if(read_be32(request+16)!=inputs || read_be32(request+20)!=1)return 1;
            const u8* vectors=ios_memory(cpu,read_be32(request+24),&available);
            if(!vectors || available<(inputs+1)*8 || read_be32(vectors+4)!=8)return 1;
            const u8* id=ios_memory(cpu,read_be32(vectors),&available);
            if(!id || available<8)return 1;const u64 title=(u64)read_be32(id)<<32|read_be32(id+4);
            u32 maximum=0;
            if(inputs==2) {
                if(read_be32(vectors+12)!=4)return 1;
                const u8* count=ios_memory(cpu,read_be32(vectors+8),&available);
                if(!count || available<4)return 1;maximum=read_be32(count);
                if(maximum>UINT32_MAX/4)return 1;
            }
            const u32 output=read_be32(vectors+inputs*8),size=inputs==2?maximum*4:4;
            if(read_be32(vectors+inputs*8+4)!=size)return 1;
            u8* data=size?ios_memory(cpu,output,&available):NULL;
            if(size && (!data || available<size))return 1;
            u32 actual=0;ios->result=wii_es_stored_contents(ios->fs,title,inputs==2?data:NULL,maximum,&actual);
            if(!ios->result) {
                if(inputs==1)mem_write32_cia(cpu,output,actual,cpu->pc);
                else for(u32 n=0;n<(actual<maximum?actual:maximum)*4;n++)mem_write8_cia(cpu,output+n,data[n],cpu->pc);
            }
            return 1;
        }
        if(operation==0x17) {
            ios->result=-1017;
            if(read_be32(request+16)!=1 || read_be32(request+20)!=0)return 1;
            const u8* vector=ios_memory(cpu,read_be32(request+24),&available);
            if(!vector || available<8 || read_be32(vector+4)!=8)return 1;
            const u8* id=ios_memory(cpu,read_be32(vector),&available);
            if(!id || available<8)return 1;
            ios->result=wii_es_delete_title(ios->fs,(u64)read_be32(id)<<32|read_be32(id+4));return 1;
        }
        if(operation==ES_GET_TMD_VIEW_SIZE || operation==ES_GET_TMD_VIEW) {
            ios->result=-1017;
            const u32 inputs=operation==ES_GET_TMD_VIEW_SIZE?1:2;
            if(read_be32(request+16)!=inputs || read_be32(request+20)!=1)return 1;
            const u8* vectors=ios_memory(cpu,read_be32(request+24),&available);
            if(!vectors || available<(inputs+1)*8 || read_be32(vectors+4)<8)return 1;
            const u8* id=ios_memory(cpu,read_be32(vectors),&available);
            if(!id || available<read_be32(vectors+4))return 1;
            const u64 title=(u64)read_be32(id)<<32|read_be32(id+4);
            u32 capacity=0;
            if(inputs==2) {
                if(read_be32(vectors+12)!=4)return 1;
                const u8* length=ios_memory(cpu,read_be32(vectors+8),&available);
                if(!length || available<4)return 1;capacity=read_be32(length);
            }
            const u32 output=read_be32(vectors+inputs*8),extent=read_be32(vectors+inputs*8+4);
            if((inputs==1 && extent<4) || (inputs==2 && extent!=capacity))return 1;
            u8* data=extent?ios_memory(cpu,output,&available):NULL;
            if(extent && (!data || available<extent))return 1;
            u32 size=0;ios->result=wii_es_tmd_view(ios->fs,title,inputs==2?data:NULL,capacity,&size);
            if(!ios->result) {
                if(inputs==1)mem_write32_cia(cpu,output,size,cpu->pc);
                else if(!extent){ios->result=-1017;return 1;}
                else for(u32 n=0;n<size;n++)mem_write8_cia(cpu,output+n,data[n],cpu->pc);
            }
            return 1;
        }
        if(operation==ES_GET_TICKET_VIEW_COUNT || operation==ES_GET_TICKET_VIEWS) {
            ios->result=-1017;
            const u32 inputs=operation==ES_GET_TICKET_VIEW_COUNT?1:2;
            if(read_be32(request+16)!=inputs || read_be32(request+20)!=1)return 1;
            const u8* vectors=ios_memory(cpu,read_be32(request+24),&available);
            if(!vectors || available<(inputs+1)*8 || read_be32(vectors+4)<8)return 1;
            const u8* id=ios_memory(cpu,read_be32(vectors),&available);
            if(!id || available<read_be32(vectors+4))return 1;const u64 title=(u64)read_be32(id)<<32|read_be32(id+4);
            u32 maximum=0;
            if(inputs==2) {
                if(read_be32(vectors+12)!=4)return 1;
                const u8* count=ios_memory(cpu,read_be32(vectors+8),&available);
                if(!count || available<4)return 1;maximum=read_be32(count);
                if(maximum>UINT32_MAX/0xd8)return 1;
            }
            const u32 output=read_be32(vectors+inputs*8),size=inputs==2?maximum*0xd8:4;
            const u32 extent=read_be32(vectors+inputs*8+4);
            if(extent<size)return 1;
            u8* data=extent?ios_memory(cpu,output,&available):NULL;
            if(extent && (!data || available<extent))return 1;
            u32 actual=0;ios->result=wii_es_ticket_views(ios->fs,title,inputs==2?data:NULL,maximum,&actual);
            if(title==0x0000000100000002ull && host_session_owner==ios &&
               (ios->result || !actual)) {
                host_menu_return=true;cpu->cycle_deadline=cpu->cycles;
            }
            if(getenv("WIILLR_IOS_TRACE"))fprintf(stderr,"ES ticket views title=%016llx count=%u result=%d\n",
                (unsigned long long)title,actual,ios->result);
            if(!ios->result) {
                if(inputs==1)mem_write32_cia(cpu,output,actual,cpu->pc);
                else for(u32 n=0;n<(actual<maximum?actual:maximum)*0xd8;n++)mem_write8_cia(cpu,output+n,data[n],cpu->pc);
            }
            return 1;
        }
        if(operation==0x0e || operation==0x0f) {
            ios->result=-1017;
            const u32 inputs=operation==0x0f;
            if(read_be32(request+16)!=inputs || read_be32(request+20)!=1)return 1;
            const u8* vectors=ios_memory(cpu,read_be32(request+24),&available);
            if(!vectors || available<(inputs+1)*8)return 1;
            u32 maximum=0;
            if(inputs) {
                if(read_be32(vectors+4)!=4)return 1;
                const u8* count=ios_memory(cpu,read_be32(vectors),&available);
                if(!count || available<4)return 1;maximum=read_be32(count);
                if(maximum>UINT32_MAX/8)return 1;
            }
            const u32 output=read_be32(vectors+inputs*8),size=inputs?maximum*8:4;
            if(read_be32(vectors+inputs*8+4)!=size)return 1;
            u8* data=size?ios_memory(cpu,output,&available):NULL;
            if(size && (!data || available<size))return 1;
            u32 actual=0;ios->result=wii_es_titles(ios->fs,inputs?data:NULL,maximum,&actual);
            if(!ios->result) {
                if(!inputs)mem_write32_cia(cpu,output,actual,cpu->pc);
                else for(u32 n=0;n<(actual<maximum?actual:maximum)*8;n++)mem_write8_cia(cpu,output+n,data[n],cpu->pc);
            }
            return 1;
        }
        if(operation==0x16) {
            ios->result=-1017;
            if(read_be32(request+16)!=1 || read_be32(request+20)!=2)return 1;
            const u8* vectors=ios_memory(cpu,read_be32(request+24),&available);
            if(!vectors || available<24 || read_be32(vectors+4)!=8 ||
               read_be32(vectors+12)%8 || read_be32(vectors+20)!=4)return 1;
            const u32 output=read_be32(vectors+16),limits=read_be32(vectors+8),size=read_be32(vectors+12);
            const u8* input=ios_memory(cpu,read_be32(vectors),&available);
            if(!input || available<8)return 1;
            const u64 ticket_id=(u64)read_be32(input)<<32|read_be32(input+4);
            if(!ios_memory(cpu,output,&available) || available<4 ||
               (size && (!ios_memory(cpu,limits,&available) || available<size)))return 1;
            /* An actual unrestricted ticket has no applicable usage limits.
             * Never use this empty result to bypass a restricted ticket. */
            if(!wii_es_unlimited_ticket(ios->fs,ticket_id,&ios->result))return 0;
            if(!ios->result)mem_write32_cia(cpu,output,0,cpu->pc);
            return 1;
        }
        if(operation==0x39 || operation==0x3a) {
            /* DIGetTMDSize and DIGetTMD refer to the active partition,
             * independently of the installed title database. */
            ios->result=-1017;
            const u32 inputs=operation==0x39?0:1;
            if(read_be32(request+16)!=inputs || read_be32(request+20)!=1)return 1;
            const u8* v=ios_memory(cpu,read_be32(request+24),&available);
            if(!v || available<(inputs+1)*8)return 1;
            u32 size;
            const u8* tmd=wii_disc_tmd(ios->disc,&size);
            if(!tmd)return 1;
            const u32 out=read_be32(v+inputs*8),capacity=read_be32(v+inputs*8+4);
            if(!ios_memory(cpu,out,&available) || capacity>available)return 1;
            if(!inputs) {
                if(capacity!=4)return 1;
                mem_write32_cia(cpu,out,size,cpu->pc);
            } else {
                if(read_be32(v+4)!=4 || capacity<size)return 1;
                const u8* limit=ios_memory(cpu,read_be32(v),&available);
                if(!limit || available<4 || read_be32(limit)!=capacity)return 1;
                for(u32 n=0;n<size;n++)mem_write8_cia(cpu,out+n,tmd[n],cpu->pc);
            }
            ios->result=0;
            return 1;
        }
        if(operation==0x1b) {
            ios->result=-1017;
            if(read_be32(request+16)!=1 || read_be32(request+20)!=1)return 1;
            const u8* vectors=ios_memory(cpu,read_be32(request+24),&available);
            if(!vectors || available<16 || read_be32(vectors+12)!=0xd8)return 1;
            const u32 size=read_be32(vectors+4),output=read_be32(vectors+8);
            const u8* ticket=size?ios_memory(cpu,read_be32(vectors),&available):NULL;
            if(size && (size!=0x2a4 || !ticket || available<size))return 1;
            if(!ios_memory(cpu,output,&available) || available<0xd8)return 1;
            u8 view[0xd8];
            /* A zero-length input asks for the running title. Disc boots
             * have a mounted partition and need no installed channel. */
            if(!size && ios->disc)ios->result=wii_disc_ticket_view(ios->disc,view)?0:-1017;
            else ios->result=wii_es_ticket_view(ios->fs,ticket,size,view);
            if(!ios->result)for(u32 n=0;n<sizeof view;n++)mem_write8_cia(cpu,output+n,view[n],cpu->pc);
            return 1;
        }
        if(operation==9 || operation==10 || operation==11 || operation==0x23) {
            ios->result=-1017;
            const u32 count=operation==0x23?3:1,outputs=operation==10?1:0;
            if(read_be32(request+16)!=count || read_be32(request+20)!=outputs)return 1;
            const u8* vectors=ios_memory(cpu,read_be32(request+24),&available);
            if(!vectors || available<(count+outputs)*8)return 1;
            u32 args[3]={0};
            for(u32 n=0;n<count;n++) {
                if(read_be32(vectors+n*8+4)!=4)return 1;
                const u8* data=ios_memory(cpu,read_be32(vectors+n*8),&available);
                if(!data || available<4)return 1;args[n]=read_be32(data);
            }
            if(operation==9)ios->result=wii_es_content_open(ios->fs,args[0]);
            if(operation==11)ios->result=wii_es_content_close(ios->fs,args[0]);
            if(operation==0x23)ios->result=wii_es_content_seek(ios->fs,args[0],args[1],args[2]);
            if(operation==10) {
                const u32 output=read_be32(vectors+8),size=read_be32(vectors+12);
                u8* data=size?ios_memory(cpu,output,&available):NULL;
                if(size && (!data || available<size))return 1;
                ios->result=read_to_guest(ios->fs,cpu,args[0],output,size,wii_es_content_read);
            }
            return 1;
        }
    }
    if(ios->command==7 && fd<24 && ios->descriptors[fd]==6 && ios->fs && read_be32(request+12)==0x1d) {
        ios->result=-1017;
        if(read_be32(request+16)!=1 || read_be32(request+20)!=1)return 1;
        const u8* vectors=ios_memory(cpu,read_be32(request+24),&available);
        if(!vectors || available<16 || read_be32(vectors+4)!=8 || read_be32(vectors+12)<29)return 1;
        const u8* title=ios_memory(cpu,read_be32(vectors),&available);
        if(!title || available<8)return 1;
        const u32 high=read_be32(title),low=read_be32(title+4),output=read_be32(vectors+8);
        if(!ios_memory(cpu,output,&available) || available<29)return 1;
        char path[40];const int size=snprintf(path,sizeof path,"/title/%08x/%08x/data",high,low);
        for(int n=0;n<size;n++)mem_write8_cia(cpu,output+(u32)n,(u8)path[n],cpu->pc);
        ios->result=0;return 1;
    }
    if(ios->command==7 && fd<24 && ios->descriptors[fd]==6 && ios->fs && read_be32(request+12)==0x20) {
        ios->result=-1017; /* ES_EINVAL */
        if(read_be32(request+16)!=0 || read_be32(request+20)!=1)return 1;
        const u8* vector=ios_memory(cpu,read_be32(request+24),&available);
        if(!vector || available<8 || read_be32(vector+4)!=8)return 1;
        const u32 output=read_be32(vector);
        if(!ios_memory(cpu,output,&available) || available<8)return 1;
        u64 title;
        if(!wii_fs_boot_title(ios->fs,&title))return 0;
        mem_write32_cia(cpu,output,(u32)(title>>32),cpu->pc);
        mem_write32_cia(cpu,output+4,(u32)title,cpu->pc);ios->result=0;return 1;
    }
    if(fd<24 && ios->fs && (ios->descriptors[fd]==4 || ios->descriptors[fd]==5)) {
        if(ios->command==7 && ios->descriptors[fd]==4 && read_be32(request+12)==0x0c) {
            ios->result=-101;
            if(read_be32(request+16)!=1 || read_be32(request+20)!=2)return 1;
            const u8* vectors=ios_memory(cpu,read_be32(request+24),&available);
            if(!vectors || available<24 || read_be32(vectors+4)!=64 || read_be32(vectors+12)!=4 || read_be32(vectors+20)!=4)return 1;
            const u32 input=read_be32(vectors),out_clusters=read_be32(vectors+8),out_inodes=read_be32(vectors+16);
            const u8* path=ios_memory(cpu,input,&available);if(!path || available<64)return 1;
            if(!ios_memory(cpu,out_clusters,&available) || available<4 || !ios_memory(cpu,out_inodes,&available) || available<4)return 1;
            u32 clusters,inodes;ios->result=wii_fs_directory_usage(ios->fs,path,&clusters,&inodes);
            if(!ios->result){mem_write32_cia(cpu,out_clusters,clusters,cpu->pc);mem_write32_cia(cpu,out_inodes,inodes,cpu->pc);}
            return 1;
        }
        if(ios->command==7 && ios->descriptors[fd]==4 && read_be32(request+12)==4) {
            ios->result=-101;
            const u32 count=read_be32(request+16);
            if(count<1 || count>2 || read_be32(request+20)!=count)return 1;
            const u8* vectors=ios_memory(cpu,read_be32(request+24),&available);
            if(!vectors || available<count*16 || read_be32(vectors+4)!=64)return 1;
            const u8* path=ios_memory(cpu,read_be32(vectors),&available);
            if(!path || available<64)return 1;
            const u32 output=read_be32(vectors+count*8+(count-1)*8);
            if(read_be32(vectors+count*8+(count-1)*8+4)!=4 ||
               !ios_memory(cpu,output,&available) || available<4)return 1;
            u32 maximum=0,names_address=0;u8* names=NULL;
            if(count==2) {
                if(read_be32(vectors+12)!=4)return 1;
                const u8* limit=ios_memory(cpu,read_be32(vectors+8),&available);
                if(!limit || available<4)return 1;maximum=read_be32(limit);
                if(maximum>0xffffffffu/13 || read_be32(vectors+20)!=13*maximum)return 1;
                names_address=read_be32(vectors+16);
                names=ios_memory(cpu,names_address,&available);
                if(!names || available<13*maximum)return 1;
            }
            u32 actual=0;ios->result=wii_fs_read_directory(ios->fs,path,names,maximum,&actual);
            if(!ios->result) {
                for(u32 n=0;names && n<13*actual;n++)mem_write8_cia(cpu,names_address+n,names[n],cpu->pc);
                mem_write32_cia(cpu,output,actual,cpu->pc);
            }
            return 1;
        }
        if(ios->command==6) {
            const u32 input=read_be32(request+16),ni=read_be32(request+20);
            const u32 output=read_be32(request+24),no=read_be32(request+28);
            u32 in_available=0,out_available=0;
            const u8* in=ni ? ios_memory(cpu,input,&in_available):NULL;
            u8* out=no ? ios_memory(cpu,output,&out_available):NULL;
            if((ni && (!in || in_available<ni)) || (no && (!out || out_available<no))) {ios->result=-101;return 1;}
            if(!wii_fs_ioctl(ios->fs,ios->descriptors[fd]==5 ? (s32)ios->fs_handles[fd]:-1,
                read_be32(request+12),in,ni,out,no,&ios->result))
                return unsupported_request(ios,-101,false,"FS ioctl");
            /* Publish ARM-originated writes through the CPU bus so executable
             * caches and reservations observe the same changes as PPC stores.
             * Implemented FS ioctls write at most74 bytes. */
            if(!ios->result)for(u32 n=0;n<no && n<74;n++)mem_write8_cia(cpu,output+n,out[n],cpu->pc);
            return 1;
        }
        if(ios->descriptors[fd]==5 && (ios->command==3 || ios->command==4)) {
            const u32 size=read_be32(request+16),address=read_be32(request+12);
            u8* data=ios_memory(cpu,address,&available);
            if(size && (!data || available<size)) {ios->result=-101;return 1;}
            ios->result=ios->command==3 ?
                read_to_guest(ios->fs,cpu,ios->fs_handles[fd],address,size,wii_fs_read):
                wii_fs_write(ios->fs,ios->fs_handles[fd],data,size);
            return 1;
        }
        if(ios->descriptors[fd]==5 && ios->command==5) {
            ios->result=wii_fs_seek(ios->fs,ios->fs_handles[fd],read_be32(request+12),read_be32(request+16));return 1;
        }
    }
    if(ios->command==2) {
        if(fd<24 && ios->descriptors[fd]>=15 && ios->descriptors[fd]<=17) {
            lock_requests();IpcRequests* q=find_requests(ios);if(q)wii_peripherals_close(q->peripherals,fd);unlock_requests();
        }
        if(fd<24 && ios->descriptors[fd]==11) {
            lock_requests();IpcRequests* q=find_requests(ios);
            if(q){if(ios->keyboard_messages[fd])q->keyboard_cancel[fd]=true;
                else{free(q->keyboards[fd]);q->keyboards[fd]=NULL;}}
            unlock_requests();
        }
        if(ios->event_waiting && fd==ios->event_fd)return false;
        if(ios->di_waiting && fd==ios->di_fd)return false;
        /* Closing a descriptor does not unregister its SD card event. The
         * original request completes on a transition or EVENT_UNREGISTER. */
        ios->result=-4;
        if(fd<24 && ios->descriptors[fd]) {
            if(ios->descriptors[fd]==9)wii_bluetooth_close(ios->bluetooth);
            if(ios->descriptors[fd]==12)wii_network_close_device(ios->network,fd);
            if(ios->descriptors[fd]==14) {
                ios->result=wii_network_wireless_close(ios->network,fd);
                if(!ios->result)ios->descriptors[fd]=0;
                return true;
            }
            ios->result=ios->descriptors[fd]==5 ? wii_fs_close(ios->fs,ios->fs_handles[fd]):0;
            if(!ios->result)ios->descriptors[fd]=0;
        }
        return true;
    }
    if(ios->command==6 && fd<24 && ios->descriptors[fd]==2 && read_be32(request+12)==0x1000) {
        if(ios->event_waiting) {ios->result=-2;return 1;}
        const u32 output=read_be32(request+24),size=read_be32(request+28);
        if(size<4 || !ios_memory(cpu,output,&available) || available<4) {ios->result=-4;return 1;}
        ios->event_message=ios->message;ios->event_output=output;ios->event_fd=fd;
        ios->event_waiting=true;
        return 2; /* accepted asynchronous hook, no reply until a real event */
    }
    /* ISFS has its own invalid-operation result; generic IPC devices use
     * IPC_EINVAL. Do not acknowledge an unimplemented operation as success. */
    return unsupported_request(ios,fd<24 && (ios->descriptors[fd]==4 || ios->descriptors[fd]==5)?-101:-4,
                               false,"command or ioctl");
}
static void reply(WiiIosNative* ios,WiiIpc* ipc,CPUState* cpu,u32 message,u32 command,s32 result) {
    if(getenv("WIILLR_IOS_TRACE"))fprintf(stderr,"IOS reply message=%08x command=%u result=%d\n",message,command,result);
    mem_write32_cia(cpu,message+4,(u32)result,cpu->pc);
    mem_write32_cia(cpu,message+8,command,cpu->pc);
    mem_write32_cia(cpu,message,8,cpu->pc);
    wii_ipc_write(ipc,8,message,cpu->cycles);wii_ipc_write(ipc,12,1,cpu->cycles);
    ++ios->operations;
}
bool wii_ios_native_stm_event(WiiIosNative* ios,CPUState* cpu,u32 event) {
    if(!ios->event_waiting || ios->event_ready || !event || (event&~0x20800u))return false;
    mem_write32_cia(cpu,ios->event_output,event,cpu->pc);
    ios->event_ready=true;
    return true;
}
typedef struct {WiiIosNative* ios;int status;} IosExecution;
static void execute_request(CPUState* cpu,void* user) {
    IosExecution* request=user;request->status=execute(request->ios,cpu);
}
static bool tick_device(WiiIosNative* ios,WiiIpc* ipc,CPUState* cpu) {
    if(ios->launch_pending)return true;
    /* Receive the PPC's reply-retirement notification independently of the
     * request/reply phase. Preserve outgoing Y bits, receive masks and X1. */
    if(ipc->x&2) {
        const u32 control=2u|(ipc->y&1u)|((ipc->y&2u)<<2)|(ipc->ix<<4);
        wii_ipc_write(ipc,12,control,cpu->cycles);
    }
    if(ios->kd_utc_set && ios->kd_utc_cycles==UINT64_MAX)ios->kd_utc_cycles=cpu->cycles;
    /* Clearing a Y bit can precede the handler's IRQFLAG acknowledgment.
     * Reusing the mailbox during that interval can lose the next ACK. */
    if(!wii_ipc_ready(ipc))return true;
    /* Successful IOS reload sends another ACK after the request ACK has
     * retired. It does not overwrite the PPC command with a reply. */
    if(ios->phase==3) {
        if(cpu->cycles>=ios->ready_at) {
            wii_ipc_write(ipc,12,8,cpu->cycles);
            ios->phase=0;
        }
        return true;
    }
    if(!ios->phase) {
        IpcRequest request;const unsigned queued=take_request(ios,cpu->cycles,&request);
        if(queued==2){ios->message=request.message;ios->ready_at=request.ready_at;ios->phase=1;}
        else if(!queued && (ipc->x&1)) {
            /* Direct service fixtures may supply the raw register interface.
             * Machine submissions use the captured queue above. */
            ios->message=ipc->ppc_message;ios->ready_at=cpu->cycles+6000;ios->phase=1;
        }
    }
    if(ios->phase==1 && cpu->cycles>=ios->ready_at) {
        IosExecution request={ios,0};
        if(!wii_host_execute(cpu,execute_request,&request)) {
            fprintf(stderr,"native IOS request rejected after a device bus error message=%08x\n",ios->message);
            ios->result=-4;request.status=1;
        }
        const int status=request.status;
        if(status && status!=IOS_DEFERRED)report_es_refusal(ios,cpu);
        if(!status)return false;
        /* A busy serialized device retains this request. Its older async
         * completion below must remain deliverable before we retry it. */
        if(status!=IOS_DEFERRED) {
            wii_ipc_write(ipc,12,12,cpu->cycles);
            ios->ready_at=cpu->cycles+6000;
            ios->phase=status==IOS_RELOAD_ACK?3:(status>=2?0:2);
            return true;
        }
    }
    if(ios->bluetooth && !ipc->y) {
        u32 message;s32 result;bool ready;
        if(!wii_bluetooth_poll(ios->bluetooth,&message,&result,&ready))return false;
        if(ready){reply(ios,ipc,cpu,message,7,result);return true;}
    }
    if(ios->network && !ipc->y) {
        u32 message,command;s32 result;
        if(wii_network_poll(ios->network,cpu,&message,&command,&result)){reply(ios,ipc,cpu,message,command,result);return true;}
    }
    if(!ipc->y) {
        u32 message,command;s32 result;lock_requests();IpcRequests* q=find_requests(ios);
        const bool ready=q && wii_peripherals_poll(q->peripherals,cpu,&message,&command,&result);unlock_requests();
        if(ready){reply(ios,ipc,cpu,message,command,result);return true;}
    }
    if(!ipc->y)for(u32 fd=0;fd<24;fd++)if(ios->keyboard_messages[fd]) {
        u8 event[16];bool ready=false,cancelled=false;
        lock_requests();IpcRequests* q=find_requests(ios);
        const int state=q?keyboard_flush(q):1;
        if(state<0){unlock_requests();return false;}
        if(q && q->keyboard_cancel[fd]) {cancelled=ready=true;q->keyboard_cancel[fd]=false;free(q->keyboards[fd]);q->keyboards[fd]=NULL;}
        else if(q && q->keyboards[fd]) {
            ready=wii_keyboard_pop(q->keyboards[fd],event);
            if(ready && keyboard_flush(q)<0){unlock_requests();return false;}
        }
        unlock_requests();
        if(ready) {
            const u32 message=ios->keyboard_messages[fd];u32 available;
            const u8* request=ios_memory(cpu,message,&available);
            if(!request || available<32)return false;
            const u32 output=read_be32(request+24),size=read_be32(request+28);
            s32 result=cancelled?-4:0;
            if(!cancelled) {
                if(size<16 || !ios_memory(cpu,output,&available) || available<size)result=-4;
                else for(unsigned n=0;n<16;n++)mem_write8_cia(cpu,output+n,event[n],cpu->pc);
            }
            ios->keyboard_messages[fd]=0;reply(ios,ipc,cpu,message,6,result);return true;
        }
    }
    if(ios->di_waiting && ios->di_wait_kind==2 && !(ios->di->dicvr&GCN_DI_CVR_CVR) && !ipc->y) {
        reply(ios,ipc,cpu,ios->di_message,6,4);ios->di_waiting=false;return true;
    }
    if(ios->di_waiting && ios->di_wait_kind==1 && !ios->di->cmd_pending && !ipc->y) {
        const u32 status=gcn_di_read(ios->di,cpu,GCN_DI_BASE+GCN_DI_SR,4);
        if(!(status&(GCN_DI_SR_TCINT|GCN_DI_SR_DEINT)))return false;
        const s32 result=(status&GCN_DI_SR_DEINT)?2:1;
        if(result==1 && ios->di_immediate)mem_write32_cia(cpu,ios->di_output,
            gcn_di_read(ios->di,cpu,GCN_DI_BASE+GCN_DI_IMMBUF,4),cpu->pc);
        di_registers(ios,cpu);reply(ios,ipc,cpu,ios->di_message,6,result);ios->di_waiting=false;
        return true;
    }
    if(ios->event_ready && !ipc->y) {
        reply(ios,ipc,cpu,ios->event_message,6,0);
        ios->event_ready=ios->event_waiting=false;
        return true;
    }
    if(ios->sd_event_cancelled && !ipc->y) {
        reply(ios,ipc,cpu,ios->sd_event_message,6,0x0c210000); /* EVENT_INVALID */
        ios->sd_event_message=0;ios->sd_event_cancelled=false;
        return true;
    }
    if(ios->sd_event_message && !ipc->y) {
        lock_requests();const IpcRequests* q=find_requests(ios);
        const u32 event=q?q->sd_event_kind:0;const bool present=wii_peripherals_sd_present(q?q->peripherals:NULL);
        unlock_requests();if(event && present==(event==1)) {
            reply(ios,ipc,cpu,ios->sd_event_message,6,(s32)event);ios->sd_event_message=0;return true;
        }
    }
    if(ios->phase!=2 || cpu->cycles<ios->ready_at || ipc->y)return true;
    reply(ios,ipc,cpu,ios->message,ios->command,ios->result);ios->phase=0;
    return true;
}
typedef struct {WiiIosNative* ios;WiiIpc* ipc;bool ok;} IosTick;
static void tick_host(CPUState* cpu,void* user) {
    IosTick* request=user;request->ok=tick_device(request->ios,request->ipc,cpu);
}
bool wii_ios_native_tick(WiiIosNative* ios,WiiIpc* ipc,CPUState* cpu) {
#if GCN_COST_RING_ENABLED
    gcn_cost_renderer_scope_invalidate(GCN_COST_RENDERER_IOS);
#endif
    IosTick request={ios,ipc,false};
    const bool bus_ok=wii_host_execute(cpu,tick_host,&request);
    if(!bus_ok)fprintf(stderr,"native IOS device bus error while servicing a reply\n");
    return bus_ok && request.ok;
}

#include "state.h"
bool wii_state_queue(WiiIosNative* ios,WiiStateQueue* state,bool load) {
    lock_requests();
    IpcRequests* q=keyboard_requests(ios);
    bool ok=q && state->count<=64;
    if(ok && load) {
        q->head=0;q->count=state->count;q->sd_event_kind=state->sd_event;
        for(unsigned i=0;i<q->count;++i)q->values[i]=(IpcRequest){state->messages[i],state->ready[i]};
    } else if(ok) {
        state->count=q->count;state->sd_event=q->sd_event_kind;
        for(unsigned i=0;i<q->count;++i) {
            IpcRequest r=q->values[(q->head+i)%64];state->messages[i]=r.message;state->ready[i]=r.ready_at;
        }
    }
    unlock_requests();return ok;
}
WiiBluetooth* wii_state_remote(WiiIosNative* ios,CPUState* cpu) {
    const WiiBluetoothStore store={ios->fs,wii_fs_bt_read,wii_fs_bt_write};
    return wii_bluetooth_create(cpu,ios->gpio_out,ios->fs?&store:NULL);
}
