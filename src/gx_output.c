/* SPDX-License-Identifier: GPL-3.0-or-later
 * Immutable GPU output with owner-thread observation. The row/token manager
 * is shared with gcnllr. Like its Windows memory watch, a vectored fault
 * handler covers raw compiled pointers without adding a check to every load.
 * No callback or GPU thread may publish guest RAM in the background. */
#include <wiillr/gx_output.h>
#include <gcnllr/resident_memory.h>
#include <cpu/native_code.h>
#include <memory/reservation.h>
#include <memory/write_epoch.h>
#include <stdio.h>
#include <stdlib.h>
#include <errno.h>
#include <string.h>

static int physical_complete(const GcWiiNativeFrameApi* frame) {
    return frame && frame->abi==GC_WII_NATIVE_FRAME_ABI && frame->complete && frame->complete(0,0);
}

#if defined(_WIN32) && defined(_WIN64) && WIILLR_NATIVE_OUTPUT
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#if GCN_COST_RING_ENABLED || WIILLR_DEVELOPMENT
typedef struct {
    const void* instruction;
    GcnResidentRows rows;
    u32 offset,pc;
    unsigned kind,writing;
    u64 count,field;
} OutputDemand;
#endif
typedef struct {
    WiiGx* gx;
    GcnResidentMemory* memory;
    u8* pages;
    u8* armed; /* 0 writable, 1 pending GPU copy, 2 observed source */
    u64* watched;
    u64 serial,source_writes;
    CPUState* cpu;
    u8* ram;
    u32 ram_size,bank2_size;
    u8* bank2;
    const u8 *read1,*read2;
    u8 *writer1,*writer2;
    u64 disjoint_reads,disjoint_stores;
    const GcWiiNativeOutputApi* completion;
    u32 page_size,page_count;
    DWORD thread;
    void* handler;
    u64 materializing;
    bool failed;
    u64 faults,eager_copies,resident_presents;
#if GCN_COST_RING_ENABLED || WIILLR_DEVELOPMENT
    u64 page_aligned,shared_edges;
    u64 demands[3][2]; /* outside rows, other rows, scanout shape. Read and write */
    OutputDemand sites[32];
    unsigned site_count;
    u64 unclassified;
#endif
} Output;
static Output* active;
u8 dr_native_read_pages[1u<<17];
static bool completion_owner(const Output* o,const WiiGx* g) {
    /* Foreign threads must neither publish nor poison owner-thread state. */
    return o && o==active && GetCurrentThreadId()==o->thread && o->gx==g &&
        !o->failed && !o->materializing && g->cpu==o->cpu &&
        g->cpu->ram==o->ram && g->cpu->ram_size==o->ram_size &&
        (!o->bank2 || (g->cpu->mem2==o->bank2 && g->cpu->mem2_size==o->bank2_size));
}
bool wii_gx_output_bind_completion(WiiGx* g,const GcWiiNativeOutputApi* api) {
    Output* o=g?g->output:NULL;
    if(!completion_owner(o,g) || (api && (api->abi!=GC_WII_NATIVE_OUTPUT_ABI || !api->submit)))return false;
    o->completion=api;return true;
}
int wii_gx_output_complete(WiiGx* g,const GcWiiNativeFrameApi* frame) {
    if(!g)return 0;
    Output* o=g->output;
    if(!o)return physical_complete(frame);
    if(!completion_owner(o,g))return 0;
    if(!o->completion)return physical_complete(frame);
    const int submitted=o->completion->submit();
    if(!submitted)o->failed=true;
    return submitted;
}
u32 wii_gx_output_allocation_alignment(const WiiGx* g) {
    const Output* o=g?g->output:NULL;
    return o?o->page_size:32;
}
/* Only the row manager sees contiguous offsets. GPU tokens, aliases,
 * invalidation, and reservations keep the real physical address. */
