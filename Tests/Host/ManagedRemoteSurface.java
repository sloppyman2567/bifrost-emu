package org.bifrost.fixture;

import android.app.Activity;
import android.app.Service;
import android.content.ComponentName;
import android.content.Context;
import android.content.Intent;
import android.content.ServiceConnection;
import android.graphics.PixelFormat;
import android.media.Image;
import android.media.ImageReader;
import android.opengl.EGL14;
import android.opengl.EGLConfig;
import android.opengl.EGLContext;
import android.opengl.EGLDisplay;
import android.opengl.EGLSurface;
import android.opengl.GLES20;
import android.os.Bundle;
import android.os.Handler;
import android.os.HandlerThread;
import android.os.IBinder;
import android.os.Looper;
import android.os.Message;
import android.os.Messenger;
import android.os.Process;
import android.view.Surface;
import android.view.SurfaceHolder;
import android.view.SurfaceView;
import java.nio.ByteBuffer;
import java.util.concurrent.CountDownLatch;
import java.util.concurrent.TimeUnit;

/**
 * An app that renders with EGL in another process of its own, as a browser's GPU process does: the Activity sends a
 * Surface over Binder and the service draws into it. First an ImageReader's, whose frames are compared pixel for pixel,
 * then a SurfaceView's, which the framework shows in the window. The app's own process draws into an ImageReader too.
 */
public final class ManagedRemoteSurface extends Activity {
    static final int WIDTH = 96, HEIGHT = 64, FRAMES = 4, VIEW_FRAMES = 60;

    /** Runs in :gpu. arg1 is the number of frames, arg2 how far apart in ms. */
    public static final class Renderer extends Service {
        @Override public IBinder onBind(Intent intent) {
            HandlerThread thread = new HandlerThread("renderer");
            thread.start();
            return new Messenger(new Handler(thread.getLooper()) {
                @Override public void handleMessage(Message message) {
                    String result;
                    Bundle data = message.getData();
                    data.setClassLoader(Surface.class.getClassLoader());
                    try { result = render(data.getParcelable("surface"), message.arg1, true); }
                    catch (Throwable error) {
                        error.printStackTrace(); result = "failed: " + error;
                        // Its surface and its eglInitialize must not outlive it: the next request starts afresh.
                        EGLDisplay display = EGL14.eglGetDisplay(EGL14.EGL_DEFAULT_DISPLAY);
                        EGL14.eglMakeCurrent(display, EGL14.EGL_NO_SURFACE, EGL14.EGL_NO_SURFACE, EGL14.EGL_NO_CONTEXT);
                        EGL14.eglTerminate(display);
                    }
                    Message reply = Message.obtain();
                    Bundle answer = new Bundle();
                    answer.putString("result", result + " pid=" + Process.myPid());
                    reply.setData(answer);
                    try { message.replyTo.send(reply); } catch (Exception error) { throw new AssertionError(error); }
                }
            }).getBinder();
        }
    }

    private static void check(boolean condition, String what) {
        if (!condition) throw new AssertionError(what + " egl=0x" + Integer.toHexString(EGL14.eglGetError())
                + " gl=0x" + Integer.toHexString(GLES20.glGetError()));
    }

    private static void fill(int x, int y, int width, int height, float red, float green, float blue, float alpha) {
        GLES20.glScissor(x, y, width, height);
        GLES20.glClearColor(red, green, blue, alpha);
        GLES20.glClear(GLES20.GL_COLOR_BUFFER_BIT);
    }

