// Read-only Wi-Fi view of the same virtual host route as ConnectivityService.
// There is no host radio control, configured AP inventory, or scan backend. Wi-Fi and multicast locks are only
// recorded.
import android.content.Context;
import android.content.pm.PackageManager;
import android.net.DhcpInfo;
import android.net.wifi.SupplicantState;
import android.net.wifi.WifiInfo;
import android.net.wifi.WifiManager;
import android.os.IBinder;
import android.os.IInterface;
import android.os.Process;
import java.util.ArrayList;
import java.util.HashMap;
import java.util.List;
import java.util.Map;
import java.util.Objects;
import java.util.function.BooleanSupplier;

final class FrameworkWifi implements FrameworkServices.Call {
    private enum Contract {
        isFeatureSupported, getWifiEnabledState, getConnectionInfo, getDhcpInfo, getVerboseLoggingLevel,
        getScanResults, startScan, setWifiEnabled, registerScanResultsCallback,
        unregisterScanResultsCallback, acquireWifiLock, releaseWifiLock, updateWifiLockWorkSource,
        initializeMulticastFiltering, acquireMulticastLock, releaseMulticastLock, isMulticastEnabled
    }

    @Override public String[] methods() {
        Contract[] values = Contract.values();
        String[] names = new String[values.length];
        for (int i = 0; i < values.length; i++) names[i] = values[i].name();
        return names;
    }

    private final FrameworkPackages packages;
    private final BooleanSupplier online;
    private final Map<IBinder, IBinder.DeathRecipient> scans = new HashMap<>();
    private java.lang.reflect.Constructor<?> scanList;
    // WifiLockManager holds one lock per binder, WifiMulticastLockManager one entry per acquire; both drop a dead
    // owner's. The host's radio and multicast filter are not the guest's, so a held lock changes nothing outside.
    private final Map<IBinder, IBinder.DeathRecipient> wifiLocks = new HashMap<>();
    private final List<Multicaster> multicasters = new ArrayList<>();

    private final class Multicaster implements IBinder.DeathRecipient {
        final IBinder binder;
        final String tag;
        Multicaster(IBinder binder, String tag) { this.binder = binder; this.tag = tag; }
        @Override public void binderDied() {
            synchronized (FrameworkWifi.this) { multicasters.remove(this); }
        }
    }

    FrameworkWifi(FrameworkPackages packages, BooleanSupplier online) {
        this.packages = packages; this.online = online;
    }

    void install(FrameworkServices services) throws Exception {
        // Mainline module builds can relocate this Parcelable's package.
        // Construct the actual interface return type from the provisioned image.
        scanList = Class.forName("android.net.wifi.IWifiManager")
                .getMethod("getScanResults", String.class, String.class).getReturnType()
                .getConstructor(java.util.List.class);
        services.register("wifi", "android.net.wifi.IWifiManager", this);
        // WifiFrameworkInitializer gates construction of the public manager
        // on this feature as well as the Binder entry.
        packages.provideFeature(PackageManager.FEATURE_WIFI);
    }

    private void permission(String name) {
        if (packages.checkPermission(name, Process.myUid(), Context.DEVICE_ID_DEFAULT)
                != PackageManager.PERMISSION_GRANTED) throw new SecurityException(name);
    }

    private void owner(String name) {
        if (packages.packageUid(name) != Process.myUid()) throw new SecurityException("Foreign Wi-Fi package");
    }

    // Remembers `token` until it is released or its process dies; false when it is held already.
    private boolean hold(Map<IBinder, IBinder.DeathRecipient> held, IBinder token) throws Exception {
        if (held.containsKey(token)) return false;
        if (held.size() >= 128) throw new IllegalStateException("Wi-Fi token limit");
        IBinder.DeathRecipient death = () -> {
            synchronized (FrameworkWifi.this) { held.remove(token); }
        };
        token.linkToDeath(death, 0); held.put(token, death);
        return true;
    }

    private static boolean drop(Map<IBinder, IBinder.DeathRecipient> held, IBinder token) {
        IBinder.DeathRecipient death = held.remove(token);
        if (death != null) token.unlinkToDeath(death, 0);
        return death != null;
    }