static bool offset_for(const Output* o,u32 at,u32 size,u32* offset) {
    if(at<o->ram_size && size<=o->ram_size-at){*offset=at;return true;}
    const u32 local=at-0x10000000u;
    if(local>=o->bank2_size || size>o->bank2_size-local)return false;
    *offset=o->ram_size+local;return true;
}
u8* dr_native_read_span(u8* primary,u32 physical,unsigned size) {
    Output* o=active;
    u32 offset;
    if(!o || o->failed || o->materializing || GetCurrentThreadId()!=o->thread ||
       !offset_for(o,physical,size,&offset))return primary;
    const bool second=offset>=o->ram_size;
    const u32 local=second?offset-o->ram_size:offset;
    const u8* alias=second?o->read2:o->read1;
    if(!alias || primary!=(second?o->bank2:o->ram)+local ||
       gcn_resident_memory_owned_range(o->memory,offset,size))return primary;
    ++o->disjoint_reads;
    return (u8*)(alias+local);
}
/* A mixed window is writable. Do not expose the read-only view to it.
 * The caller has already admitted a direct, single-page store. Only the
 * live owner can prove that every byte misses every retained row. */
u8* dr_native_store_span(u8* primary,u32 physical,unsigned size) {
    Output* o=active;
    u32 offset;
    if(!o || GetCurrentThreadId()!=o->thread || o->failed || o->materializing ||
       !size || size>4096 || (physical&4095u)>4096u-size ||
       !offset_for(o,physical,size,&offset) || o->armed[offset/o->page_size]!=1)return primary;
    const bool second=offset>=o->ram_size;
    const u32 local=second?offset-o->ram_size:offset;
    u8* alias=second?o->writer2:o->writer1;
    if(!alias || primary!=(second?o->bank2:o->ram)+local ||
       gcn_resident_memory_owned_range(o->memory,offset,size))return primary;
    ++o->disjoint_stores;
    return alias+local;
}
static bool dedicated_bank(u8* ptr,u32 size,u32 page) {
    MEMORY_BASIC_INFORMATION info;
    return ptr && size && !((uintptr_t)ptr%page) && !(size%page) &&
        VirtualQuery(ptr,&info,sizeof info) && info.AllocationBase==ptr &&
        info.RegionSize>=size && info.State==MEM_COMMIT && info.Protect==PAGE_READWRITE;
}
static bool protect_range(Output* o,u32 first,u32 limit,bool enable) {
    const u32 split=o->ram_size/o->page_size;
    for(u32 page=first;page<limit;) {
        const bool arm=enable && o->pages[page];
        if(arm==o->armed[page]){++page;continue;}
        const u32 begin=page++;
        while(page<limit && page!=split && arm==(enable && o->pages[page]) &&
              arm!=o->armed[page])++page;
        u8* base=begin<split?o->ram+(size_t)begin*o->page_size:
            o->bank2+(size_t)(begin-split)*o->page_size;
        DWORD before;
        if(!VirtualProtect(base,(size_t)(page-begin)*o->page_size,
                           arm?PAGE_NOACCESS:PAGE_READWRITE,&before))return false;
        memset(o->armed+begin,arm,page-begin);
        if(o->page_size==4096 && (begin<split?o->read1:o->read2)) {
            const u32 index=begin<split?begin:(0x10000000u>>12)+(begin-split);
            memset(dr_native_read_pages+index,arm,page-begin);
        }
    }
    return true;
}
/* A read-only page retains its version until the first raw store or GPU
 * ownership change. A new watch always gets a newer version than any other
 * page, so the maximum identifies the complete span for a fixed range. */
