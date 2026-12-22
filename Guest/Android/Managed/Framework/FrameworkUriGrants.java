// UriGrantsManagerService ("uri_grants", android.app.IUriGrantsManager) for a session that keeps no grants: a file the user
// picks (FrameworkDesktopFiles) is readable while the app runs, and nothing outlives it. An app may persist such a grant and
// sees it listed until it ends, as after a device lost the file. ContentResolver calls the service without a null
// check, so an app that lists its saved folders (Firefox, before a download) ended without it. Other reads are empty, and taking
// or releasing a grant fails as Android 15's service fails for one that was never given.
import android.content.Intent;
import android.os.Process;
import java.util.ArrayList;
import java.util.List;
import java.util.Objects;

final class FrameworkUriGrants implements FrameworkServices.Call {
    private enum Contract {
        clearGrantedUriPermissions, getGrantedUriPermissions, getUriPermissions, releasePersistableUriPermission,
        takePersistableUriPermission
    }

    @Override public String[] methods() {
        Contract[] values = Contract.values();
        String[] names = new String[values.length];
        for (int i = 0; i < values.length; i++) names[i] = values[i].name();
        return names;
    }

    private final FrameworkPackages packages;
    private final java.util.Map<android.net.Uri, Long> persisted = new java.util.LinkedHashMap<>();  // the time it was taken

    FrameworkUriGrants(FrameworkPackages packages) { this.packages = packages; }

    void install(FrameworkServices services) throws Exception {
        services.register("uri_grants", "android.app.IUriGrantsManager", this);
    }

    // ActivityManagerInternal.enforceCallingPermission: these belong to the system, and no app here holds them.
    private static SecurityException denied(String method, String permission) {
        return new SecurityException("Permission Denial: " + method + " requires android.permission." + permission);
    }

    // (uri, modeFlags, toPackage, userId): acting for another package is the system's, and only read and write persist.
    private static void checkPersistable(String method, Object[] a) {
        if (a[2] != null) throw denied(method, "FORCE_PERSISTABLE_URI_PERMISSIONS");
        int flags = (Integer) a[1], allowed = Intent.FLAG_GRANT_READ_URI_PERMISSION | Intent.FLAG_GRANT_WRITE_URI_PERMISSION;
        if ((flags & ~allowed) != 0)
            throw new IllegalArgumentException("Requested flags 0x" + Integer.toHexString(flags) + ", but only 0x"
                    + Integer.toHexString(allowed) + " are allowed");
    }

    @Override public synchronized Object invoke(String method, Object[] a) throws Exception {
        Contract contract;
        try { contract = Contract.valueOf(method); }
        catch (IllegalArgumentException unknown) { throw new UnsupportedOperationException("uri_grants." + method); }
        switch (contract) {
            case getUriPermissions:  // (packageName, incoming, persistedOnly)
                if (packages.packageUid(Objects.requireNonNull((String) a[0], "packageName")) != Process.myUid())
                    throw new SecurityException("Package " + a[0] + " does not belong to calling UID " + Process.myUid());
                List<Object> grants = new ArrayList<>();
                if ((Boolean) a[1])
                    for (java.util.Map.Entry<android.net.Uri, Long> grant : persisted.entrySet())
                        grants.add(Class.forName("android.content.UriPermission")
                                .getConstructor(android.net.Uri.class, int.class, long.class)
                                .newInstance(grant.getKey(), Intent.FLAG_GRANT_READ_URI_PERMISSION, grant.getValue()));
                return Class.forName("android.content.pm.ParceledListSlice")
                        .getConstructor(List.class).newInstance(grants);
            case takePersistableUriPermission:
                checkPersistable(method, a);
                if (FrameworkDesktopFiles.holds((android.net.Uri) a[0])) {
                    persisted.put((android.net.Uri) a[0], System.currentTimeMillis());
                    return null;
                }
                throw new SecurityException("No persistable permission grants found for UID " + Process.myUid()
                        + " and Uri " + a[0]);
            case releasePersistableUriPermission:
                checkPersistable(method, a);
                if (persisted.remove((android.net.Uri) a[0]) != null) return null;
                throw new SecurityException("No permission grants found for UID " + Process.myUid() + " and Uri " + a[0]);
            case getGrantedUriPermissions: throw denied(method, "GET_APP_GRANTED_URI_PERMISSIONS");
            case clearGrantedUriPermissions: throw denied(method, "CLEAR_APP_GRANTED_URI_PERMISSIONS");
            default: throw new UnsupportedOperationException("uri_grants." + method);
        }
    }
}
