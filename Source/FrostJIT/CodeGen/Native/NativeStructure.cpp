#include "FrostJIT/CodeGen/Native/NativeStructure.hpp"
#include "System/Core/Emulator.hpp"
#include "System/Core/Signals.hpp"
#include "System/Core/DebugFlags.hpp"
#include <atomic>
#include <cstdio>
#include <cstring>
#include <mutex>
namespace arm64emu {
namespace {
// Shape census (BIFROST_STRUCT_SHAPES). The emitter already handles LD2-LD4/ST2-ST4 and LD1 single lanes
// natively, so what lands here says which shapes are still worth emitting. Off unless the switch is set.
std::atomic<uint64_t> g_shape_counts[4096];
std::atomic<uint64_t> g_shape_calls{0};
unsigned shape_key(const NativeStructureParams& p) {
    const unsigned sz = p.size==1 ? 0u : p.size==2 ? 1u : p.size==4 ? 2u : 3u;
    return unsigned(p.count) | unsigned(p.structure)<<3 | unsigned(p.single)<<6 | unsigned(p.replicate)<<7 |
           (p.lane ? 1u : 0u)<<8 | unsigned(p.q)<<9 | sz<<10;
}
void dump_shapes() {
    std::fprintf(stderr, "[struct-shapes] calls=%llu\n", (unsigned long long)g_shape_calls.load());
    for (unsigned k = 0; k < 4096; k++) {
        const uint64_t c = g_shape_counts[k].load();
        if (c) std::fprintf(stderr, "[struct-shapes] count=%u struct=%u single=%u replicate=%u lane=%u q=%u "
                                     "size=%u calls=%llu\n", k&7, (k>>3)&7, (k>>6)&1, (k>>7)&1, (k>>8)&1,
                                     (k>>9)&1, 1u<<((k>>10)&3), (unsigned long long)c);
    }
}
}
uint64_t native_structure(Emulator* emu, CPU* cpu, uint64_t bits) {
    const auto p=NativeStructureParams::unpack(bits);
    if (__builtin_expect(dbg().struct_shapes, 0)) {
        static std::once_flag once;
        std::call_once(once, [] { std::atexit(dump_shapes); });
        g_shape_counts[shape_key(p)].fetch_add(1, std::memory_order_relaxed);
        if (g_shape_calls.fetch_add(1, std::memory_order_relaxed) % 200000 == 199999) dump_shapes();
    }
    const uint64_t base=p.base==31?cpu->sp:cpu->regs[p.base];
    const unsigned bytes=p.q?16:8;
    const unsigned total=p.single?p.count*p.size:p.count*bytes;
    uint8_t memory[64]{}, regs[4][16]{};
    // Snapshot all aliased sources before committing any destination.
    for(unsigned i=0;i<p.count;i++) {
        unsigned r=(p.first+i)&31;
        std::memcpy(regs[i],&cpu->v[r].lo,8); std::memcpy(regs[i]+8,&cpu->v[r].hi,8);
    }
    try {
        emu->mem().check_access(base,total,p.load?Memory::GUEST_PROT_READ:Memory::GUEST_PROT_WRITE);
        if(p.load) emu->mem().read(base,memory,total);
        if(p.single) {
            for(unsigned i=0;i<p.count;i++) {
                if(p.replicate) {
                    std::memset(regs[i],0,16);
                    for(unsigned lane=0;lane<bytes/p.size;lane++)
                        std::memcpy(regs[i]+lane*p.size,memory+i*p.size,p.size);
                } else if(p.load) std::memcpy(regs[i]+p.lane*p.size,memory+i*p.size,p.size);
                else std::memcpy(memory+i*p.size,regs[i]+p.lane*p.size,p.size);
            }
        } else {
            for(unsigned i=0;i<p.count;i++) {
                for(unsigned lane=0;lane<bytes/p.size;lane++) {
                    unsigned offset=p.structure==1?i*bytes+lane*p.size:(lane*p.count+i)*p.size;
                    if(p.load) std::memcpy(regs[i]+lane*p.size,memory+offset,p.size);
                    else std::memcpy(memory+offset,regs[i]+lane*p.size,p.size);
                }
                if(p.load && !p.q) std::memset(regs[i]+8,0,8);
            }
        }
        if(p.load) for(unsigned i=0;i<p.count;i++) {
            unsigned r=(p.first+i)&31;
            std::memcpy(&cpu->v[r].lo,regs[i],8); std::memcpy(&cpu->v[r].hi,regs[i]+8,8);
        } else {
            Memory::note_interp_pc(cpu->pc);
            emu->mem().write(base,memory,total);
        }
        if(p.post) {
            // Read the writeback operand before changing an aliased base.
            uint64_t offset=p.offset_reg==31?total:cpu->regs[p.offset_reg];
            if(p.base==31) cpu->sp=base+offset; else cpu->regs[p.base]=base+offset;
        }
        cpu->pc+=4;
    } catch(UnmappedMemory& e) {
        force_signal(*emu,*cpu,emu->signals(),e.signo(),e.segv_code(),e.addr);
    }
    return cpu->pc;
}
}