int wii_gx_output_epoch(void* user,u32 address,u32 size,u64* epoch) {
    WiiGx* g=user;
    Output* o=g?g->output:NULL;
    u32 offset;
    if(!epoch || !completion_owner(o,g) || !o->watched || size<4*o->page_size ||
       !offset_for(o,address&0x1fffffffu,size,&offset))return 0;
    const u32 first=offset/o->page_size,limit=1+(offset+size-1)/o->page_size;
    u64 newest=0;
    for(u32 p=first;p<limit;) {
        /* Overlapping padding must not reveal an unmaterialized GPU copy. */
        if(o->pages[p] || o->armed[p]==1)return 0;
        if(o->armed[p]==2) {
            if(o->watched[p]>newest)newest=o->watched[p];
            ++p;continue;
        }
        if(o->serial==UINT64_MAX)return 0;
        const u32 begin=p++;
        while(p<limit && !o->armed[p] && !o->pages[p])++p;
        const u32 at=begin*o->page_size;
        u8* ptr=at<o->ram_size?o->ram+at:o->bank2+(at-o->ram_size);
        DWORD old;
        if(!VirtualProtect(ptr,(size_t)(p-begin)*o->page_size,PAGE_READONLY,&old))return 0;
        newest=++o->serial;
        for(u32 i=begin;i<p;++i) {o->armed[i]=2;o->watched[i]=newest;}
    }
    *epoch=newest;return 1;
}
static bool protect_rows(Output* o,const GcnResidentRows* rows,bool enable) {
    const u64 end=(u64)rows->offset+(u64)(rows->rows-1)*rows->stride+rows->row_bytes;
    return protect_range(o,rows->offset/o->page_size,(u32)((end+o->page_size-1)/o->page_size),enable);
}
static bool materialize(void* user,const GcnResidentCopy* copy) {
    Output* o=user;
    if(o->materializing || GetCurrentThreadId()!=o->thread)return false;
    // The materializer only writes its real retained bytes. Its callback must
    // bypass access guards; no guest access occurs until protection is restored.
    if(!protect_rows(o,&copy->destination,false))return false;
    o->materializing=copy->token;
    const bool ok=o->gx->api->materialize_copy(copy->token)!=0;
    o->materializing=0;
    if(!ok) {o->failed=true;(void)protect_rows(o,&copy->destination,true);}
    return ok;
}
static void release(void* user,const GcnResidentCopy* copy) {
    Output* o=user;o->gx->api->release_copy(copy->token);
    if(!protect_rows(o,&copy->destination,true))o->failed=true;
}
#if GCN_COST_RING_ENABLED || WIILLR_DEVELOPMENT
/* Record only raw data in the handler. Resolve host module names after
 * disarming the guards. Guest PC is the latest published dispatch state. */
