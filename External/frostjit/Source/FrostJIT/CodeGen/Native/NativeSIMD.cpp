#include "FrostJIT/CodeGen/Native/NativeSIMD.hpp"
#include "System/Core/CPU.hpp"
#include "Interpreter/FloatSIMD/FloatCommon.hpp"
#include "Interpreter/FloatSIMD/HalfFloat.hpp"
#include <cmath>
#include <cstring>
namespace arm64emu {
namespace {
struct Vec { uint8_t bytes[16]{}; };
Vec read(const CPU* cpu, unsigned reg) {
    Vec v; std::memcpy(v.bytes, &cpu->v[reg].lo, 8);
    std::memcpy(v.bytes+8, &cpu->v[reg].hi, 8); return v;
}
void write(CPU* cpu, unsigned reg, const Vec& v) {
    std::memcpy(&cpu->v[reg].lo, v.bytes, 8); std::memcpy(&cpu->v[reg].hi, v.bytes+8, 8);
}
uint64_t get(const Vec& v, unsigned lane, unsigned size) {
    // Lanes are at most 8 bytes; the cap tells the compiler so.
    uint64_t x=0; std::memcpy(&x, v.bytes+lane*size, size < 8 ? size : 8); return x;
}
void put(Vec& v, unsigned lane, unsigned size, uint64_t x) {
    std::memcpy(v.bytes+lane*size, &x, size < 8 ? size : 8);
}
int64_t signed_lane(uint64_t x, unsigned bits) {
    return bits == 64 ? static_cast<int64_t>(x) : static_cast<int64_t>(x << (64-bits)) >> (64-bits);
}
template<class T> T fp(const Vec& v, unsigned lane) {
    T x; std::memcpy(&x, v.bytes+lane*sizeof(T), sizeof(T)); return x;
}
template<class T> void put_fp(Vec& v, unsigned lane, T x) { std::memcpy(v.bytes+lane*sizeof(T), &x, sizeof(T)); }
// A lane as an exact integer.
__int128 exact(uint64_t x, unsigned bits, bool is_unsigned) {
    return is_unsigned ? static_cast<__int128>(x) : static_cast<__int128>(signed_lane(x, bits));
}
// SatQ to a `bits`-wide signed or unsigned lane; saturation sets FPSR.QC.
uint64_t saturate(CPU& cpu, __int128 v, unsigned bits, bool is_unsigned) {
    if (!is_unsigned) return static_cast<uint64_t>(arm_signed_sat_qc(cpu, v, bits));
    const __int128 max = (static_cast<__int128>(1) << bits) - 1;
    if (v >= 0 && v <= max) return static_cast<uint64_t>(v);
    cpu.fpsr |= 1u << 27;
    return v < 0 ? 0 : static_cast<uint64_t>(max);
}
template<NativeSimdKind> constexpr bool kind_without_body = false;
template<NativeSimdKind K> void run(CPU* cpu, uint32_t w) {
    unsigned rd=w&31, rn=(w>>5)&31, rm=(w>>16)&31;
    bool q=(w>>30)&1, u=(w>>29)&1;
    unsigned size=1u<<((w>>22)&3), bytes=q?16:8;
    Vec n=read(cpu,rn), m=read(cpu,rm), d=read(cpu,rd), out;
    if constexpr (K==NativeSimdKind::Select) {
        unsigned which=(w>>22)&3;
        for(unsigned i=0;i<bytes;i++) {
            if(which==1) out.bytes[i]=(n.bytes[i]&d.bytes[i])|(m.bytes[i]&~d.bytes[i]);
            else if(which==2) out.bytes[i]=(n.bytes[i]&m.bytes[i])|(d.bytes[i]&~m.bytes[i]);
            else out.bytes[i]=(n.bytes[i]&~m.bytes[i])|(d.bytes[i]&m.bytes[i]);
        }
    } else if constexpr(K==NativeSimdKind::Dup || K==NativeSimdKind::Insert) {
        unsigned imm=(w>>16)&31, shift=__builtin_ctz(imm), esize=1u<<shift, lane=imm>>(shift+1);
        if constexpr(K==NativeSimdKind::Insert) { out=d; put(out,lane,esize,rn==31?0:cpu->regs[rn]); }
        else { uint64_t val=get(n,lane,esize); for(unsigned i=0;i<bytes/esize;i++) put(out,i,esize,val); }
    } else if constexpr(K==NativeSimdKind::Extract) {
        unsigned off=(w>>11)&15;
        for(unsigned i=0;i<bytes;i++) out.bytes[i]=(i+off<bytes)?n.bytes[i+off]:m.bytes[i+off-bytes];
    } else if constexpr(K==NativeSimdKind::NarrowShift) {
        unsigned imm=(w>>16)&127, h=(w>>19)&15;
        unsigned esize=1u<<(31-__builtin_clz(h)), shift=esize*16-imm;
        // RSHRN adds 1 << (shift - 1) to the unsigned source lane first; the sum can
        // exceed the source lane, so it is formed in 128 bits.
        const bool round=(w>>11)&1;
        for(unsigned i=0;i<8/esize;i++) {
            unsigned __int128 x=get(n,i,esize*2);
            if(round) x+=static_cast<unsigned __int128>(1)<<(shift-1);
            put(out,i,esize,static_cast<uint64_t>(x>>shift));
        }
        if(q) { std::memcpy(out.bytes+8,out.bytes,8); std::memcpy(out.bytes,d.bytes,8); }
    } else if constexpr(K==NativeSimdKind::WidenShift || K==NativeSimdKind::WidenHigh) {
        unsigned esize, shift;
        if constexpr(K==NativeSimdKind::WidenShift) {
            unsigned h=(w>>19)&15; esize=1u<<(31-__builtin_clz(h)); shift=((w>>16)&127)-esize*8;
        } else { esize=size; shift=size*8; }
        unsigned first=q?8/esize:0;
        for(unsigned i=0;i<8/esize;i++) {
            uint64_t value=get(n,first+i,esize);
            if constexpr(K==NativeSimdKind::WidenShift) if(!u) value=static_cast<uint64_t>(signed_lane(value,esize*8));
            put(out,i,esize*2,value<<shift);
        }
    } else if constexpr(K==NativeSimdKind::NarrowFp) {
        const bool dn=(cpu->fpcr>>25)&1;
        put_fp(out,0,arm_fp_convert<float>(fp<double>(n,0),dn)); put_fp(out,1,arm_fp_convert<float>(fp<double>(n,1),dn));
        if(q) { std::memcpy(out.bytes+8,out.bytes,8); std::memcpy(out.bytes,d.bytes,8); }
    } else if constexpr(K==NativeSimdKind::WidenFp) {
        const bool dn=(cpu->fpcr>>25)&1;
        put_fp(out,0,arm_fp_convert<double>(fp<float>(n,q?2:0),dn)); put_fp(out,1,arm_fp_convert<double>(fp<float>(n,q?3:1),dn));
    } else if constexpr(K==NativeSimdKind::CompareFp || K==NativeSimdKind::CompareZeroFp) {
        unsigned esize=(w&(1u<<22))?8:4;
        for(unsigned i=0;i<bytes/esize;i++) {
            double a=esize==8?fp<double>(n,i):fp<float>(n,i);
            double b=esize==8?fp<double>(m,i):fp<float>(m,i);
            bool match;
            if constexpr(K==NativeSimdKind::CompareZeroFp) {
                // bits[13:12]: 0 GT/GE, 1 EQ/LE, 2 LT; U selects GE/LE.
                const unsigned c=(w>>12)&3;
                match = c==2 ? a<0 : c==1 ? (u ? a<=0 : a==0) : (u ? a>=0 : a>0);
            }
            else if(!u) match=a==b;
            else match=(w&(1u<<23))?a>b:a>=b;
            put(out,i,esize,match?~uint64_t(0):0);
        }
    } else if constexpr(K==NativeSimdKind::CompareZeroInt) {
        // Opcode bits 16:12 select the test: 8 GT (GE when U), 9 EQ (LE when U), 10 LT.
        const unsigned opc=(w>>12)&31;
        for(unsigned i=0;i<bytes/size;i++) {
            const int64_t a=signed_lane(get(n,i,size),size*8);
            const bool match = opc==8 ? (u ? a>=0 : a>0) : opc==9 ? (u ? a<=0 : a==0) : a<0;
            put(out,i,size,match?~uint64_t(0):0);
        }
    } else if constexpr(K==NativeSimdKind::ImmediateFp) {
        unsigned imm=(((w>>16)&7)<<5)|((w>>5)&31);
        uint64_t value;
        if(u) value=(uint64_t(imm&63)<<48)|(uint64_t(imm&128)<<56)|((imm&64)?0x3FC0000000000000ULL:0x4000000000000000ULL);
        else value=(uint64_t(imm&63)<<19)|(uint64_t(imm&128)<<24)|((imm&64)?0x3E000000ULL:0x40000000ULL);
        unsigned esize=u?8:4; for(unsigned i=0;i<bytes/esize;i++) put(out,i,esize,value);
    } else if constexpr(K==NativeSimdKind::VariableShift) {
        for(unsigned i=0;i<bytes/size;i++) {
            int shift=static_cast<int8_t>(get(m,i,size)&255); unsigned bits=size*8;
            uint64_t a=get(n,i,size), value;
            if(shift>=0) value=unsigned(shift)>=bits?0:a<<shift;
            else if(unsigned(-shift)>=bits) value=u?0:static_cast<uint64_t>(signed_lane(a,bits)>>63);
            else value=u?a>>(-shift):static_cast<uint64_t>(signed_lane(a,bits)>>(-shift));
            put(out,i,size,value);
        }
    } else if constexpr(K==NativeSimdKind::RoundFp) {
        unsigned esize=(w&(1u<<22))?8:4;
        const int mode=arm_frint_vector_mode(w); const bool dn=(cpu->fpcr>>25)&1;
        const auto round = [&](auto a) {
            return mode == 3 || mode == 5 ? arm_frint_current(*cpu, a, mode == 3)
                                          : arm_frint(mode, a, dn);
        };
        for(unsigned i=0;i<bytes/esize;i++) {
            if(esize==8) put_fp(out,i,round(fp<double>(n,i)));
            else put_fp(out,i,round(fp<float>(n,i)));
        }
    } else if constexpr(K==NativeSimdKind::Convert64) {
        bool to_int=(w&(1u<<23))!=0;
        for(unsigned i=0;i<bytes/8;i++) {
            if(!to_int) put_fp(out,i,u?static_cast<double>(get(n,i,8)):static_cast<double>(static_cast<int64_t>(get(n,i,8))));
            else if(u) put(out,i,8,fp_to_unsigned_sat(fp<double>(n,i),true));
            else {
                double x=fp<double>(n,i); int64_t y;
                if(std::isnan(x)) y=0;
                else if(x>=0x1p63) y=INT64_MAX;
                else if(x<=-0x1p63) y=INT64_MIN;
                else y=static_cast<int64_t>(x);
                put(out,i,8,static_cast<uint64_t>(y));
            }
        }
    } else if constexpr(K==NativeSimdKind::ScalarAdd) { put(out,0,8,get(n,0,8)+get(m,0,8)); }
    else if constexpr(K==NativeSimdKind::ReduceAdd) {
        uint64_t sum=0; for(unsigned i=0;i<bytes/size;i++) sum+=get(n,i,size); put(out,0,size,sum);
    } else if constexpr(K==NativeSimdKind::Reverse) {
        // REV64 (U=0), REV32 (U=1) and REV16 (opcode bit 12) reverse the elements of each
        // container of 8, 4 or 2 bytes.
        const unsigned container=(w&0x1000)?2:u?4:8, count=container/size;
        for(unsigned i=0;i<bytes/size;i++) put(out,i,size,get(n,(i/count)*count+count-1-i%count,size));
    } else if constexpr(K==NativeSimdKind::MultiplyAdd) {
        // MUL has opcode bit 11 set and ignores Vd; MLS (U=1) subtracts the product from Vd.
        const bool accumulate=!((w>>11)&1);
        for(unsigned i=0;i<bytes/size;i++) {
            const uint64_t product=get(n,i,size)*get(m,i,size);
            put(out,i,size,!accumulate?product:u?get(d,i,size)-product:get(d,i,size)+product);
        }
    } else if constexpr(K==NativeSimdKind::IndexedFma) {
        unsigned lane=((w>>21)&1)|(((w>>11)&1)<<1); float value=fp<float>(m,lane);
        for(unsigned i=0;i<bytes/4;i++) put_fp(out,i,arm_fp_muladd(fp<float>(d,i),fp<float>(n,i),value,(cpu->fpcr>>25)&1));
    } else if constexpr(K==NativeSimdKind::AcrossLong || K==NativeSimdKind::AcrossMinMax) {
        // Element `size`; SADDLV/UADDLV write a 2*size sum, MAX/MINV a size lane.
        auto ext = [&](unsigned i) {
            uint64_t x = get(n, i, size);
            return u ? static_cast<int64_t>(x) : signed_lane(x, size * 8);
        };
        int64_t acc = ext(0);
        const bool is_min = (w >> 16) & 1;
        for (unsigned i = 1; i < bytes / size; i++) {
            const int64_t x = ext(i);
            if constexpr (K==NativeSimdKind::AcrossLong) acc += x;
            else {
                const bool less = u ? static_cast<uint64_t>(x) < static_cast<uint64_t>(acc) : x < acc;
                const bool greater = u ? static_cast<uint64_t>(x) > static_cast<uint64_t>(acc) : x > acc;
                if (is_min ? less : greater) acc = x;
            }
        }
        put(out, 0, K==NativeSimdKind::AcrossLong ? size * 2 : size, static_cast<uint64_t>(acc));
    } else if constexpr(K==NativeSimdKind::WidenThree) {
        // Narrow lanes come from the upper halves for the "2" (Q=1) forms;
        // ADDW/SUBW take Vn at full width.
        const unsigned op = (w >> 12) & 15, count = 8 / size, half = q ? count : 0;
        auto ext = [&](const Vec& v, unsigned i) {
            uint64_t x = get(v, half + i, size);
            return u ? x : static_cast<uint64_t>(signed_lane(x, size * 8));
        };
        for (unsigned i = 0; i < count; i++) {
            const uint64_t a = ext(n, i), b = ext(m, i), wide = get(n, i, size * 2);
            uint64_t r;
            switch (op) {
                case 0x0: r = a + b; break;                        // ADDL
                case 0x2: r = a - b; break;                        // SUBL
                case 0x1: r = wide + b; break;                     // ADDW
                case 0x3: r = wide - b; break;                     // SUBW
                case 0x8: r = get(d, i, size * 2) + a * b; break;  // MLAL
                case 0xA: r = get(d, i, size * 2) - a * b; break;  // MLSL
                default:  r = a * b; break;                        // MULL
            }
            put(out, i, size * 2, r);
        }
    } else if constexpr(K==NativeSimdKind::PairLong) {
        // ADDLP sums adjacent pairs into double-width lanes; ADALP adds Vd.
        const bool acc = (w >> 14) & 1;
        for (unsigned i = 0; i < bytes / (size * 2); i++) {
            uint64_t a = get(n, 2 * i, size), b = get(n, 2 * i + 1, size);
            if (!u) {
                a = static_cast<uint64_t>(signed_lane(a, size * 8));
                b = static_cast<uint64_t>(signed_lane(b, size * 8));
            }
            put(out, i, size * 2, a + b + (acc ? get(d, i, size * 2) : 0));
        }
    } else if constexpr(K==NativeSimdKind::PairFp) {
        // Lanes come from Vm:Vn pairs: Vn's pairs fill the low results.
        const ArmFpOp op = (w & 0x2000) ? ((w >> 23) & 1 ? ArmFpOp::Min : ArmFpOp::Max)
                                        : ((w >> 23) & 1 ? ArmFpOp::MinNum : ArmFpOp::MaxNum);
        const unsigned esize = (w >> 22) & 1 ? 8 : 4, lanes = bytes / esize, half = lanes / 2;
        const bool dn = (cpu->fpcr >> 25) & 1;
        for (unsigned e = 0; e < lanes; e++) {
            const Vec& src = e < half ? n : m;
            const unsigned idx = 2 * (e < half ? e : e - half);
            if (esize == 8) put_fp(out, e, arm_fp_binop(op, fp<double>(src, idx), fp<double>(src, idx + 1), dn));
            else put_fp(out, e, arm_fp_binop(op, fp<float>(src, idx), fp<float>(src, idx + 1), dn));
        }
    } else if constexpr(K==NativeSimdKind::HalfFp) {
        // FCVTL widens the selected half's four halves; FCVTN narrows four
        // singles into the low half (Q=0, top zeroed) or high half (Q=1).
        const bool dn = (cpu->fpcr >> 25) & 1;
        if ((w >> 12) & 1) {  // opcode 0x17 FCVTL, 0x16 FCVTN
            for (unsigned i = 0; i < 4; i++)
                put_fp(out, i, h2f(static_cast<uint16_t>(get(n, (q ? 4 : 0) + i, 2)), dn));
        } else {
            if (q) std::memcpy(out.bytes, d.bytes, 8);
            for (unsigned i = 0; i < 4; i++) put(out, (q ? 4 : 0) + i, 2, f2h(fp<float>(n, i), cpu->fpcr));
        }
    } else if constexpr(K==NativeSimdKind::HalvingAdd) {
        // SHADD/UHADD, SRHADD/URHADD and SHSUB/UHSUB: the sum or difference of the extended
        // lanes in full precision, (plus one for the rounding form), shifted right by one
        // (floor) and truncated to the lane.
        const unsigned opc=(w>>11)&31, bits=size*8;
        for(unsigned i=0;i<bytes/size;i++) {
            const int64_t a=u?static_cast<int64_t>(get(n,i,size)):signed_lane(get(n,i,size),bits);
            const int64_t b=u?static_cast<int64_t>(get(m,i,size)):signed_lane(get(m,i,size),bits);
            const int64_t r=opc==0?a+b:opc==2?a+b+1:a-b;
            put(out,i,size,static_cast<uint64_t>(r>>1));
        }
    } else if constexpr(K==NativeSimdKind::RoundShift) {
        // SRSHR/URSHR (vector and scalar D): (x + (1 << (shift - 1))) >> shift in full precision.
        const unsigned h=(w>>19)&15, esize=1u<<(31-__builtin_clz(h)), bits=esize*8;
        const unsigned shift=2*bits-((w>>16)&127);
        const unsigned lanes=((w>>28)&1)?1:bytes/esize;
        for(unsigned i=0;i<lanes;i++) {
            const uint64_t raw=get(n,i,esize);
            __int128 x=u?static_cast<__int128>(raw):static_cast<__int128>(signed_lane(raw,bits));
            x+=static_cast<__int128>(1)<<(shift-1);
            put(out,i,esize,static_cast<uint64_t>(x>>shift));
        }
    } else if constexpr(K==NativeSimdKind::TestBits) {
        for(unsigned i=0;i<bytes/size;i++) put(out,i,size,(get(n,i,size)&get(m,i,size))?~uint64_t(0):0);
    } else if constexpr(K==NativeSimdKind::AbsDiffAcc) {
        // SABA/UABA: Vd += |Vn - Vm| per lane, the difference taken in full precision.
        const unsigned bits=size*8;
        for(unsigned i=0;i<bytes/size;i++) {
            const int64_t a=u?static_cast<int64_t>(get(n,i,size)):signed_lane(get(n,i,size),bits);
            const int64_t b=u?static_cast<int64_t>(get(m,i,size)):signed_lane(get(m,i,size),bits);
            put(out,i,size,get(d,i,size)+static_cast<uint64_t>(a>b?a-b:b-a));
        }
    } else if constexpr(K==NativeSimdKind::Reciprocal) {
        exec_reciprocal(w,*cpu); // writes Vd and FPSR; one definition for both engines
        return;
    } else if constexpr(K==NativeSimdKind::RoundConvertFp) {
        exec_vector_fcvt_round(w,*cpu);
        return;
    } else if constexpr(K==NativeSimdKind::FixedConvert) {
        // SCVTF/UCVTF and FCVTZS/FCVTZU (opcode bit 12) with immh:immb fraction bits. The scaling
        // is exact in double; the integer results truncate, saturate and turn a NaN into 0.
        const bool wide=(w>>22)&1, to_int=(w>>12)&1;
        const unsigned esize=wide?8:4;
        const int fbits=(wide?128:64)-static_cast<int>((w>>16)&127);
        for(unsigned i=0;i<bytes/esize;i++) {
            if(to_int) {
                const double x=std::ldexp(wide?fp<double>(n,i):static_cast<double>(fp<float>(n,i)),fbits);
                put(out,i,esize,u?fp_to_unsigned_sat(x,wide):static_cast<uint64_t>(fp_to_signed_sat(x,wide)));
            } else {
                const uint64_t raw=get(n,i,esize);
                const int64_t s=signed_lane(raw,esize*8);
                if(wide) put_fp(out,i,std::ldexp(u?static_cast<double>(raw):static_cast<double>(s),-fbits));
                else put_fp(out,i,std::ldexp(u?static_cast<float>(raw):static_cast<float>(s),-fbits));
            }
        }
    } else if constexpr(K==NativeSimdKind::SatAddSub) {
        // SQADD/UQADD and SQSUB/UQSUB (opcode bit 13); bit 28 marks the scalar forms.
        const bool sub=(w>>13)&1;
        const unsigned bits=size*8, lanes=((w>>28)&1)?1:bytes/size;
        for(unsigned i=0;i<lanes;i++) {
            const __int128 a=exact(get(n,i,size),bits,u), b=exact(get(m,i,size),bits,u);
            put(out,i,size,saturate(*cpu,sub?a-b:a+b,bits,u));
        }
    } else if constexpr(K==NativeSimdKind::SatRoundShift) {
        // SQSHL (opcode bit 11 saturates), SRSHL (bit 12 rounds) and SQRSHL, with their U forms.
        // The count is the signed low byte of the Vm lane; a negative one shifts right.
        const bool sat=(w>>11)&1, round=(w>>12)&1;
        const unsigned bits=size*8, lanes=((w>>28)&1)?1:bytes/size;
        for(unsigned i=0;i<lanes;i++) {
            const __int128 a=exact(get(n,i,size),bits,u);
            const int shift=static_cast<int8_t>(get(m,i,size)&255);
            __int128 r;
            if(shift>=0) {
                if(a==0 || unsigned(shift)<bits) r=a*(static_cast<__int128>(1)<<(unsigned(shift)<bits?shift:0));
                else if(sat) r=a<0?-(static_cast<__int128>(1)<<100):(static_cast<__int128>(1)<<100); // out of every range
                else r=0;
            } else if(shift<-64) {
                r=round||a>=0?0:-1;  // |a| < 2^64: nothing is left but the sign
            } else {
                r=(a+(round?static_cast<__int128>(1)<<(-shift-1):0))>>-shift;
            }
            put(out,i,size,sat?saturate(*cpu,r,bits,u):static_cast<uint64_t>(r));
        }
    } else if constexpr(K==NativeSimdKind::SatMulHigh || K==NativeSimdKind::SatMulLong) {
        // By-element forms (bit 24) take one Vm element for every lane: index H:L:M with
        // Vm = bits 19:16 for halfwords, H:L with Vm = bits 20:16 for words.
        const bool element=(w>>24)&1, scalar=(w>>28)&1;
        unsigned index=0;
        Vec e=m;
        if(element) {
            index=size==2?(((w>>11)&1)<<2)|(((w>>21)&1)<<1)|((w>>20)&1):(((w>>11)&1)<<1)|((w>>21)&1);
            if(size==2) e=read(cpu,(w>>16)&15);
        }
        const unsigned bits=size*8;
        auto src=[&](const Vec& v, unsigned i) { return signed_lane(get(v,i,size),bits); };
        if constexpr(K==NativeSimdKind::SatMulHigh) {
            // SQDMULH/SQRDMULH: opcode bit 12 (by element) or U (three-register) rounds.
            const bool round=element?(w>>12)&1:u;
            for(unsigned i=0;i<(scalar?1:bytes/size);i++)
                put(out,i,size,static_cast<uint64_t>(arm_sqdmulh(*cpu,src(n,i),src(e,element?index:i),bits,round)));
        } else {
            // SQDMLAL, SQDMLSL, SQDMULL into double-width lanes; vector Q selects the upper source half.
            const unsigned opc=(w>>12)&15, count=8/size, first=!scalar&&q?count:0;
            const int accumulate=opc==(element?0x3u:0x9u)?1:opc==(element?0x7u:0xBu)?-1:0;
            for(unsigned i=0;i<(scalar?1:count);i++) {
                const int64_t acc=signed_lane(get(d,i,size*2),bits*2);
                put(out,i,size*2,static_cast<uint64_t>(
                    arm_sqdmlal(*cpu,acc,src(n,first+i),src(e,element?index:first+i),bits,accumulate)));
            }
        }
    } else if constexpr(K==NativeSimdKind::SatUnary) {
        // Opcode 3: SUQADD (signed Vd + unsigned Vn) and USQADD (unsigned Vd + signed Vn).
        // Opcode 7: SQABS, and SQNEG when U.
        const bool accumulate=((w>>12)&31)==3;
        const unsigned bits=size*8, lanes=((w>>28)&1)?1:bytes/size;
        for(unsigned i=0;i<lanes;i++) {
            if(accumulate) put(out,i,size,saturate(*cpu,exact(get(d,i,size),bits,u)+exact(get(n,i,size),bits,!u),bits,u));
            else {
                const __int128 a=exact(get(n,i,size),bits,false);
                put(out,i,size,saturate(*cpu,u||a<0?-a:a,bits,false));
            }
        }
    } else if constexpr(K==NativeSimdKind::SatShiftImm) {
        arm_simd_shift_imm(w,*cpu); // SQSHL/UQSHL/SQSHLU #imm: writes Vd and FPSR; one definition for both engines
        return;
    } else if constexpr(K==NativeSimdKind::PairScalar) {
        if(!u) put(out,0,8,get(n,0,8)+get(n,1,8)); // ADDP Dd
        else {
            const unsigned opc=(w>>12)&31;
            const bool min=(w>>23)&1, dn=(cpu->fpcr>>25)&1;
            const ArmFpOp op=opc==0x0D?ArmFpOp::Add:opc==0x0F?(min?ArmFpOp::Min:ArmFpOp::Max):(min?ArmFpOp::MinNum:ArmFpOp::MaxNum);
            if((w>>22)&1) put_fp(out,0,arm_fp_binop(op,fp<double>(n,0),fp<double>(n,1),dn));
            else put_fp(out,0,arm_fp_binop(op,fp<float>(n,0),fp<float>(n,1),dn));
        }
    } else if constexpr(K==NativeSimdKind::AcrossFp) {
        // FMAXV/FMINV (opcode 15) and FMAXNMV/FMINNMV (12) reduce pairwise: op(op(0,1), op(2,3)).
        const bool min=(w>>23)&1, dn=(cpu->fpcr>>25)&1;
        const ArmFpOp op=((w>>12)&31)==0x0F?(min?ArmFpOp::Min:ArmFpOp::Max):(min?ArmFpOp::MinNum:ArmFpOp::MaxNum);
        put_fp(out,0,arm_fp_binop(op,arm_fp_binop(op,fp<float>(n,0),fp<float>(n,1),dn),
                                  arm_fp_binop(op,fp<float>(n,2),fp<float>(n,3),dn),dn));
    } else if constexpr(K==NativeSimdKind::PairwiseFp) {
        // Pairs of Vm:Vn, Vn's in the low half. Both are read before Vd is written.
        const bool dn=(cpu->fpcr>>25)&1;
        const unsigned esize=(w&(1u<<22))?8:4, half=bytes/esize/2;
        for(unsigned e=0;e<half*2;e++) {
            const Vec& src=e<half?n:m;
            const unsigned i=2*(e<half?e:e-half);
            if(esize==8) put_fp(out,e,arm_fp_binop(ArmFpOp::Add,fp<double>(src,i),fp<double>(src,i+1),dn));
            else put_fp(out,e,arm_fp_binop(ArmFpOp::Add,fp<float>(src,i),fp<float>(src,i+1),dn));
        }
    } else if constexpr(K==NativeSimdKind::Sha512) {
        exec_sha512(w,*cpu); return; // these write Vd themselves; one definition for both engines
    } else if constexpr(K==NativeSimdKind::Sha1 || K==NativeSimdKind::Sha256) {
        exec_crypto(w,*cpu); return;
    } else if constexpr(K==NativeSimdKind::SatMulAcc) {
        exec_sqrdmlah(w,*cpu); return;
    } else if constexpr(K==NativeSimdKind::Dot) {
        exec_dot(w,*cpu); return;
    } else if constexpr(K==NativeSimdKind::RoundSizedFp) {
        exec_frint_sized(w,*cpu); return;
    } else if constexpr(K==NativeSimdKind::HalfSimd) {
        exec_half_simd(w,*cpu); return;
    } else if constexpr(K==NativeSimdKind::HalfScalar) {
        exec_half_scalar(w,*cpu); return;
    } else if constexpr(K==NativeSimdKind::Complex) {
        exec_complex(w,*cpu); return;
    } else if constexpr(K==NativeSimdKind::Sha3) {
        const Vec a=read(cpu,(w>>10)&31);
        const unsigned op=(w>>21)&7, amount=(w>>10)&63;
        for(unsigned i=0;i<2;i++) {
            const uint64_t x=get(n,i,8), y=get(m,i,8), z=get(a,i,8);
            if(op==0) put(out,i,8,x^y^z);                    // EOR3
            else if(op==1) put(out,i,8,x^(y&~z));            // BCAX
            else if(op==3) put(out,i,8,x^(y<<1|y>>63));      // RAX1
            else put(out,i,8,(x^y)>>amount|(x^y)<<(-amount&63)); // XAR
        }
    } else {
        // A kind added to native_simd.txt needs a body above.
        static_assert(kind_without_body<K>, "native SIMD kind without a run<K> body");
    }
    write(cpu,rd,out);
}
}
NativeSimdFn native_simd_helper(NativeSimdKind k) {
#define CASE(kind) case NativeSimdKind::kind: return &run<NativeSimdKind::kind>;
    switch(k) {
        BIFROST_NATIVE_SIMD_KINDS(CASE)
        default: return nullptr;
    }
#undef CASE
}
}
