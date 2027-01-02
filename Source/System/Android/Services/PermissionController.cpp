#include "System/Android/Binder/BinderNode.hpp"
#include "System/Android/Binder/Parcel.hpp"
#include "System/Core/DebugFlags.hpp"
#include <algorithm>
#include <array>
#include <string_view>

namespace arm64emu::yggdrasil {
namespace {
// What Android 15's platform.xml assigns to the media user, which mediaserver runs as.
constexpr std::array<std::string_view, 12> MEDIA_PERMISSIONS = {
    "android.permission.ACCESS_SURFACE_FLINGER", "android.permission.GET_PROCESS_STATE_AND_OOM_SCORE",
    "android.permission.INTERACT_ACROSS_USERS", "android.permission.INTERNET", "android.permission.LOG_FOREGROUND_RESOURCE_USE",
    "android.permission.MODIFY_AUDIO_SETTINGS", "android.permission.PACKAGE_USAGE_STATS",
    "android.permission.REGISTER_MEDIA_RESOURCE_OBSERVER", "android.permission.REGISTER_STATS_PULL_ATOM",
    "android.permission.UPDATE_APP_OPS_STATS", "android.permission.UPDATE_DEVICE_STATS", "android.permission.WAKE_LOCK"};
}
// IPermissionController, through which Android's native services ask whether a caller may do something. libbinder waits for it
// forever (IServiceManager.cpp, checkPermission), and ResourceManagerService does that with its lock held. As in
// ActivityManager.checkComponentPermission, root and system may do everything. What an app's manifest asks for isn't known
// here: an app is refused.
int BinderNode::permission_transaction(const bf_binder_transaction& tx, Memory& mem, int tid) {
    return answer_host_call(tx, mem, tid, "android.os.IPermissionController", [&](AndroidParcelReader& in, AndroidParcelWriter& out) {
        if (tx.code != 1) return false; // checkPermission(permission, pid, uid)
        const std::string permission = in.ascii_string(255);
        in.read<int32_t>();
        const int32_t uid = in.read<int32_t>();
        in.finish();
        const bool granted = uid == 0 || uid == 1000 || (uid == 1013 &&
            std::find(MEDIA_PERMISSIONS.begin(), MEDIA_PERMISSIONS.end(), permission) != MEDIA_PERMISSIONS.end());
        if (sys_dbg().binder_trace) fprintf(stderr, "[binder] permission %s uid=%d: %d\n", permission.c_str(), uid, granted);
        out.write<int32_t>(0); // no exception
        out.write<int32_t>(granted);
        return true;
    });
}
}