static void note_demand(Output* o,const EXCEPTION_RECORD* fault,u32 offset) {
    GcnResidentCopy owner={0};
    const unsigned kind=!gcn_resident_memory_find(o->memory,offset,&owner)?0:
        (owner.destination.row_bytes==o->gx->scanout_width*2 && owner.destination.rows==o->gx->scanout_height?2:1);
    const unsigned writing=(unsigned)fault->ExceptionInformation[0];
    ++o->demands[kind][writing];
    if(!kind) {
        /* For an unrelated byte sharing the page, report the first
         * protected producer whose rows this page would retire. */
        u32 at,size;
        for(u32 i=0;gcn_resident_memory_copy_at(o->memory,i,&owner);++i)
            if(gcn_resident_memory_next_span(o->memory,owner.token,offset/o->page_size*o->page_size,
                                             o->page_size,&at,&size))break;
    }
    const GcnResidentRows rows=owner.destination;
    unsigned i=0;
    for(;i<o->site_count;++i) {
        const OutputDemand* d=o->sites+i;
        if(d->instruction==fault->ExceptionAddress && d->kind==kind && d->writing==writing &&
           d->rows.rows==rows.rows && d->rows.row_bytes==rows.row_bytes && d->rows.stride==rows.stride)break;
    }
    if(i==sizeof o->sites/sizeof o->sites[0]){++o->unclassified;return;}
    if(i==o->site_count)++o->site_count;
    OutputDemand* d=o->sites+i;
    *d=(OutputDemand){fault->ExceptionAddress,rows,offset,o->cpu->pc,kind,writing,d->count+1,
                      o->gx->machine?o->gx->machine->fields:0};
}
static void report_demands(const Output* o) {
    for(unsigned i=0;i<o->site_count;++i) {
        const OutputDemand* d=o->sites+i;
        MEMORY_BASIC_INFORMATION info;
        char path[MAX_PATH]={0};
        const char* name="unknown";
        uintptr_t rva=0;
        if(VirtualQuery(d->instruction,&info,sizeof info) && info.Type==MEM_IMAGE) {
            rva=(uintptr_t)d->instruction-(uintptr_t)info.AllocationBase;
            if(GetModuleFileNameA((HMODULE)info.AllocationBase,path,sizeof path)<sizeof path && *path) {
                const char* slash=strrchr(path,'\\');
                name=slash?slash+1:path;
            }
        }
        fprintf(stderr,"[native-output-site] count=%llu last_field=%llu host=%s+%llx pc=%08x access=%c "
                       "kind=%u offset=%08x owner=%08x/%u/%u/%u\n",
            (unsigned long long)d->count,(unsigned long long)d->field,name,(unsigned long long)rva,d->pc,
            d->writing?'W':'R',d->kind,d->offset,d->rows.offset,d->rows.row_bytes,d->rows.rows,d->rows.stride);
    }
    if(o->unclassified)fprintf(stderr,"[native-output-site] other=%llu\n",(unsigned long long)o->unclassified);
}
#endif
static LONG CALLBACK observe(EXCEPTION_POINTERS* exception) {
    Output* o=active;const EXCEPTION_RECORD* r=exception->ExceptionRecord;
    if(!o || o->failed || o->materializing || GetCurrentThreadId()!=o->thread ||
       r->ExceptionCode!=EXCEPTION_ACCESS_VIOLATION || r->NumberParameters<2 ||
       (r->ExceptionInformation[0]!=0 && r->ExceptionInformation[0]!=1))return EXCEPTION_CONTINUE_SEARCH;
    const uintptr_t address=(uintptr_t)r->ExceptionInformation[1],base=(uintptr_t)o->gx->cpu->ram;
    u32 offset;
    if(address-base<o->ram_size)offset=(u32)(address-base);
    else if(address-(uintptr_t)o->bank2<o->bank2_size)
        offset=o->ram_size+(u32)(address-(uintptr_t)o->bank2);
    else return EXCEPTION_CONTINUE_SEARCH;
    const u32 page=offset/o->page_size;
    if(!o->armed[page])return EXCEPTION_CONTINUE_SEARCH;
    const DWORD error=GetLastError();const int saved_errno=errno;
    if(o->armed[page]==2) {
        if(r->ExceptionInformation[0]!=1 || !protect_range(o,page,page+1,false)) {
            errno=saved_errno;SetLastError(error);return EXCEPTION_CONTINUE_SEARCH;
        }
        ++o->source_writes;
        errno=saved_errno;SetLastError(error);return EXCEPTION_CONTINUE_EXECUTION;
    }
    ++o->faults;
#if GCN_COST_RING_ENABLED || WIILLR_DEVELOPMENT
    note_demand(o,r,offset);
#endif
    // Page-sharing padding also needs its page made readable. The manager
    // materializes every owned record touching this actual faulted page.
    const bool ok=gcn_resident_memory_prepare_read(o->memory,page*o->page_size,o->page_size);
    if(!ok || o->failed || o->armed[page]) {o->failed=true;errno=saved_errno;SetLastError(error);return EXCEPTION_CONTINUE_SEARCH;}
    errno=saved_errno;SetLastError(error);return EXCEPTION_CONTINUE_EXECUTION;
}
bool wii_gx_output_open(WiiGx* g) {
    SYSTEM_INFO system;GetSystemInfo(&system);const u32 page=system.dwPageSize;
    if(active || !g || !g->api || !g->api->materialize_copy || !g->api->release_copy || !g->api->present_copy ||
       !page || (uintptr_t)g->cpu->ram%page || g->cpu->ram_size%page)return false;
    MEMORY_BASIC_INFORMATION info;
    for(u32 at=0;at<g->cpu->ram_size;at+=page)
        if(!VirtualQuery(g->cpu->ram+at,&info,sizeof info) || info.State!=MEM_COMMIT ||
           info.Protect!=PAGE_READWRITE)return false;
    Output* o=calloc(1,sizeof *o);if(!o)return false;
    o->gx=g;o->cpu=g->cpu;o->ram=g->cpu->ram;o->ram_size=g->cpu->ram_size;
    if(dedicated_bank(g->cpu->mem2,g->cpu->mem2_size,page)) {
        o->bank2=g->cpu->mem2;o->bank2_size=g->cpu->mem2_size;
    }
    o->page_size=page;o->page_count=(o->ram_size+o->bank2_size)/page;o->thread=GetCurrentThreadId();
#if WIILLR_RAM_ALIAS
    o->read1=gcn_mem1_read_alias(o->ram);
    o->read2=gcn_mem1_read_alias(o->bank2);
#if WIILLR_RAM_STORE_ALIAS
    o->writer1=gcn_mem1_store_alias(o->ram);
    o->writer2=gcn_mem1_store_alias(o->bank2);
#endif
#endif
    o->pages=calloc(o->page_count,1);o->armed=calloc(o->page_count,1);
    if(o->pages && o->armed) {
        const GcnResidentMemoryConfig c={o->ram_size+o->bank2_size,page,32,o->pages,o->page_count,materialize,release,o};
        o->memory=gcn_resident_memory_create_gpu(&c);
    }
    if(o->memory)o->handler=AddVectoredExceptionHandler(1,observe);
    if(!o->handler) {if(o->memory)gcn_resident_memory_destroy(o->memory);free(o->pages);free(o->armed);free(o);return false;}
    o->watched=calloc(o->page_count,sizeof *o->watched);
    g->output=active=o;return true;
}
bool wii_gx_output_close(WiiGx* g) {
    Output* o=g->output;if(!o)return true;
    if(GetCurrentThreadId()!=o->thread || !gcn_resident_memory_flush(o->memory) || !protect_range(o,0,o->page_count,false) ||
       !gcn_resident_memory_destroy(o->memory))return false;
    o->memory=NULL;RemoveVectoredExceptionHandler(o->handler);active=NULL;g->output=NULL;
    memset(dr_native_read_pages,0,sizeof dr_native_read_pages);
#if GCN_COST_RING_ENABLED || WIILLR_DEVELOPMENT
    fprintf(stderr,"[native-output] disjoint_stores=%llu\n",(unsigned long long)o->disjoint_stores);
    fprintf(stderr,"[native-output] disjoint_reads=%llu\n",(unsigned long long)o->disjoint_reads);
#endif
    fprintf(stderr,"[native-output] faults=%llu resident_presents=%llu eager_bank_copies=%llu\n",
        (unsigned long long)o->faults,(unsigned long long)o->resident_presents,(unsigned long long)o->eager_copies);
#if GCN_COST_RING_ENABLED || WIILLR_DEVELOPMENT
    report_demands(o);
    fprintf(stderr,"[native-output-layout] aligned=%llu shared=%llu\n",
        (unsigned long long)o->page_aligned,(unsigned long long)o->shared_edges);
    fprintf(stderr,"[native-output-demand] outside_rows=%llu/%llu other_rows=%llu/%llu scanout_shape=%llu/%llu\n",
        (unsigned long long)o->demands[0][0],(unsigned long long)o->demands[0][1],
        (unsigned long long)o->demands[1][0],(unsigned long long)o->demands[1][1],
        (unsigned long long)o->demands[2][0],(unsigned long long)o->demands[2][1]);
#endif
    fprintf(stderr,"[native-source] watches=%llu first_writes=%llu\n",
        (unsigned long long)o->serial,(unsigned long long)o->source_writes);
    free(o->watched);free(o->pages);free(o->armed);free(o);return true;
}
static void logical_write(WiiGx* g,const GcnllrNativeGxCopy* c) {
    const bool dense=c->stride==c->row_bytes;
    const u32 rows=dense?1:c->rows,bytes=dense?c->row_bytes*c->rows:c->row_bytes;
    for(u32 row=0;row<rows;row++) {
        const u32 at=c->address+row*c->stride;
        gcn_reservation_written(g->cpu,at,bytes);
        gcn_native_code_content_dirty(at,bytes);
    }
    ++g->copies;
}
int wii_gx_output_own(void* user,const GcnllrNativeGxCopy* c) {
    WiiGx* g=user;Output* o=g->output;
    if(!o || !c || o->failed || GetCurrentThreadId()!=o->thread)return 0;
    if(!c->rows || !c->row_bytes)return 0;
    const u64 span=(u64)(c->rows-1)*c->stride+c->row_bytes;
    u32 offset;
    if(span>UINT32_MAX)return 0;
    if(!offset_for(o,c->address,(u32)span,&offset)) {
        /* Never protect a partial/shared allocator page. */
        const u32 at=c->address-0x10000000u;
        if(o->bank2 || at>=g->cpu->mem2_size || span>g->cpu->mem2_size-at)return 0;
        if(!g->api->materialize_copy(c->token))return 0;
        g->api->release_copy(c->token);++o->eager_copies;logical_write(g,c);return 1;
    }
#if GCN_COST_RING_ENABLED || WIILLR_DEVELOPMENT
    if(offset%o->page_size)++o->shared_edges;else ++o->page_aligned;
#endif
    const GcnResidentRows rows={offset,c->row_bytes,c->rows,c->stride};
    const bool slice=!(c->flags&GCNLLR_NATIVE_GX_COPY_DISPLAY) &&
        (g->api->capabilities&GCNLLR_NATIVE_GX_SLICED_TEXTURE_COPIES);
    if(!(slice ? gcn_resident_memory_publish_slices(o->memory,c->token,&rows,NULL) :
                 gcn_resident_memory_publish(o->memory,c->token,&rows,NULL)) ||
       o->failed || !protect_rows(o,&rows,true))return 0;
    logical_write(g,c);return 1;
}
/* Renderer source reads always use the same coherent view, including
 * cached array pointers. Only the machine owner examines exact coverage.
 * CPU stores, write_copy and scanout retain the guarded primary mapping. */