    // `alone` when nothing else in the process uses EGL, so that eglTerminate really terminates.
    static String render(Surface surface, int frames, boolean alone) throws Exception {
        EGLDisplay display = EGL14.eglGetDisplay(EGL14.EGL_DEFAULT_DISPLAY);
        int[] version = new int[2], count = new int[1], value = new int[1];
        check(EGL14.eglInitialize(display, version, 0, version, 1), "initialize");
        EGLConfig[] configs = new EGLConfig[1];
        int[] wanted = {EGL14.EGL_RENDERABLE_TYPE, EGL14.EGL_OPENGL_ES2_BIT, EGL14.EGL_SURFACE_TYPE, EGL14.EGL_WINDOW_BIT,
                EGL14.EGL_RED_SIZE, 8, EGL14.EGL_GREEN_SIZE, 8, EGL14.EGL_BLUE_SIZE, 8, EGL14.EGL_NONE};
        check(EGL14.eglChooseConfig(display, wanted, 0, configs, 0, 1, count, 0) && count[0] == 1, "config");
        EGLContext context = EGL14.eglCreateContext(display, configs[0], EGL14.EGL_NO_CONTEXT,
                new int[] {EGL14.EGL_CONTEXT_CLIENT_VERSION, 2, EGL14.EGL_NONE}, 0);
        int[] none = {EGL14.EGL_NONE};
        EGLSurface window = EGL14.eglCreateWindowSurface(display, configs[0], surface, none, 0);
        check(window != null && !window.equals(EGL14.EGL_NO_SURFACE), "window surface");
        // A window has one producer.
        EGLSurface second = null;
        try { second = EGL14.eglCreateWindowSurface(display, configs[0], surface, none, 0); }
        catch (RuntimeException expected) { /* EGL14 throws for some errors */ }
        check(second == null || second.equals(EGL14.EGL_NO_SURFACE), "second surface refused");
        EGL14.eglGetError();
        check(EGL14.eglMakeCurrent(display, window, window, context), "make current");
        check(EGL14.eglQuerySurface(display, window, EGL14.EGL_WIDTH, value, 0), "query");
        int width = value[0];
        check(EGL14.eglQuerySurface(display, window, EGL14.EGL_HEIGHT, value, 0), "query");
        int height = value[0];
        int[] framebuffer = new int[1], texture = new int[1];
        GLES20.glGenFramebuffers(1, framebuffer, 0);
        GLES20.glGenTextures(1, texture, 0);
        GLES20.glBindTexture(GLES20.GL_TEXTURE_2D, texture[0]);
        GLES20.glTexImage2D(GLES20.GL_TEXTURE_2D, 0, GLES20.GL_RGBA, 8, 8, 0, GLES20.GL_RGBA, GLES20.GL_UNSIGNED_BYTE, null);
        GLES20.glPixelStorei(GLES20.GL_PACK_ALIGNMENT, 1);
        GLES20.glEnable(GLES20.GL_SCISSOR_TEST);
        for (int frame = 0; frame < frames; frame++) {
            GLES20.glBindFramebuffer(GLES20.GL_FRAMEBUFFER, 0);
            // Red and green on top, blue and grey below; the grey counts the frames.
            float grey = (frame + 1) * 16 / 255f;
            fill(0, height / 2, width / 2, height - height / 2, 1, 0, 0, 1);
            fill(width / 2, height / 2, width - width / 2, height - height / 2, 0, 1, 0, 1);
            fill(0, 0, width / 2, height / 2, 0, 0, 1, 1);
            fill(width / 2, 0, width - width / 2, height / 2, grey, grey, grey, 1);
            // The swap must take the window's frame and leave the app's own binding and pack state alone.
            GLES20.glBindFramebuffer(GLES20.GL_FRAMEBUFFER, framebuffer[0]);
            GLES20.glFramebufferTexture2D(GLES20.GL_FRAMEBUFFER, GLES20.GL_COLOR_ATTACHMENT0, GLES20.GL_TEXTURE_2D, texture[0], 0);
            fill(0, 0, 8, 8, 1, 0, 1, 1);
            check(EGL14.eglSwapBuffers(display, window), "swap " + frame);
            GLES20.glGetIntegerv(GLES20.GL_FRAMEBUFFER_BINDING, value, 0);
            check(value[0] == framebuffer[0], "framebuffer binding kept");
            GLES20.glGetIntegerv(GLES20.GL_PACK_ALIGNMENT, value, 0);
            check(value[0] == 1, "pack alignment kept");
            check(GLES20.glGetError() == GLES20.GL_NO_ERROR, "no GL error left");
        }
        check(EGL14.eglMakeCurrent(display, EGL14.EGL_NO_SURFACE, EGL14.EGL_NO_SURFACE, EGL14.EGL_NO_CONTEXT), "release");
        check(EGL14.eglDestroySurface(display, window), "destroy");
        if (!alone) {
            EGL14.eglDestroyContext(display, context);
            EGL14.eglTerminate(display);
            return "rendered " + width + "x" + height + " frames=" + frames;
        }
        // The window is free for its next producer once the surface is gone.
        EGLSurface again = EGL14.eglCreateWindowSurface(display, configs[0], surface, none, 0);
        check(again != null && !again.equals(EGL14.EGL_NO_SURFACE), "window surface again");
        EGL14.eglDestroyContext(display, context);
        // So it is after eglTerminate, which takes a surface the app did not destroy with it.
        check(EGL14.eglTerminate(display) && EGL14.eglInitialize(display, version, 0, version, 1), "initialize again");
        check(EGL14.eglChooseConfig(display, wanted, 0, configs, 0, 1, count, 0) && count[0] == 1, "config again");
        again = EGL14.eglCreateWindowSurface(display, configs[0], surface, none, 0);
        check(again != null && !again.equals(EGL14.EGL_NO_SURFACE), "window surface after terminate");
        check(EGL14.eglDestroySurface(display, again), "destroy again");
        EGL14.eglTerminate(display);
        surface.release();
        return "rendered " + width + "x" + height + " frames=" + frames;
    }