    // WifiServiceImpl's lock calls, each behind its own permission rather than ACCESS_WIFI_STATE.
    private Object lock(Contract contract, Object[] a) throws Exception {
        String multicast = "android.permission.CHANGE_WIFI_MULTICAST_STATE";
        switch (contract) {
            case acquireWifiLock: {
                Objects.requireNonNull(a[4], "Package name should not be null");
                permission("android.permission.WAKE_LOCK");
                int mode = (Integer) a[1];
                if (mode != WifiManager.WIFI_MODE_FULL && mode != WifiManager.WIFI_MODE_SCAN_ONLY
                        && mode != WifiManager.WIFI_MODE_FULL_HIGH_PERF
                        && mode != WifiManager.WIFI_MODE_FULL_LOW_LATENCY)
                    throw new IllegalArgumentException("lockMode =" + mode);
                return hold(wifiLocks, Objects.requireNonNull((IBinder) a[0], "Wi-Fi lock"));
            }
            case releaseWifiLock:
                permission("android.permission.WAKE_LOCK");
                return drop(wifiLocks, (IBinder) a[0]);
            // Only the system may blame a lock on other apps; there are no battery statistics to move.
            case updateWifiLockWorkSource: permission("android.permission.UPDATE_DEVICE_STATS"); return null;
            case initializeMulticastFiltering: permission(multicast); return null;
            case acquireMulticastLock: {
                permission(multicast);
                if (multicasters.size() >= 128) throw new IllegalStateException("Wi-Fi token limit");
                Multicaster entry = new Multicaster(Objects.requireNonNull((IBinder) a[0], "multicast lock"), (String) a[1]);
                entry.binder.linkToDeath(entry, 0); multicasters.add(entry);
                return null;
            }
            case releaseMulticastLock: {
                permission(multicast);
                for (int i = multicasters.size() - 1; i >= 0; i--) {
                    Multicaster entry = multicasters.get(i);
                    if (entry.binder != a[0] || !Objects.equals(entry.tag, a[1])) continue;
                    entry.binder.unlinkToDeath(entry, 0); multicasters.remove(i);
                    break;
                }
                return null;
            }
            default: throw new AssertionError(contract);
        }
    }

    private WifiInfo connection() throws Exception {
        // Android's defaults redact SSID/BSSID/MAC, network id, RSSI and link
        // speed. Do not manufacture access-point details for an Ethernet route.
        WifiInfo info = WifiInfo.class.getDeclaredConstructor().newInstance();
        WifiInfo.class.getMethod("setSupplicantState", SupplicantState.class)
                .invoke(info, online.getAsBoolean() ? SupplicantState.COMPLETED : SupplicantState.DISCONNECTED);
        WifiInfo.class.getMethod("setMacAddress", String.class).invoke(info, "02:00:00:00:00:00");
        return info;
    }

    @Override public synchronized Object invoke(String method, Object[] a) throws Exception {
        Contract contract;
        try { contract = Contract.valueOf(method); }
        catch (IllegalArgumentException unknown) { throw new UnsupportedOperationException("wifi." + method); }
        // WifiManager queries this while constructing its public manager;
        // Android explicitly makes the logging-level query permission-free.
        if (contract == Contract.getVerboseLoggingLevel) return 0;
        switch (contract) {
            case acquireWifiLock: case releaseWifiLock: case updateWifiLockWorkSource:
            case initializeMulticastFiltering: case acquireMulticastLock: case releaseMulticastLock:
                return lock(contract, a);
            default: break;
        }
        permission("android.permission.ACCESS_WIFI_STATE");
        switch (contract) {
            // The Wi-Fi module asks about one feature id (a bit index) at a time: only
            // WIFI_FEATURE_INFRA (0), no optional radio features.
            case isFeatureSupported: return (Integer) a[0] == 0;
            case getWifiEnabledState: return WifiManager.WIFI_STATE_ENABLED;
            case getConnectionInfo: owner((String) a[0]); return connection();
            case getDhcpInfo: owner((String) a[0]); return new DhcpInfo();
            case getScanResults:
                owner((String) a[0]);
                return scanList.newInstance(new ArrayList<>());
            case startScan:
                owner((String) a[0]); permission("android.permission.CHANGE_WIFI_STATE"); return false;
            case setWifiEnabled:
                owner((String) a[0]); permission("android.permission.CHANGE_WIFI_STATE"); return false;
            case registerScanResultsCallback:
                hold(scans, ((IInterface) Objects.requireNonNull(a[0], "scan callback")).asBinder());
                return null;
            case unregisterScanResultsCallback:
                drop(scans, ((IInterface) Objects.requireNonNull(a[0], "scan callback")).asBinder());
                return null;
            case isMulticastEnabled: return !multicasters.isEmpty();
            default: throw new AssertionError(contract);
        }
    }
}
