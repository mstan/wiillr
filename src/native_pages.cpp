// SPDX-License-Identifier: GPL-3.0-or-later
// Attribute only turns chosen by the existing cost sampler. Page time
// includes demanded services. It overlaps the ordinary execution bucket.
extern "C" {
#include "wiillr/machine.h"
#include "gcnllr/native_share.h"
#include "wiillr/native.h"
}
#include <algorithm>
#include <chrono>
#include <vector>
#include <sstream>
namespace {
using Clock=std::chrono::steady_clock;
struct Page {
    u64 entries{},ns{},cycles{},reads{},writes{},instructions{};
};
Page pages[GC_MAIN_RAM_SIZE/4096u];
Page* current;
// Aggregate by entry and link register, bounded even on indirect dispatch.
struct Entry {
    u32 pc{},lr{};
    u64 calls{},cycles{},ns{};
};
constexpr size_t capacity=65536;
Entry entries[capacity];
Entry* active_entry;
u64 collisions;
Entry* lookup(u32 pc,u32 lr) {
    const u32 bucket=((pc>>2)*2654435761u ^ (lr>>2)*2246822519u)>>16;
    for(unsigned i=0;i<8;i++) {
        auto& e=entries[(bucket+i)%capacity];
        if(!e.pc || (e.pc==pc && e.lr==lr)) {e.pc=pc;e.lr=lr;return &e;}
    }
    ++collisions;
    return nullptr;
}
Clock::time_point start;
u64 cycles,reads,writes,instructions;
}
extern "C" void wii_native_page_boundary(const CPUState* cpu,bool enter) {
    if(!cpu) {current=nullptr;return;}
    const auto now=Clock::now();
    const auto* m=static_cast<const WiiMachine*>(cpu->external_user_data);
    if(current && m && cpu->cycles>=cycles) {
        current->entries++;
        if(active_entry) {
            ++active_entry->calls;
            active_entry->cycles+=cpu->cycles-cycles;
            active_entry->ns+=std::chrono::duration_cast<std::chrono::nanoseconds>(now-start).count();
        }
        current->ns+=std::chrono::duration_cast<std::chrono::nanoseconds>(now-start).count();
        current->cycles+=cpu->cycles-cycles;
        current->reads+=m->mmio_reads-reads;current->writes+=m->mmio_writes-writes;
        current->instructions+=gcn_native_retired_instructions-instructions;
    }
    const u32 pc=cpu->pc&0x1fffffffu;
    current=enter && m && pc<GC_MAIN_RAM_SIZE?&pages[pc>>12]:nullptr;
    if(current) {
        active_entry=lookup(cpu->pc,cpu->lr);
        start=now;cycles=cpu->cycles;reads=m->mmio_reads;writes=m->mmio_writes;
        instructions=gcn_native_retired_instructions;
    }
}
std::string wii_native_page_cost() {
    std::ostringstream out;
    out<<R"({"ok":true,"columns":["page","samples","ns","cycles","reads","writes","instructions"],"rows":[)";
    bool comma=false;
    for(u32 index=0;index<GC_MAIN_RAM_SIZE/4096u;index++) {
        const auto& p=pages[index];if(!p.entries)continue;
        if(comma)out<<',';
        out<<'['<<(index<<12)<<','<<p.entries<<','<<p.ns<<','<<p.cycles<<','<<p.reads<<','<<p.writes<<','<<p.instructions<<']';
        comma=true;
    }
    std::vector<Entry> top;
    for(auto& e:entries)if(e.pc){top.push_back(e);e={};}
    std::sort(top.begin(),top.end(),[](auto& a,auto& b){return a.ns>b.ns;});
    out<<R"(],"missed":)"<<collisions<<R"(,"top":[)";
    collisions=0;
    for(size_t i=0;i<top.size() && i<128;i++) {
        const auto& e=top[i];
        if(i)out<<',';
        out<<'['<<e.pc<<','<<e.lr<<','<<e.calls<<','<<e.cycles<<','<<e.ns<<']';
    }
    return out.str()+"]}";
}