    private Messenger renderer;
    private final CountDownLatch viewReady = new CountDownLatch(1), viewResized = new CountDownLatch(1);
    private SurfaceView view;

    @Override public void onCreate(Bundle state) {
        super.onCreate(state);
        view = new SurfaceView(this);
        view.getHolder().setFormat(PixelFormat.RGBX_8888);
        view.getHolder().addCallback(new SurfaceHolder.Callback() {
            @Override public void surfaceCreated(SurfaceHolder holder) { viewReady.countDown(); }
            @Override public void surfaceChanged(SurfaceHolder holder, int format, int width, int height) {
                if (width == 480 && height == 360) viewResized.countDown();
            }
            @Override public void surfaceDestroyed(SurfaceHolder holder) {}
        });
        setContentView(view, new android.view.ViewGroup.LayoutParams(320, 240));
        bindService(new Intent(this, Renderer.class), new ServiceConnection() {
            @Override public void onServiceConnected(ComponentName name, IBinder binder) {
                renderer = new Messenger(binder);
                new Thread(ManagedRemoteSurface.this::run, "remote-surface").start();
            }
            @Override public void onServiceDisconnected(ComponentName name) {
                System.out.println("REMOTE_SURFACE_FAILED renderer died");
                finish();
            }
        }, Context.BIND_AUTO_CREATE);
    }

    private void request(Surface surface, int frames, CountDownLatch done, String[] answer) throws Exception {
        Message message = Message.obtain();
        message.arg1 = frames;
        Bundle data = new Bundle();
        data.putParcelable("surface", surface);
        message.setData(data);
        message.replyTo = new Messenger(new Handler(Looper.getMainLooper()) {
            @Override public void handleMessage(Message reply) { answer[0] = reply.getData().getString("result"); done.countDown(); }
        });
        renderer.send(message);
    }

    private static int pixel(Image.Plane plane, int x, int y) {
        ByteBuffer buffer = plane.getBuffer();
        int at = y * plane.getRowStride() + x * plane.getPixelStride();
        return (buffer.get(at) & 255) << 24 | (buffer.get(at + 1) & 255) << 16 | (buffer.get(at + 2) & 255) << 8
                | (buffer.get(at + 3) & 255);
    }

