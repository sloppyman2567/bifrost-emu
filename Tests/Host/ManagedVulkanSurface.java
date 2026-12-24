package org.bifrost.fixture;

import android.app.Activity;
import android.graphics.Canvas;
import android.graphics.PixelFormat;
import android.media.Image;
import android.media.ImageReader;
import android.os.Bundle;
import android.view.Surface;
import android.view.SurfaceHolder;
import android.view.SurfaceView;
import java.nio.ByteBuffer;
import java.util.concurrent.CountDownLatch;
import java.util.concurrent.TimeUnit;

/**
 * An app that renders with Vulkan: into an ImageReader, whose pixels are compared, then into a SurfaceView, whose frames go
 * to the window without passing through its buffers. The view then grows, is drawn on again and takes a Canvas frame.
 */
public final class ManagedVulkanSurface extends Activity {
    static final int WIDTH = 96, HEIGHT = 64, FRAMES = 4, VIEW_FRAMES = 60;
    static { System.loadLibrary("vulkansurface"); }

    /** Draws that many frames; see android_vulkan_surface_fixture.c. */
    private static native String render(Surface surface, int frames, boolean mailbox);

    private final CountDownLatch viewReady = new CountDownLatch(1), viewResized = new CountDownLatch(1);
    private SurfaceView view;

    @Override public void onCreate(Bundle state) {
        super.onCreate(state);
        view = new SurfaceView(this);
        view.getHolder().addCallback(new SurfaceHolder.Callback() {
            @Override public void surfaceCreated(SurfaceHolder holder) { viewReady.countDown(); }
            @Override public void surfaceChanged(SurfaceHolder holder, int format, int width, int height) {
                if (width == 480 && height == 360) viewResized.countDown();
            }
            @Override public void surfaceDestroyed(SurfaceHolder holder) {}
        });
        setContentView(view, new android.view.ViewGroup.LayoutParams(320, 240));
        new Thread(this::run, "vulkan-surface").start();
    }

    private static String readFrames() throws Exception {
        int seen = 0;
        String[] answer = new String[1];
        try (ImageReader reader = ImageReader.newInstance(WIDTH, HEIGHT, PixelFormat.RGBA_8888, 3)) {
            Thread renderer = new Thread(() -> answer[0] = render(reader.getSurface(), FRAMES, false), "reader-renderer");
            renderer.start();
            long deadline = System.nanoTime() + 20_000_000_000L;
            while (seen < FRAMES && System.nanoTime() < deadline) {
                try (Image image = reader.acquireNextImage()) {
                    if (image == null) {
                        if (answer[0] != null && answer[0].startsWith("failed")) break;
                        Thread.sleep(2);
                        continue;
                    }
                    Image.Plane plane = image.getPlanes()[0];
                    ByteBuffer pixels = plane.getBuffer();
                    int expected = (16 * (seen + 1)) << 24 | 32 << 16 | 200 << 8 | 255;
                    for (int y = 0; y < HEIGHT; y++)
                        for (int x = 0; x < WIDTH; x++) {
                            int at = y * plane.getRowStride() + x * plane.getPixelStride();
                            int actual = (pixels.get(at) & 255) << 24 | (pixels.get(at + 1) & 255) << 16 | (pixels.get(at + 2) & 255) << 8
                                    | (pixels.get(at + 3) & 255);
                            if (actual != expected) throw new AssertionError("frame " + seen + " pixel " + x + "," + y + " 0x"
                                    + Integer.toHexString(actual) + " expected 0x" + Integer.toHexString(expected));
                        }
                    seen++;
                }
            }
            renderer.join(20000);
        }
        return "frames=" + seen + " " + answer[0];
    }

    private void run() {
        try {
            System.out.println("VULKAN_SURFACE_READER " + readFrames());
            if (!viewReady.await(20, TimeUnit.SECONDS)) throw new AssertionError("no SurfaceView surface");
            SurfaceHolder holder = view.getHolder();
            System.out.println("VULKAN_SURFACE_VIEW " + render(holder.getSurface(), VIEW_FRAMES, false));
            System.out.println("VULKAN_SURFACE_MAILBOX " + render(holder.getSurface(), VIEW_FRAMES, true));
            runOnUiThread(() -> view.setLayoutParams(new android.widget.FrameLayout.LayoutParams(480, 360)));
            if (!viewResized.await(20, TimeUnit.SECONDS)) throw new AssertionError("no surfaceChanged for the new size");
            // The surface is made again at the view's size, as for any app that keeps drawing at the old one.
            String answer = null;
            for (int round = 0; round < 5 && (answer == null || !answer.startsWith("rendered 480x360")); round++) {
                answer = render(holder.getSurface(), FRAMES, false);
                Thread.sleep(200);
            }
            System.out.println("VULKAN_SURFACE_RESIZED " + answer);
            // With the swapchain gone, a Canvas draws pixels into the same view.
            Surface surface = holder.getSurface();
            Canvas canvas = surface.lockCanvas(null);
            canvas.drawColor(0xff204060);
            surface.unlockCanvasAndPost(canvas);
            Thread.sleep(200);
            System.out.println("VULKAN_SURFACE_DONE");
        } catch (Throwable error) {
            error.printStackTrace();
            System.out.println("VULKAN_SURFACE_FAILED " + error);
        }
        runOnUiThread(this::finish);
    }
}
