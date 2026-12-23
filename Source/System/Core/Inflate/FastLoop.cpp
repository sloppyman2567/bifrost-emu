// FastLoop.cpp — inflate_fast() for zlib's inflate(): decodes literals and matches while at least 16 bytes of input and 260 of
// output space are left.
//
// It differs from zlib's own in speed only: it refills the bit buffer eight bytes at a time and copies matches with wide moves.
// It leaves what zlib's leaves at every exit: the same position in both buffers, fewer than eight bits held, and the same
// message and mode for bad data. It never writes past the end of a match, since a caller may keep data behind the output it asked for.
#include "System/Core/Inflate/Zlib.hpp"
#include <cstdint>
#include <cstring>
#include <emmintrin.h>

namespace {

template <typename T> inline T load(const uint8_t* p) { T v; std::memcpy(&v, p, sizeof v); return v; }
template <typename T> inline void store(uint8_t* p, T v) { std::memcpy(p, &v, sizeof v); }
inline __m128i load16(const uint8_t* p) { return _mm_loadu_si128(reinterpret_cast<const __m128i*>(p)); }
inline void store16(uint8_t* p, __m128i v) { _mm_storeu_si128(reinterpret_cast<__m128i*>(p), v); }

// Two loads of one width that meet or overlap in the middle, then the two stores.
template <typename T> inline void copy_ends(uint8_t* d, const uint8_t* s, unsigned len) {
    const T head = load<T>(s), tail = load<T>(s + len - sizeof(T));
    store(d, head);
    store(d + len - sizeof(T), tail);
}

// `len` >= 1 bytes between ranges that do not overlap.
inline void copy_apart(uint8_t* d, const uint8_t* s, unsigned len) {
    if (len >= 16) {
        const __m128i tail = load16(s + len - 16);
        uint8_t* const last = d + len - 16;
        do {
            store16(d, load16(s));
            d += 16;
            s += 16;
        } while (d < last);
        store16(last, tail);
    } else if (len >= 8) {
        copy_ends<uint64_t>(d, s, len);
    } else if (len >= 4) {
        copy_ends<uint32_t>(d, s, len);
    } else {
        do *d++ = *s++; while (--len);
    }
}

// A match: `len` bytes that start `dist` bytes back and may run into themselves.
inline void copy_match(uint8_t* d, unsigned dist, unsigned len) {
    const uint8_t* s = d - dist;
    if (__builtin_expect(dist >= len, 1)) return copy_apart(d, s, len);
    if (dist == 1) {
        std::memset(d, *s, len);
        return;
    }
    if (dist < 8) {
        // Write the pattern out until it repeats at a distance of eight or more.
        unsigned span = dist;
        while (span < 8) span += dist;
        const unsigned head = span < len ? span : len;
        for (unsigned i = 0; i < head; ++i) d[i] = s[i];
        len -= head;
        d += head;
        s = d - span;
        if (len < 8) {
            for (unsigned i = 0; i < len; ++i) d[i] = s[i];
            return;
        }
    }
    uint8_t* const last = d + len - 8;
    const uint8_t* const last_from = s + len - 8;
    for (; d < last; d += 8, s += 8) store(d, load<uint64_t>(s));
    store(last, load<uint64_t>(last_from));
}

}  // namespace

extern "C" void ZLIB_INTERNAL inflate_fast(z_streamp strm, unsigned start) {
    auto* const state = reinterpret_cast<inflate_state*>(strm->state);
    const uint8_t* in = strm->next_in;
    const uint8_t* const in_end = in + strm->avail_in;
    const uint8_t* const in_last = in_end - 15;    // two refills, at most seven bytes apart
    uint8_t* out = strm->next_out;
    uint8_t* const out_end = out + strm->avail_out;
    uint8_t* const out_last = out_end - 259;       // two literals and the longest match
    uint8_t* const begin = out_end - start;        // where this call's output began
    const code* const lengths = state->lencode;
    const code* const distances = state->distcode;
    const unsigned length_mask = (1u << state->lenbits) - 1, distance_mask = (1u << state->distbits) - 1;
    uint64_t hold = state->hold;
    unsigned bits = state->bits;

    // Leaves 56 to 63 bits. The bits above `bits` are the next input's own, so reading them again changes nothing.
    const auto refill = [&] {
        hold |= load<uint64_t>(in) << bits;
        in += (63 - bits) >> 3;
        bits |= 56;
    };
    const auto drop = [&](unsigned n) { hold >>= n; bits -= n; };
    const auto low = [&](unsigned n) { return static_cast<unsigned>(hold) & ((1u << n) - 1); };
    const auto fail = [&](const char* message) {
        strm->msg = const_cast<char*>(message);
        state->mode = BAD;
    };

    do {
        refill();
        code here = lengths[hold & length_mask];
        // A root entry is at most 10 bits: two literals leave 36, enough for a length code (15) and its extra bits (5).
        for (int i = 0; i < 2 && here.op == 0; ++i) {
            drop(here.bits);
            *out++ = static_cast<uint8_t>(here.val);
            here = lengths[hold & length_mask];
        }
        while (here.op != 0 && (here.op & 0xf0) == 0) {  // a second-level table
            drop(here.bits);
            here = lengths[here.val + low(here.op)];
        }
        drop(here.bits);
        if (here.op == 0) {
            *out++ = static_cast<uint8_t>(here.val);
            continue;
        }
        if (!(here.op & 16)) {
            if (here.op & 32) state->mode = TYPE;  // end of block
            else fail("invalid literal/length code");
            break;
        }
        unsigned len = here.val + low(here.op & 15);
        drop(here.op & 15);

        refill();
        here = distances[hold & distance_mask];
        while ((here.op & 0xf0) == 0) {
            drop(here.bits);
            here = distances[here.val + low(here.op)];
        }
        drop(here.bits);
        if (!(here.op & 16)) {
            fail("invalid distance code");
            break;
        }
        const unsigned dist = here.val + low(here.op & 15);
        drop(here.op & 15);

        const auto made = static_cast<size_t>(out - begin);
        if (__builtin_expect(dist > made, 0)) {
            unsigned back = dist - static_cast<unsigned>(made);  // how far before this call's output it starts
            if (back > state->whave && state->sane) {
                fail("invalid distance too far back");
                break;
            }
            // The window is a ring that ends at wnext. The match may take its end, its start and then this call's output.
            while (len && back) {
                const unsigned next = state->wnext ? state->wnext : state->wsize;
                const bool wrapped = back > next;
                unsigned n = wrapped ? back - next : back;
                const uint8_t* const from = state->window + (wrapped ? state->wsize - n : next - back);
                if (n > len) n = len;
                copy_apart(out, from, n);
                out += n;
                len -= n;
                back -= n;
            }
            if (!len) continue;
        }
        copy_match(out, dist, len);
        out += len;
    } while (in < in_last && out < out_last);

    in -= bits >> 3;  // whole bytes that were not used
    bits &= 7;
    strm->next_in = in;
    strm->avail_in = static_cast<uInt>(in_end - in);
    strm->next_out = out;
    strm->avail_out = static_cast<uInt>(out_end - out);
    state->hold = hold & ((1u << bits) - 1);
    state->bits = bits;
}
