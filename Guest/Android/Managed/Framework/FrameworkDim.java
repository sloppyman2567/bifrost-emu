// The shade behind a GPU window with FLAG_DIM_BEHIND: a black layer over the whole display, directly below the window
// (FrameworkWindows stacks it). It fades to each new darkness and out when its window goes, as Android's
// DimmerAnimationHelper does; a shade that is there or gone at once, a moment before or after its dialog, reads as a flicker.
// It fades on the frame thread, as Android's does outside the app: the main thread is often busy right after a dialog closes.
import android.graphics.Rect;
import android.os.Handler;
import android.os.SystemClock;

final class FrameworkDim {
    private static final int FADE_MS = 200;  // from clear to black (DEFAULT_DIM_ANIM_DURATION_MS); a smaller change takes its share
    private static final int STEP_MS = 16;  // a step repaints the whole layer

    private final FrameworkSurfaces surfaces;
    private final FrameworkSurfaces.Layer layer;
    private final Handler thread;
    private final Runnable step = this::step;
    // Guarded by this, as is every host call on the layer once it can fade.
    private FrameworkDim previous;  // of another size: goes once this one shows as dark
    private int[] pixels;  // held during a fade
    private int shown, from, target;  // alpha, 0 to 255
    private long began;
    private boolean fading, leaving, released;

    // Clear until show(). It takes over from `previous`, if any, at its darkness.
    FrameworkDim(FrameworkSurfaces surfaces, Rect display, FrameworkDim previous) {
        this.surfaces = surfaces;
        this.previous = previous;
        thread = surfaces.frames();
        layer = surfaces.createLayer(display.width(), display.height(), false);
        surfaces.positionLayer(layer, 0, 0);
        if (previous != null) target = previous.target();
    }

    long window() { return layer.window; }
    boolean covers(Rect display) { return layer.width == display.width() && layer.height == display.height(); }
    synchronized int target() { return target; }
    synchronized boolean released() { return released; }

    synchronized void fadeTo(int alpha) {
        if (alpha == target) return;
        from = shown;
        target = alpha;
        began = 0;
    }

    // Its window has a frame and every layer is in its place: starts what fadeTo() asked for.
    synchronized void show() {
        if (previous != null) {
            paint(previous.target());
            previous.release();
            previous = null;
        }
        if (fading || released || shown == target) return;
        fading = true;
        thread.post(step);
    }

    // Fades out and goes.
    synchronized void leave() {
        leaving = true;
        fadeTo(0);
        if (shown == 0) release();
        else show();
    }

    private synchronized void step() {
        if (released) return;
        long now = SystemClock.uptimeMillis();
        if (began == 0) began = now;
        long duration = Math.max(1, (long) FADE_MS * Math.abs(target - from) / 255), elapsed = Math.min(duration, now - began + STEP_MS);
        paint(from + (int) ((target - from) * elapsed / duration));  // a busy host leaves it as it is until the next step
        if (shown != target) {
            thread.postDelayed(step, STEP_MS);
            return;
        }
        fading = false;
        pixels = null;
        if (leaving) release();
    }

    private void paint(int alpha) {
        if (alpha == shown) return;
        if (pixels == null) pixels = new int[layer.width * layer.height];
        if (surfaces.fillLayer(layer, pixels, alpha << 24)) shown = alpha;
    }

    synchronized void release() {
        if (released) return;
        released = true;
        if (previous != null) previous.release();
        surfaces.releaseLayer(layer);
    }
}
