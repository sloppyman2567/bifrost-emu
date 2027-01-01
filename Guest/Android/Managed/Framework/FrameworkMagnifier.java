import java.lang.reflect.Field;
import java.lang.reflect.Method;

// The magnifier over a text field's cursor (android.widget.Magnifier) is a SurfaceControl layer of its own. No
// SurfaceFlinger exists here, so Magnifier.show threw Surface$OutOfResourcesException out of the input dispatch, and
// dragging a cursor ended the app. TextView, WebView and apps all show it through show(float, float, float, float). With
// that method doing nothing, a Magnifier stays as it is before its first show: getPosition is null, and update and dismiss
// have nothing to do. Selecting, its handles and the cursor do not depend on it.
final class FrameworkMagnifier {
    private FrameworkMagnifier() {}

    // What show does instead. Its signature is show's, so the runtime passes the arguments the same way.
    private native void stayAway(float sourceX, float sourceY, float magnifierX, float magnifierY);
    // Gives `method` the native code of `replacement`. False, and nothing changed, if the runtime's ArtMethod is not the one
    // this knows.
    private static native boolean replace(Method replacement, long replacementMethod, Method method, long artMethod);

    // Once for each process, before any app code.
    static void disable() {
        boolean replaced = false;
        try {
            Class<?>[] floats = {float.class, float.class, float.class, float.class};
            Method show = Class.forName("android.widget.Magnifier").getDeclaredMethod("show", floats);
            Method nothing = FrameworkMagnifier.class.getDeclaredMethod("stayAway", floats);
            Field address = Class.forName("java.lang.reflect.Executable").getDeclaredField("artMethod");
            address.setAccessible(true);
            replaced = replace(nothing, address.getLong(nothing), show, address.getLong(show));
        } catch (ReflectiveOperationException | LinkageError absent) {
            System.out.println("APP_MAGNIFIER_ERROR " + absent);
        }
        if (!replaced) System.out.println("APP_MAGNIFIER_UNCHANGED");
    }
}
