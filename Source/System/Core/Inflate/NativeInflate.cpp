// NativeInflate.cpp — see NativeInflate.hpp.
#include "System/Core/Inflate/NativeInflate.hpp"
#include "System/Core/CPU.hpp"
#include "System/Core/DebugFlags.hpp"
#include "System/Core/Inflate/Zlib.hpp"
#include "System/Core/MappedElf.hpp"
#include "System/Core/NativeLibc.hpp"
#include "System/Memory/Memory.hpp"
#include <algorithm>
#include <cstddef>
#include <cstdio>
#include <cstring>

namespace arm64emu {
namespace {

// What the guest's inflateInit2_ allocates. The check that the library has this layout is that its code asks for this size.
constexpr uint32_t kStateSize = 9080;
static_assert(sizeof(inflate_state) == kStateSize && offsetof(inflate_state, codes) == 1368 && sizeof(z_stream) == 112);

// The tables of a block with fixed codes, the same as the static ones in zlib's inflate().
struct FixedTables {
    const code* lengths;
    const code* distances;
};
FixedTables fixed_tables() {
#include "../../../../ThirdParty/zlib/inffixed.h"
    static_assert(sizeof(lenfix) == 512 * sizeof(code) && sizeof(distfix) == 32 * sizeof(code));
    return {lenfix, distfix};
}

// Whether inflateInit2_ allocates a state of kStateSize: `movz w2, #size` among its first instructions.
bool allocates_known_state(const std::vector<uint8_t>& elf, uint64_t offset, uint64_t size) {
    for (uint64_t at = offset; at + 4 <= offset + std::min<uint64_t>(size, 512); at += 4) {
        uint32_t word;
        std::memcpy(&word, elf.data() + at, sizeof(word));
        if (word == (0x52800002u | kStateSize << 5)) return true;
    }
    return false;
}

// zlib 1.2.12 changed what inflate_state::flags means; 1.3 kept it.
bool known_version(const std::vector<uint8_t>& elf) {
    static constexpr char kMark[] = " inflate 1.";
    const auto at = std::search(elf.begin(), elf.end(), kMark, kMark + sizeof(kMark) - 1);
    if (elf.end() - at < 32) return false;
    const std::string text(at + sizeof(kMark) - 1, at + 32);
    int minor = 0, patch = 0;
    if (std::sscanf(text.c_str(), "%d.%d", &minor, &patch) < 1) return false;
    return minor == 3 || (minor == 2 && patch >= 12);
}

// Whether the fields that index memory are in the range zlib keeps them in. The state is in guest memory, where a faulty program
// can overwrite it. The code tables themselves (their size and entries) are trusted beyond a bound on the index: damaged ones lead
// past the buffers here as they do in the guest's inflate(). A field that inflate() sets before it reads it holds whatever malloc
// returned until then, so those of the tables count only while a block uses them.
bool state_is_sound(const inflate_state& s) {
    if (s.mode < HEAD || s.mode > LENGTH || s.sane != 1 || s.head || s.wbits > 15 || s.bits > 32 ||
        (s.wsize != 0 && (s.wsize != 1u << s.wbits || !s.window)) || s.whave > s.wsize || (s.wnext != 0 && s.wnext >= s.wsize))
        return false;
    if (s.mode >= LENLENS && s.mode <= CODELENS && (s.ncode > 19 || s.nlen > 286 || s.ndist > 30 || s.have > s.nlen + s.ndist))
        return false;
    if (s.mode >= LENEXT && s.mode <= MATCH && (s.length == 0 || s.length > 258)) return false;
    if ((s.mode == LENEXT || s.mode == DISTEXT) && s.extra > 13) return false;
    if (s.mode >= CODELENS && s.mode <= LIT && s.lenbits > 10) return false;
    return s.mode < LEN_ || s.mode > LIT || s.distbits <= 9;
}

bool overlap(const uint8_t* a, size_t a_size, const void* b, size_t b_size) {
    const auto x = reinterpret_cast<uintptr_t>(a), y = reinterpret_cast<uintptr_t>(b);
    return x < y + b_size && y < x + a_size;
}

template <typename T> uint64_t guest_address(T* pointer) { return reinterpret_cast<uint64_t>(pointer); }
template <typename T> T* guest_pointer(uint64_t address) { return reinterpret_cast<T*>(address); }

// The guest's zalloc, for the window that inflate() allocates the first time it has to keep output.
struct Window {
    Memory& mem;
    const NativeInflate::Allocate& allocate;
    uint64_t zalloc, opaque;
    uint64_t address;  // in the guest, 0 while there is none
};
voidpf allocate_window(voidpf opaque, uInt items, uInt size) {
    auto& window = *static_cast<Window*>(opaque);
    const uint64_t address = window.allocate(window.zalloc, window.opaque, items, size);
    uint8_t* const host = address ? window.mem.guest_to_host_ptr(address, Memory::GUEST_PROT_READ | Memory::GUEST_PROT_WRITE,
                                                                size_t{items} * size) : nullptr;
    if (host) window.address = address;
    return host;
}
void free_nothing(voidpf, voidpf) {}

}  // namespace

const std::array<const char*, NativeInflate::kMessages> NativeInflate::kMessageText = {
    "incorrect header check", "unknown compression method", "invalid window size", "unknown header flags set",
    "header crc mismatch", "invalid block type", "invalid stored block lengths", "too many length or distance symbols",
    "invalid code lengths set", "invalid bit length repeat", "invalid code -- missing end-of-block",
    "invalid literal/lengths set", "invalid distances set", "invalid literal/length code", "invalid distance code",
    "invalid distance too far back", "incorrect data check", "incorrect length check"};

void NativeInflate::on_exec_mapping(Memory& mem, NativeLibcRoutines& table, uint64_t addr, uint64_t size, int fd,
                                    uint64_t offset) {
    if (size == 0 || dbg().no_native_libc) return;
    const std::string path = mapped_file_path(fd);
    if (path.substr(path.find_last_of('/') + 1) != "libz.so") return;
    const std::vector<uint8_t> elf = read_library(path);
    const MappedElf image(mem, elf, addr, size, offset);
    if (!image || !known_version(elf)) return;

    Library lib;
    bool layout = false;
    for (const ElfFunction& f : image.functions()) {
        if (f.ifunc || !image.live(f)) continue;
        if (f.name == "inflate") {
            lib.entry = image.address(f.value);
            std::memcpy(lib.code.data(), elf.data() + *image.file_offset(f.value, lib.code.size()), lib.code.size());
        } else if (f.name == "inflateInit2_") {
            const auto at = image.file_offset(f.value, f.size);
            layout = at && allocates_known_state(elf, *at, f.size);
        }
    }
    const FixedTables fixed = fixed_tables();
    const auto lengths = image.find(fixed.lengths, 512 * sizeof(code), alignof(code));
    const auto distances = image.find(fixed.distances, 32 * sizeof(code), alignof(code));
    if (!lib.entry || !layout || !lengths || !distances) return;
    lib.fixed_lengths = *lengths;
    lib.fixed_distances = *distances;
    for (size_t i = 0; i < kMessages; ++i) {
        const auto text = image.find(kMessageText[i], std::strlen(kMessageText[i]) + 1);
        if (!text) return;
        lib.messages[i] = *text;
    }

    if (!library_at(mem, lib.entry)) {
        const size_t n = used_.fetch_add(1, std::memory_order_relaxed);
        if (n >= slots_.size()) return;
        slots_[n].library = lib;
        slots_[n].ready.store(true, std::memory_order_release);
    }
    table.add(lib.entry, NativeLibcKind::Inflate);
}

const NativeInflate::Library* NativeInflate::library_at(Memory& mem, uint64_t pc) const {
    for (const Slot& slot : slots_) {
        const Library& lib = slot.library;
        if (!slot.ready.load(std::memory_order_acquire) || lib.entry != pc) continue;
        const uint8_t* const code = mem.guest_to_host_ptr(pc, Memory::GUEST_PROT_READ, lib.code.size());
        if (code && std::memcmp(code, lib.code.data(), lib.code.size()) == 0) return &lib;
    }
    return nullptr;
}

bool NativeInflate::run(Memory& mem, CPU& cpu, const Allocate& allocate) {
    constexpr uint8_t kReadWrite = Memory::GUEST_PROT_READ | Memory::GUEST_PROT_WRITE;
    const Library* const lib = library_at(mem, cpu.pc);
    const uint64_t stream_address = cpu.regs[0];
    const int flush = static_cast<int32_t>(cpu.regs[1]);
    if (!lib || stream_address % alignof(z_stream)) return false;
    auto* const guest = reinterpret_cast<z_stream*>(mem.guest_to_host_ptr(stream_address, kReadWrite, sizeof(z_stream)));
    if (!guest) return false;
    z_stream stream = *guest;  // its pointers are guest addresses
    const uint64_t state_address = guest_address(stream.state);
    if (!state_address || state_address % alignof(inflate_state)) return false;
    auto* const state = reinterpret_cast<inflate_state*>(mem.guest_to_host_ptr(state_address, kReadWrite, sizeof(inflate_state)));
    // What inflate() itself refuses is left to the guest's, and so is a stream that has ended or failed.
    if (!state || guest_address(state->strm) != stream_address || !stream.zalloc || !stream.zfree || !stream.next_out ||
        (!stream.next_in && stream.avail_in) || !state_is_sound(*state))
        return false;

    // The state's own pointers: into its code tables, to the library's fixed tables, and to the window.
    const uint64_t codes = state_address + offsetof(inflate_state, codes);
    const FixedTables fixed = fixed_tables();
    const auto host_table = [&](const code* table, uint64_t fixed_address, const code* fixed_table) -> const code* {
        const uint64_t address = guest_address(table), at = address - codes;
        if (at < sizeof(state->codes) && at % sizeof(code) == 0) return state->codes + at / sizeof(code);
        return address == fixed_address ? fixed_table : nullptr;
    };
    const auto guest_table = [&](const code* table, uint64_t fixed_address) -> uint64_t {
        const uintptr_t at = reinterpret_cast<uintptr_t>(table) - reinterpret_cast<uintptr_t>(state->codes);
        return at < sizeof(state->codes) ? codes + at : fixed_address;
    };
    const uint64_t codes_end = codes + sizeof(state->codes);  // where `next` is when the tables are full
    const code* const lengths = host_table(state->lencode, lib->fixed_lengths, fixed.lengths);
    const code* const distances = host_table(state->distcode, lib->fixed_distances, fixed.distances);
    const code* const next = host_table(state->next, codes_end, state->codes + ENOUGH);
    Window window{mem, allocate, guest_address(stream.zalloc), guest_address(stream.opaque), guest_address(state->window)};
    const size_t window_size = size_t{1} << state->wbits;
    uint8_t* const window_host = window.address ? mem.guest_to_host_ptr(window.address, kReadWrite, window_size) : nullptr;
    if (!lengths || !distances || !next || (window.address && !window_host)) return false;

    // A caller may offer far more input or room than one call uses, and checking all of it every time would cost more than the
    // work: go through both in slices. A slice boundary keeps 32 KiB of history in the window, so a stream that may look
    // further back within one call, or that must stop at a block's end, gets a single pass. So does the first call of a
    // stream: it allocates the window only if it ends well, which a boundary would do too early.
    const bool stops_at_blocks = flush == Z_BLOCK || flush == Z_TREES;
    const bool one_pass = stops_at_blocks || state->wbits != 15 || !window.address;
    const uInt input_slice = !one_pass ? 64u << 10 : window.address ? 1u << 20 : 64u << 20;
    const uInt output_slice = one_pass ? input_slice : 256u << 10;
    if (one_pass && (stream.avail_in > input_slice || stream.avail_out > output_slice)) return false;

    const auto attach = [&] {
        state->lencode = lengths;
        state->distcode = distances;
        state->next = const_cast<code*>(next);
        state->window = window_host;
    };
    const auto detach = [&] {
        state->strm = guest_pointer<z_stream>(stream_address);
        state->lencode = guest_pointer<const code>(guest_table(state->lencode, lib->fixed_lengths));
        state->distcode = guest_pointer<const code>(guest_table(state->distcode, lib->fixed_distances));
        state->next = guest_pointer<code>(guest_table(state->next, codes_end));
        state->window = guest_pointer<unsigned char>(window.address);
    };

    z_stream host = stream;
    host.state = reinterpret_cast<internal_state*>(state);
    host.zalloc = allocate_window;
    host.zfree = free_nothing;
    host.opaque = &window;
    host.msg = nullptr;
    attach();
    state->strm = &host;
    static const uint8_t kNoInput = 0;
    bool used = false;
    uint64_t made = 0;
    int result = Z_OK;
    bool finished = false;
    for (;;) {
        const uInt in = std::min(stream.avail_in, input_slice), out = std::min(stream.avail_out, output_slice);
        const uint8_t* const from =
            in ? mem.guest_to_host_ptr(guest_address(stream.next_in), Memory::GUEST_PROT_READ, in) : &kNoInput;
        uint8_t* const to = out ? mem.guest_to_host_ptr(guest_address(stream.next_out), Memory::GUEST_PROT_WRITE, out)
                                : reinterpret_cast<uint8_t*>(&host);  // not null, and never written
        if (!from || !to) break;
        if (out && (overlap(to, out, from, in) || overlap(to, out, guest, sizeof(*guest)) ||
                    overlap(to, out, state, sizeof(*state)) || (state->window && overlap(to, out, state->window, window_size))))
            break;
        host.next_in = from;
        host.avail_in = in;
        host.next_out = to;
        host.avail_out = out;
        result = z_inflate(&host, flush);
        // Whole bytes of bits that inflatePrime supplied go back to the input: the pointer can end before where it started.
        const std::ptrdiff_t took = host.next_in - from;
        const uInt gave = out - host.avail_out;
        used |= took != 0;
        made += gave;
        stream.next_in = guest_pointer<const Bytef>(guest_address(stream.next_in) + took);
        stream.next_out = guest_pointer<Bytef>(guest_address(stream.next_out) + gave);
        stream.avail_in = static_cast<uInt>(stream.avail_in - took);
        stream.avail_out -= gave;
        const bool more = (!host.avail_in && stream.avail_in) || (!host.avail_out && stream.avail_out);
        if ((result != Z_OK && result != Z_BUF_ERROR) || !more) {
            finished = true;
            break;
        }
        // Generated code delivers it. Only with input and room left: the guest's inflate() then makes progress of its own, and its
        // result is the one for the whole call.
        if (stream.avail_in && stream.avail_out && cpu.has_unblocked_pending_signals()) break;
    }
    detach();

    stream.total_in = host.total_in;
    stream.total_out = host.total_out;
    stream.data_type = host.data_type;
    stream.adler = host.adler;
    if (host.msg)
        for (size_t i = 0; i < kMessages; ++i)
            if (std::strcmp(host.msg, kMessageText[i]) == 0) stream.msg = guest_pointer<z_const char>(lib->messages[i]);
    *guest = stream;
    if (!finished) return false;  // the guest's inflate() goes on from here, and meets what stopped this one
    calls_.fetch_add(1, std::memory_order_relaxed);
    bytes_.fetch_add(made, std::memory_order_relaxed);

    // The slices' own results say how each ended. This is inflate()'s rule for the whole call.
    if (result == Z_OK || result == Z_BUF_ERROR) result = (!used && !made) || flush == Z_FINISH ? Z_BUF_ERROR : Z_OK;
    cpu.regs[0] = static_cast<uint32_t>(result);
    cpu.pc = cpu.regs[30];
    return true;
}

}  // namespace arm64emu