const u8* wii_gx_output_reader(WiiGx* g,unsigned bank) {
    const Output* o=g->output;
    return o?(bank?o->read2:o->read1):NULL;
}
int wii_gx_output_observe(void* user,u32 address,u32 size) {
    WiiGx* g=user;Output* o=g->output;
    const u32 at=address&0x1fffffffu;
    if(!wii_gx_output_reader(g,at>=0x10000000u))
        return wii_gx_output_prepare(user,address,size);
    u32 offset;
    if(o->failed || GetCurrentThreadId()!=o->thread || !offset_for(o,at,size,&offset))return 0;
    if(!size || !gcn_resident_memory_owned_range(o->memory,offset,size))return 1;
    return gcn_resident_memory_prepare_read(o->memory,offset,size) && !o->failed;
}
int wii_gx_output_pending(void* user,u32 address,u32 size) {
    WiiGx* g=user;Output* o=g->output;const u32 at=address&0x1fffffff;
    u32 offset;
    return o && offset_for(o,at,size,&offset) && gcn_resident_memory_pending(o->memory,offset,size);
}
int wii_gx_output_prepare(void* user,u32 address,u32 size) {
    WiiGx* g=user;Output* o=g->output;const u32 at=address&0x1fffffff;
    if(!o || (!o->bank2 && at>=g->cpu->ram_size))return 1;
    u32 offset;
    if(o->failed || GetCurrentThreadId()!=o->thread || !offset_for(o,at,size,&offset))return 0;
    if(!size)return 1;
    /* VirtualProtect guards complete pages, including padding outside the
     * retained rows. Prepare those pages before a foreign GPU API accesses
     * them; a fault inside its device lock cannot safely reenter the GPU. */
    const u32 first=offset/o->page_size*o->page_size;
    const u32 end=(u32)(((u64)offset+size+o->page_size-1)/o->page_size*o->page_size);
    return gcn_resident_memory_prepare_read(o->memory,first,end-first) && !o->failed;
}
int wii_gx_output_present(WiiGx* g,u32 address,u32 width,u32 height,u32 stride) {
    Output* o=g->output;if(!o)return 0;const u32 at=address&0x1fffffff;GcnResidentCopy c;
    u32 offset;
    if(offset_for(o,at,1,&offset) && gcn_resident_memory_find(o->memory,offset,&c) && c.destination.offset==offset &&
       c.destination.row_bytes==width*2 && c.destination.rows==height && c.destination.stride==stride) {
        const int result=g->api->present_copy(c.token,width,height,stride);
        if(result>0)++o->resident_presents;
        if(result)return result;
    }
    return wii_gx_output_prepare(g,address,(height-1)*stride+width*2)?0:-1;
}
#else
u32 wii_gx_output_allocation_alignment(const WiiGx* g){(void)g;return 32;}
bool wii_gx_output_open(WiiGx* g){(void)g;return false;}
bool wii_gx_output_close(WiiGx* g){(void)g;return true;}
bool wii_gx_output_bind_completion(WiiGx* g,const GcWiiNativeOutputApi* api){(void)g;(void)api;return false;}
int wii_gx_output_complete(WiiGx* g,const GcWiiNativeFrameApi* frame){return g?physical_complete(frame):0;}
int wii_gx_output_own(void* g,const GcnllrNativeGxCopy* c){(void)g;(void)c;return 0;}
int wii_gx_output_epoch(void* g,u32 a,u32 n,u64* e){(void)g;(void)a;(void)n;(void)e;return 0;}
const u8* wii_gx_output_reader(WiiGx* g,unsigned bank){(void)g;(void)bank;return NULL;}
int wii_gx_output_observe(void* g,u32 a,u32 n){return wii_gx_output_prepare(g,a,n);}
int wii_gx_output_pending(void* g,u32 a,u32 n){(void)g;(void)a;(void)n;return 0;}
int wii_gx_output_prepare(void* g,u32 a,u32 n){(void)g;(void)a;(void)n;return 1;}
int wii_gx_output_present(WiiGx* g,u32 a,u32 w,u32 h,u32 s){(void)g;(void)a;(void)w;(void)h;(void)s;return 0;}
#endif

bool wii_gx_output_store(WiiGx* g,u32 address,u8* dest,const u8* bytes,u32 size) {
#if defined(_WIN32) && defined(_WIN64) && WIILLR_NATIVE_OUTPUT
    Output* o=g->output;
    if(o && o->materializing) {
        /* A later copy may own part of this immutable image. Never restore
         * the old bytes there, even if the new owner already retired. */
        u32 offset,first,length;
        if(!offset_for(o,address&0x1fffffffu,size,&offset))return false;
        const u32 limit=offset+size;
        u32 cursor=offset;
        while(cursor<limit && gcn_resident_memory_next_span(o->memory,o->materializing,
                                                           cursor,limit-cursor,&first,&length)) {
            memcpy(dest+(first-offset),bytes+(first-offset),length);
            cursor=first+length;
        }
        return true;
    }
#else
    (void)g;(void)address;
#endif
    memcpy(dest,bytes,size);
    return true;
}
