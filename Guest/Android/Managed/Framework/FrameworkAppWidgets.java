// AppWidgetService ("appwidget"), which SystemServer starts on devices with
// FEATURE_APP_WIDGETS, as phones have; AppWidgetManager.getInstance is null
// without it. There is no home screen here, so no widget is ever bound to a
// provider (Android 15 AppWidgetServiceImpl). Provider enumeration is not
// modelled: AppWidgetProviderInfo parsing from receivers' meta-data is absent,
// so no package is listed as a provider.
import android.content.ComponentName;
import android.content.pm.PackageManager;
import android.os.Process;
import java.util.Objects;

final class FrameworkAppWidgets implements FrameworkServices.Call {
    private enum Contract {
        getAppWidgetIds, getInstalledProvidersForProfile, isRequestPinAppWidgetSupported, notifyProviderInheritance,
        getMaxBitmapMemory, getAppWidgetInfo, getAppWidgetOptions, notifyAppWidgetViewDataChanged,
        requestPinAppWidget
    }

    @Override public String[] methods() {
        Contract[] values = Contract.values();
        String[] names = new String[values.length];
        for (int i = 0; i < values.length; i++) names[i] = values[i].name();
        return names;
    }

    private final FrameworkPackages packages;

    private final FrameworkDisplay displays;

    FrameworkAppWidgets(FrameworkPackages packages, FrameworkDisplay displays) {
        this.packages = packages; this.displays = displays;
    }

    // AppWidgetServiceImpl.SecurityPolicy.enforceCallFromPackage: the package must be the caller's own.
    private void enforceCallFromPackage(String packageName) {
        if (packages.packageUid(packageName) != Process.myUid())
            throw new SecurityException("Package " + packageName + " does not belong to " + Process.myUid());
    }

    void install(FrameworkServices services) throws Exception {
        services.register("appwidget", "com.android.internal.appwidget.IAppWidgetService", this);
        packages.provideFeature(PackageManager.FEATURE_APP_WIDGETS);
    }

    @Override public Object invoke(String method, Object[] a) throws Exception {
        Contract contract;
        try { contract = Contract.valueOf(method); }
        catch (IllegalArgumentException unknown) { throw new UnsupportedOperationException("appwidget." + method); }
        switch (contract) {
            case getAppWidgetIds: {
                ComponentName provider = Objects.requireNonNull((ComponentName) a[0], "provider");
                enforceCallFromPackage(provider.getPackageName());
                return new int[0];
            }
            // (categoryFilter, profileId, packageName): only the user's own profile is an enabled group profile
            // (null otherwise); this profile lists no providers.
            case getInstalledProvidersForProfile: {
                if ((Integer) a[1] != Process.myUid() / 100000) return null;
                enforceCallFromPackage((String) a[2]);
                return Class.forName("android.content.pm.ParceledListSlice")
                        .getConstructor(java.util.List.class).newInstance(new java.util.ArrayList<Object>());
            }
            // AppWidgetServiceImpl.computeMaximumWidgetBitmapMemory: 1.5 screens of 32-bit pixels.
            case getMaxBitmapMemory: {
                int[] metrics = displays.metrics();
                return 6 * metrics[0] * metrics[1];
            }
            // No widget is ever bound, so a widget id finds nothing and has no options.
            case getAppWidgetInfo: enforceCallFromPackage((String) a[0]); return null;
            case getAppWidgetOptions: enforceCallFromPackage((String) a[0]); return android.os.Bundle.EMPTY;
            case notifyAppWidgetViewDataChanged: enforceCallFromPackage((String) a[0]); return null;
            case requestPinAppWidget: return false;
            // ShortcutRequestPinProcessor: pinning needs a default launcher that confirms requests; none exists here.
            case isRequestPinAppWidgetSupported: return false;
            // AppWidgetServiceImpl.notifyProviderInheritance (android-15.0.0_r1): a null array or null
            // entry ends the call, each package must be the caller's own, then the provider lookup finds
            // none here (no provider is modelled), which ends the walk. Nothing is recorded.
            case notifyProviderInheritance: {
                ComponentName[] components = (ComponentName[]) a[0];
                if (components == null) return null;
                for (ComponentName component : components) {
                    if (component == null) return null;
                    enforceCallFromPackage(component.getPackageName());
                }
                return null;
            }
            default: throw new UnsupportedOperationException("appwidget." + method);
        }
    }
}
