#include "System/Android/Binder/BinderNode.hpp"
#include "System/Android/Binder/Parcel.hpp"
#include "System/Memory/Memory.hpp"
#include <algorithm>
#include <stdexcept>

namespace arm64emu::yggdrasil {
// A call to a small service that the emulator answers itself. `method` reads the arguments behind the interface token and
// writes the answer; it returns false for a method the service doesn't have.
int BinderNode::answer_host_call(const bf_binder_transaction& tx, Memory& mem, int tid, const char* descriptor,
                                 const std::function<bool(AndroidParcelReader&, AndroidParcelWriter&)>& method) {
    constexpr uint32_t status_code = 0x08;
    if (!mapping_ || memory_ != &mem || (tx.flags & BF_TF_ONE_WAY) || replies_[tid].size() + 2 > 256) {
        fail(tid, BF_BR_FAILED_REPLY, EINVAL); return 0;
    }
    Event reply(BF_BR_REPLY);
    reply.transaction.code = tx.code;
    AndroidParcelWriter out;
    try {
        if (tx.offsets_size) throw std::invalid_argument("host service objects");
        std::vector<uint8_t> data(tx.data_size);
        if (!data.empty()) mem.read(tx.buffer, data.data(), data.size());
        AndroidParcelReader in(data);
        if (tx.code == 0x5f504e47) { // PING_TRANSACTION
            in.finish(); out.write<int32_t>(0); reply.transaction.flags = status_code;
        } else if (tx.code == 0x5f4e5446) { // INTERFACE_TRANSACTION
            in.finish(); out.ascii_string(descriptor);
        } else {
            in.read<int32_t>(); in.read<int32_t>();
            if (in.read<uint32_t>() != 0x53595354 || in.ascii_string(64) != descriptor)
                throw std::invalid_argument("host service token");
            if (!method(in, out)) { out.write<int32_t>(-EBADMSG); reply.transaction.flags = status_code; }
        }
    } catch (const std::invalid_argument&) {
        out.bytes.clear(); out.write<int32_t>(-EINVAL); reply.transaction.flags = status_code;
    }
    uint64_t free_bytes = 0;
    for (const auto& range : free_) free_bytes += range.second;
    const uint64_t size = std::max<uint64_t>(8, (out.bytes.size() + 7) & ~uint64_t(7));
    if (queued_bytes_ > free_bytes || size > free_bytes - queued_bytes_) {
        fail(tid, BF_BR_FAILED_REPLY, ENOMEM); return 0;
    }
    reply.transaction.data_size = out.bytes.size();
    reply.payload = std::move(out.bytes);
    queued_bytes_ += size;
    replies_[tid].push_back(Event{BF_BR_TRANSACTION_COMPLETE});
    replies_[tid].push_back(std::move(reply));
    ready_.notify_all();
    return 0;
}
}
