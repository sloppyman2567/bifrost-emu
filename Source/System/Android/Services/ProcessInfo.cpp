#include "System/Android/Binder/BinderNode.hpp"
#include "System/Android/Binder/Parcel.hpp"
#include "System/Memory/Memory.hpp"
#include <stdexcept>

namespace arm64emu::yggdrasil {
int BinderDomain::report_process_state(int pid, int32_t state) {
    // States/adjustments are the supported managed lifecycle, not host Linux
    // oom_score_adj or a claim that native service processes are AMS apps.
    int32_t adjustment = state == 2 ? 0 : state == 10 ? 500 : state == 19 ? 900 : -1;
    if (adjustment < 0) return -EINVAL;
    Guard guard(*this);
    for (const auto* endpoint : endpoints) {
        const uint32_t uid = endpoint->sender_uid_;
        if (endpoint->sender_pid_ == pid && ((uid >= 10000 && uid <= 19999) ||
                                           (uid >= 99000 && uid <= 99999))) {
            processes[pid] = {uid, state, adjustment};
            return 0;
        }
    }
    return -ESRCH;
}

// IProcessInfoService
int BinderNode::process_info_transaction(const bf_binder_transaction& tx, Memory& mem, int tid) {
    return answer_host_call(tx, mem, tid, "android.os.IProcessInfoService", [&](AndroidParcelReader& in, AndroidParcelWriter& out) {
        if (tx.code != 1 && tx.code != 2) return false;
        int32_t count = in.read<int32_t>();
        if (count < 0 || count > 4096) throw std::invalid_argument("processinfo count");
        std::vector<int32_t> pids(count);
        for (auto& pid : pids) pid = in.read<int32_t>();
        if (in.read<int32_t>() != count || (tx.code == 2 && in.read<int32_t>() != count))
            throw std::invalid_argument("processinfo output lengths");
        in.finish();
        // API-35 platform.xml grants score queries to media and camera;
        // ordinary apps have no GET_PROCESS_STATE_AND_OOM_SCORE grant.
        if (tx.code == 2 && sender_uid_ != 0 && sender_uid_ != 1000 && sender_uid_ != 1013 && sender_uid_ != 1047) {
            out.write<int32_t>(-1); // EX_SECURITY
            out.ascii_string("Requires GET_PROCESS_STATE_AND_OOM_SCORE");
            out.write<int32_t>(0); // remote stack trace header
            return true;
        }
        out.write<int32_t>(0); // no exception
        out.write(count);
        for (int pid : pids) {
            auto process = domain_->processes.find(pid);
            out.write<int32_t>(process == domain_->processes.end() ? 20 : process->second.state);
        }
        if (tx.code == 2) {
            out.write(count);
            for (int pid : pids) {
                auto process = domain_->processes.find(pid);
                out.write<int32_t>(process == domain_->processes.end() ? -10000 : process->second.adjustment);
            }
        }
        out.write<int32_t>(0); // native IProcessInfoService trailing status
        return true;
    });
}
}