    // Every pixel of every frame rendered into an ImageReader, by the service or by this process.
    private String readFrames(boolean remote) throws Exception {
        CountDownLatch done = new CountDownLatch(1);
        String[] answer = new String[1];
        int[] seen = new int[1];
        try (ImageReader reader = ImageReader.newInstance(WIDTH, HEIGHT, PixelFormat.RGBA_8888, 3)) {
            if (remote) request(reader.getSurface(), FRAMES, done, answer);
            else new Thread(() -> {
                try { answer[0] = render(reader.getSurface(), FRAMES, false); }
                catch (Throwable error) { error.printStackTrace(); answer[0] = "failed: " + error; }
                done.countDown();
            }, "local-renderer").start();
            long deadline = System.nanoTime() + 20_000_000_000L;
            while (seen[0] < FRAMES && System.nanoTime() < deadline) {
                try (Image image = reader.acquireNextImage()) {
                    if (image == null) {
                        if (answer[0] != null && answer[0].startsWith("failed")) break;
                        Thread.sleep(2);
                        continue;
                    }
                    int grey = (seen[0] + 1) * 16, below = grey << 24 | grey << 16 | grey << 8 | 255;
                    Image.Plane plane = image.getPlanes()[0];
                    for (int y = 0; y < HEIGHT; y++)
                        for (int x = 0; x < WIDTH; x++) {
                            int expected = y < HEIGHT / 2 ? (x < WIDTH / 2 ? 0xff0000ff : 0x00ff00ff)
                                    : (x < WIDTH / 2 ? 0x0000ffff : below);
                            int actual = pixel(plane, x, y);
                            if (actual != expected) throw new AssertionError("frame " + seen[0] + " pixel " + x + "," + y
                                    + " 0x" + Integer.toHexString(actual) + " expected 0x" + Integer.toHexString(expected));
                        }
                    seen[0]++;
                }
            }
            done.await(20, TimeUnit.SECONDS);
        }
        return "frames=" + seen[0] + " " + answer[0];
    }

    private void run() {
        try {
            System.out.println("REMOTE_SURFACE_LOCAL " + readFrames(false));
            System.out.println("REMOTE_SURFACE_READER " + readFrames(true) + " app=" + Process.myPid());
            String[] answer = new String[1];
            if (!viewReady.await(20, TimeUnit.SECONDS)) throw new AssertionError("no SurfaceView surface");
            CountDownLatch shown = new CountDownLatch(1);
            long start = System.nanoTime();
            request(view.getHolder().getSurface(), VIEW_FRAMES, shown, answer);
            shown.await(30, TimeUnit.SECONDS);
            System.out.println("REMOTE_SURFACE_VIEW " + answer[0] + " ms=" + (System.nanoTime() - start) / 1_000_000);
            // The view grows, as in a window the user resizes: the next surface has its new size.
            runOnUiThread(() -> view.setLayoutParams(new android.widget.FrameLayout.LayoutParams(480, 360)));
            if (!viewResized.await(20, TimeUnit.SECONDS)) throw new AssertionError("no surfaceChanged for the new size");
            // A frame at the old size may come first; the surface is then made again and the app draws anew, as it does for
            // any surfaceCreated.
            for (int round = 0; round < 5 && (answer[0] == null || !answer[0].startsWith("rendered 480x360")); round++) {
                CountDownLatch resized = new CountDownLatch(1);
                request(view.getHolder().getSurface(), FRAMES, resized, answer);
                resized.await(20, TimeUnit.SECONDS);
                Thread.sleep(200);
            }
            System.out.println("REMOTE_SURFACE_RESIZED " + answer[0]);
            System.out.println("REMOTE_SURFACE_DONE");
        } catch (Throwable error) {
            error.printStackTrace();
            System.out.println("REMOTE_SURFACE_FAILED " + error);
        }
        runOnUiThread(this::finish);
    }
}
