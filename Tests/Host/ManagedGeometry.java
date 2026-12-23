package org.bifrost.fixture;

import android.app.Activity;
import android.content.res.Configuration;
import android.graphics.Color;
import android.os.Bundle;
import android.os.Handler;
import android.util.DisplayMetrics;
import android.view.Gravity;
import android.view.View;
import android.view.WindowManager;
import android.webkit.ConsoleMessage;
import android.webkit.WebChromeClient;
import android.webkit.WebView;
import android.widget.FrameLayout;

/**
 * Window geometry and an attached WebView, reported from every point an app can
 * read it. The window is red; a magenta 40x40 dp marker sits in each corner of
 * the root view; the WebView fills the root with a green 100 CSS px div at its
 * top-left and a blue one at its bottom-right, so a screenshot shows where the
 * WebView, the root view and the host window edges land. GEOMETRY lines report
 * the Activity and Application resources, Display, WindowMetrics, Configuration,
 * the view tree and the page's own innerWidth/devicePixelRatio.
 */
public final class ManagedGeometry extends Activity {
    private final Handler main = new Handler();
    private FrameLayout root;
    private WebView web;
    private String page = "";

    private static String metrics(DisplayMetrics m) {
        return m.widthPixels + "x" + m.heightPixels + " density=" + m.density + " dpi=" + m.densityDpi;
    }

    private View marker(int gravity) {
        View view = new View(this);
        view.setBackgroundColor(Color.MAGENTA);
        float density = getResources().getDisplayMetrics().density;
        root.addView(view, new FrameLayout.LayoutParams((int) (40 * density), (int) (40 * density), gravity));
        return view;
    }

    private boolean gles1Checked;

    private static void expect(boolean condition, String what) {
        if (!condition) throw new AssertionError("OpenGL ES 1.x OES: " + what);
    }

    // The OES names of OpenGL ES 1.x apps, called as an app does (GLES11Ext, GLES10) against this context: they must change
    // real GL state and not just exist. glDrawTexfOES and glColor4f need an ES 1 context: here they return, and say so on stderr.
    private static void gles1Oes(int width, int height) {
        int[] id = new int[1];
        // A framebuffer made, completed and drawn into through the OES names.
        android.opengl.GLES11Ext.glGenFramebuffersOES(1, id, 0);
        int framebuffer = id[0];
        expect(framebuffer != 0, "framebuffer name");
        expect(!android.opengl.GLES11Ext.glIsFramebufferOES(framebuffer), "framebuffer exists before its first bind");
        android.opengl.GLES11Ext.glBindFramebufferOES(android.opengl.GLES11Ext.GL_FRAMEBUFFER_OES, framebuffer);
        expect(android.opengl.GLES11Ext.glIsFramebufferOES(framebuffer), "bound framebuffer is an object");
        android.opengl.GLES20.glGenTextures(1, id, 0);
        int texture = id[0];
        android.opengl.GLES20.glBindTexture(android.opengl.GLES20.GL_TEXTURE_2D, texture);
        android.opengl.GLES20.glTexImage2D(android.opengl.GLES20.GL_TEXTURE_2D, 0, android.opengl.GLES20.GL_RGBA, 4, 4, 0, android.opengl.GLES20.GL_RGBA, android.opengl.GLES20.GL_UNSIGNED_BYTE, null);
        android.opengl.GLES11Ext.glFramebufferTexture2DOES(android.opengl.GLES11Ext.GL_FRAMEBUFFER_OES, android.opengl.GLES11Ext.GL_COLOR_ATTACHMENT0_OES, android.opengl.GLES20.GL_TEXTURE_2D, texture, 0);
        expect(android.opengl.GLES11Ext.glCheckFramebufferStatusOES(android.opengl.GLES11Ext.GL_FRAMEBUFFER_OES) == android.opengl.GLES11Ext.GL_FRAMEBUFFER_COMPLETE_OES,
                "framebuffer complete");
        android.opengl.GLES20.glViewport(0, 0, 4, 4);
        android.opengl.GLES20.glClearColor(1f, 0f, 0f, 1f);
        android.opengl.GLES20.glClear(android.opengl.GLES20.GL_COLOR_BUFFER_BIT);
        java.nio.ByteBuffer pixel = java.nio.ByteBuffer.allocateDirect(4);
        android.opengl.GLES20.glReadPixels(1, 1, 1, 1, android.opengl.GLES20.GL_RGBA, android.opengl.GLES20.GL_UNSIGNED_BYTE, pixel);
        expect((pixel.get(0) & 0xff) == 255 && pixel.get(1) == 0 && pixel.get(2) == 0, "cleared pixel is red");
        android.opengl.GLES11Ext.glBindFramebufferOES(android.opengl.GLES11Ext.GL_FRAMEBUFFER_OES, 0);
        id[0] = framebuffer;
        android.opengl.GLES11Ext.glDeleteFramebuffersOES(1, id, 0);
        expect(!android.opengl.GLES11Ext.glIsFramebufferOES(framebuffer), "deleted framebuffer is gone");
        android.opengl.GLES20.glViewport(0, 0, width, height);
        // A renderbuffer's storage, read back.
        android.opengl.GLES11Ext.glGenRenderbuffersOES(1, id, 0);
        int renderbuffer = id[0];
        expect(renderbuffer != 0, "renderbuffer name");
        android.opengl.GLES11Ext.glBindRenderbufferOES(android.opengl.GLES11Ext.GL_RENDERBUFFER_OES, renderbuffer);
        android.opengl.GLES11Ext.glRenderbufferStorageOES(android.opengl.GLES11Ext.GL_RENDERBUFFER_OES, android.opengl.GLES11Ext.GL_RGBA4_OES, 8, 6);
        int[] size = new int[2];
        android.opengl.GLES11Ext.glGetRenderbufferParameterivOES(android.opengl.GLES11Ext.GL_RENDERBUFFER_OES, android.opengl.GLES11Ext.GL_RENDERBUFFER_WIDTH_OES, size, 0);
        android.opengl.GLES11Ext.glGetRenderbufferParameterivOES(android.opengl.GLES11Ext.GL_RENDERBUFFER_OES, android.opengl.GLES11Ext.GL_RENDERBUFFER_HEIGHT_OES, size, 1);
        expect(size[0] == 8 && size[1] == 6, "renderbuffer size " + size[0] + "x" + size[1]);
        android.opengl.GLES11Ext.glBindRenderbufferOES(android.opengl.GLES11Ext.GL_RENDERBUFFER_OES, 0);
        id[0] = renderbuffer;
        android.opengl.GLES11Ext.glDeleteRenderbuffersOES(1, id, 0);
        // The blend state the OES names set.
        int[] state = new int[1];
        android.opengl.GLES11Ext.glBlendEquationOES(android.opengl.GLES11Ext.GL_FUNC_SUBTRACT_OES);
        android.opengl.GLES20.glGetIntegerv(android.opengl.GLES20.GL_BLEND_EQUATION_RGB, state, 0);
        expect(state[0] == android.opengl.GLES11Ext.GL_FUNC_SUBTRACT_OES, "blend equation " + state[0]);
        android.opengl.GLES11Ext.glBlendEquationSeparateOES(android.opengl.GLES11Ext.GL_FUNC_REVERSE_SUBTRACT_OES, android.opengl.GLES11Ext.GL_FUNC_ADD_OES);
        android.opengl.GLES20.glGetIntegerv(android.opengl.GLES20.GL_BLEND_EQUATION_RGB, state, 0);
        expect(state[0] == android.opengl.GLES11Ext.GL_FUNC_REVERSE_SUBTRACT_OES, "separate colour equation " + state[0]);
        android.opengl.GLES20.glGetIntegerv(android.opengl.GLES20.GL_BLEND_EQUATION_ALPHA, state, 0);
        expect(state[0] == android.opengl.GLES11Ext.GL_FUNC_ADD_OES, "separate alpha equation " + state[0]);
        android.opengl.GLES11Ext.glBlendFuncSeparateOES(android.opengl.GLES20.GL_ONE, android.opengl.GLES20.GL_ZERO, android.opengl.GLES20.GL_ZERO, android.opengl.GLES20.GL_ONE);
        int[] factors = {android.opengl.GLES20.GL_BLEND_SRC_RGB, android.opengl.GLES20.GL_BLEND_DST_RGB, android.opengl.GLES20.GL_BLEND_SRC_ALPHA, android.opengl.GLES20.GL_BLEND_DST_ALPHA};
        int[] expected = {android.opengl.GLES20.GL_ONE, android.opengl.GLES20.GL_ZERO, android.opengl.GLES20.GL_ZERO, android.opengl.GLES20.GL_ONE};
        for (int i = 0; i < 4; i++) {
            android.opengl.GLES20.glGetIntegerv(factors[i], state, 0);
            expect(state[0] == expected[i], "blend factor " + i + " = " + state[0]);
        }
        android.opengl.GLES11Ext.glBlendEquationOES(android.opengl.GLES11Ext.GL_FUNC_ADD_OES);
        android.opengl.GLES20.glBlendFunc(android.opengl.GLES20.GL_ONE, android.opengl.GLES20.GL_ZERO);
        // No ES 1 context: these return, and the first of them says so on stderr.
        android.opengl.GLES11Ext.glDrawTexfOES(0f, 0f, 0f, 1f, 1f);
        android.opengl.GLES10.glColor4f(1f, 1f, 1f, 1f);
    }

    private static java.nio.ByteBuffer direct(int bytes) {
        return java.nio.ByteBuffer.allocateDirect(bytes).order(java.nio.ByteOrder.nativeOrder());
    }
    private static java.nio.IntBuffer fixed(float... values) {
        java.nio.IntBuffer buffer = direct(values.length * 4).asIntBuffer();
        for (float value : values) buffer.put((int) (value * 65536));
        buffer.position(0);
        return buffer;
    }
    private static void pixel(int x, int y, int red, int green, int blue, String what) {
        java.nio.ByteBuffer p = direct(4);
        android.opengl.GLES10.glReadPixels(x, y, 1, 1, android.opengl.GLES10.GL_RGBA, android.opengl.GLES10.GL_UNSIGNED_BYTE, p);
        int r = p.get(0) & 255, g = p.get(1) & 255, b = p.get(2) & 255;
        expect(Math.abs(r - red) < 10 && Math.abs(g - green) < 10 && Math.abs(b - blue) < 10,
                what + ": pixel " + x + "," + y + " is " + r + "," + g + "," + b + ", not " + red + "," + green + "," + blue);
    }

    // What an OpenGL ES 1 app draws, in a context of its own: each part checked by the pixels it leaves in a 16x16 surface.
    private static void gles1Draws() {
        android.opengl.EGLDisplay display = android.opengl.EGL14.eglGetCurrentDisplay();
        android.opengl.EGLContext before = android.opengl.EGL14.eglGetCurrentContext();
        android.opengl.EGLSurface draw = android.opengl.EGL14.eglGetCurrentSurface(android.opengl.EGL14.EGL_DRAW);
        android.opengl.EGLSurface read = android.opengl.EGL14.eglGetCurrentSurface(android.opengl.EGL14.EGL_READ);
        android.opengl.EGLConfig[] configs = new android.opengl.EGLConfig[1];
        int[] value = new int[1];
        android.opengl.EGL14.eglChooseConfig(display, new int[] {android.opengl.EGL14.EGL_RENDERABLE_TYPE, android.opengl.EGL14.EGL_OPENGL_ES_BIT,
                android.opengl.EGL14.EGL_SURFACE_TYPE, android.opengl.EGL14.EGL_PBUFFER_BIT, android.opengl.EGL14.EGL_RED_SIZE, 8,
                android.opengl.EGL14.EGL_GREEN_SIZE, 8, android.opengl.EGL14.EGL_BLUE_SIZE, 8, android.opengl.EGL14.EGL_NONE}, 0, configs, 0, 1, value, 0);
        expect(value[0] == 1, "an ES 1 config");
        // No version, as GLSurfaceView asks when the app sets none.
        android.opengl.EGLContext context = android.opengl.EGL14.eglCreateContext(display, configs[0], android.opengl.EGL14.EGL_NO_CONTEXT,
                new int[] {android.opengl.EGL14.EGL_NONE}, 0);
        expect(context != android.opengl.EGL14.EGL_NO_CONTEXT, "an ES 1 context, error " + android.opengl.EGL14.eglGetError());
        android.opengl.EGL14.eglQueryContext(display, context, android.opengl.EGL14.EGL_CONTEXT_CLIENT_VERSION, value, 0);
        expect(value[0] == 1, "client version " + value[0]);
        android.opengl.EGLSurface surface = android.opengl.EGL14.eglCreatePbufferSurface(display, configs[0],
                new int[] {android.opengl.EGL14.EGL_WIDTH, 16, android.opengl.EGL14.EGL_HEIGHT, 16, android.opengl.EGL14.EGL_NONE}, 0);
        expect(android.opengl.EGL14.eglMakeCurrent(display, surface, surface, context), "make current");
        try {
            String version = android.opengl.GLES10.glGetString(android.opengl.GLES10.GL_VERSION);
            expect(version.startsWith("OpenGL ES-CM 1.1"), "version " + version);
            expect((" " + android.opengl.GLES10.glGetString(android.opengl.GLES10.GL_EXTENSIONS) + " ").contains(" GL_OES_draw_texture "), "extensions");
            android.opengl.GLES10.glViewport(0, 0, 16, 16);
            android.opengl.GLES10.glClearColorx(0, 0, 0x8000, 0x10000);
            android.opengl.GLES10.glClear(android.opengl.GLES10.GL_COLOR_BUFFER_BIT);
            pixel(8, 8, 0, 0, 128, "fixed-point clear colour");
            android.opengl.GLES10.glMatrixMode(android.opengl.GLES10.GL_PROJECTION);
            android.opengl.GLES10.glOrthof(0f, 16f, 0f, 16f, -1f, 1f);
            android.opengl.GLES10.glMatrixMode(android.opengl.GLES10.GL_MODELVIEW);
            // Fixed-point positions, a matrix of its own, and a colour; then the matrix from before.
            android.opengl.GLES10.glEnableClientState(android.opengl.GLES10.GL_VERTEX_ARRAY);
            android.opengl.GLES10.glVertexPointer(2, android.opengl.GLES10.GL_FIXED, 0, fixed(0, 0, 4, 0, 0, 4, 4, 4));
            android.opengl.GLES10.glPushMatrix();
            android.opengl.GLES10.glTranslatex(8 << 16, 0, 0);
            android.opengl.GLES10.glColor4f(1f, 0f, 0f, 1f);
            android.opengl.GLES10.glDrawArrays(android.opengl.GLES10.GL_TRIANGLE_STRIP, 0, 4);
            android.opengl.GLES10.glPopMatrix();
            android.opengl.GLES10.glColor4x(0, 0x10000, 0, 0x10000);
            java.nio.ShortBuffer indices = direct(8).asShortBuffer();
            indices.put(new short[] {0, 1, 2, 3}).position(0);
            android.opengl.GLES10.glDrawElements(android.opengl.GLES10.GL_TRIANGLE_STRIP, 4, android.opengl.GLES10.GL_UNSIGNED_SHORT, indices);
            pixel(10, 2, 255, 0, 0, "fixed-point array, moved");
            pixel(2, 2, 0, 255, 0, "indexed, with the earlier matrix");
            pixel(6, 2, 0, 0, 128, "between them");
            // The same positions from a buffer object, clipped to their left half.
            int[] id = new int[1];
            android.opengl.GLES11.glGenBuffers(1, id, 0);
            android.opengl.GLES11.glBindBuffer(android.opengl.GLES11.GL_ARRAY_BUFFER, id[0]);
            android.opengl.GLES11.glBufferData(android.opengl.GLES11.GL_ARRAY_BUFFER, 32, fixed(0, 8, 4, 8, 0, 12, 4, 12), android.opengl.GLES11.GL_STATIC_DRAW);
            android.opengl.GLES11.glVertexPointer(2, android.opengl.GLES10.GL_FIXED, 0, 0);
            android.opengl.GLES11.glClipPlanef(android.opengl.GLES11.GL_CLIP_PLANE0, new float[] {-1f, 0f, 0f, 2f}, 0);
            android.opengl.GLES10.glEnable(android.opengl.GLES11.GL_CLIP_PLANE0);
            android.opengl.GLES10.glDrawArrays(android.opengl.GLES10.GL_TRIANGLE_STRIP, 0, 4);
            android.opengl.GLES10.glDisable(android.opengl.GLES11.GL_CLIP_PLANE0);
            android.opengl.GLES11.glBindBuffer(android.opengl.GLES11.GL_ARRAY_BUFFER, 0);
            pixel(1, 10, 0, 255, 0, "fixed-point buffer object");
            pixel(3, 10, 0, 0, 128, "its clipped half");
            // A 2x2 texture, red and green over blue and white, with byte coordinates: its first row is the bottom.
            android.opengl.GLES10.glGenTextures(1, id, 0);
            android.opengl.GLES10.glBindTexture(android.opengl.GLES10.GL_TEXTURE_2D, id[0]);
            android.opengl.GLES10.glTexParameterx(android.opengl.GLES10.GL_TEXTURE_2D, android.opengl.GLES10.GL_TEXTURE_MIN_FILTER, android.opengl.GLES10.GL_NEAREST);
            android.opengl.GLES10.glTexParameterx(android.opengl.GLES10.GL_TEXTURE_2D, android.opengl.GLES10.GL_TEXTURE_MAG_FILTER, android.opengl.GLES10.GL_NEAREST);
            java.nio.IntBuffer texels = direct(16).asIntBuffer();
            texels.put(new int[] {0xffff0000, 0xffffffff, 0xff0000ff, 0xff00ff00}).position(0);
            android.opengl.GLES10.glTexImage2D(android.opengl.GLES10.GL_TEXTURE_2D, 0, android.opengl.GLES10.GL_RGBA, 2, 2, 0,
                    android.opengl.GLES10.GL_RGBA, android.opengl.GLES10.GL_UNSIGNED_BYTE, texels);
            android.opengl.GLES10.glTexEnvx(android.opengl.GLES10.GL_TEXTURE_ENV, android.opengl.GLES10.GL_TEXTURE_ENV_MODE, android.opengl.GLES10.GL_REPLACE);
            android.opengl.GLES10.glEnable(android.opengl.GLES10.GL_TEXTURE_2D);
            android.opengl.GLES10.glEnableClientState(android.opengl.GLES10.GL_TEXTURE_COORD_ARRAY);
            java.nio.ByteBuffer coordinates = direct(8);
            coordinates.put(new byte[] {0, 0, 1, 0, 0, 1, 1, 1}).position(0);
            android.opengl.GLES10.glTexCoordPointer(2, android.opengl.GLES10.GL_BYTE, 0, coordinates);
            android.opengl.GLES10.glVertexPointer(2, android.opengl.GLES10.GL_FIXED, 0, fixed(8, 8, 16, 8, 8, 16, 16, 16));
            android.opengl.GLES10.glDrawArrays(android.opengl.GLES10.GL_TRIANGLE_STRIP, 0, 4);
            pixel(9, 9, 0, 0, 255, "texture's first texel");
            pixel(14, 9, 255, 255, 255, "texture's second");
            pixel(9, 14, 255, 0, 0, "texture's second row");
            // GL_OES_draw_texture: the green texel alone over 4x4 window pixels, and the state from before afterwards.
            android.opengl.GLES11.glTexParameteriv(android.opengl.GLES10.GL_TEXTURE_2D, android.opengl.GLES11Ext.GL_TEXTURE_CROP_RECT_OES, new int[] {1, 1, 1, 1}, 0);
            android.opengl.GLES11Ext.glDrawTexiOES(4, 4, 0, 4, 4);
            pixel(5, 5, 0, 255, 0, "cropped texture");
            pixel(3, 5, 0, 0, 128, "left of it");
            android.opengl.GLES10.glDrawArrays(android.opengl.GLES10.GL_TRIANGLE_STRIP, 0, 4);
            pixel(9, 9, 0, 0, 255, "arrays after it");
            // An ETC1 block of one colour: base 0x88 red, both halves, no modifier worth more than 8.
            java.nio.ByteBuffer block = direct(8);
            block.put(new byte[] {(byte) 0x88, 0, 0, 0, 0, 0, 0, 0}).position(0);
            android.opengl.GLES10.glCompressedTexImage2D(android.opengl.GLES10.GL_TEXTURE_2D, 0, android.opengl.ETC1.ETC1_RGB8_OES, 4, 4, 0, 8, block);
            android.opengl.GLES10.glDrawArrays(android.opengl.GLES10.GL_TRIANGLE_STRIP, 0, 4);
            pixel(12, 12, 0x8a, 2, 2, "ETC1 texture");
            int error = android.opengl.GLES10.glGetError();
            expect(error == 0, "GL error 0x" + Integer.toHexString(error));
        } finally {
            android.opengl.EGL14.eglMakeCurrent(display, draw, read, before);
            android.opengl.EGL14.eglDestroySurface(display, surface);
            android.opengl.EGL14.eglDestroyContext(display, context);
        }
    }

    @Override public void onCreate(Bundle state) {
        super.onCreate(state);
        root = new FrameLayout(this) {
            @Override protected void onSizeChanged(int w, int h, int oldw, int oldh) {
                super.onSizeChanged(w, h, oldw, oldh);
                System.out.println("GEOMETRY root size " + w + "x" + h);
            }
        };
        root.setBackgroundColor(Color.RED);
        web = new WebView(this);
        web.getSettings().setJavaScriptEnabled(true);
        web.setWebChromeClient(new WebChromeClient() {
            @Override public boolean onConsoleMessage(ConsoleMessage message) {
                page = message.message();
                System.out.println("GEOMETRY " + page);
                return true;
            }
        });
        // A GL view as a game has: the sizes its renderer is given.
        android.opengl.GLSurfaceView gl = new android.opengl.GLSurfaceView(this);
        gl.setEGLContextClientVersion(3);
        gl.setRenderer(new android.opengl.GLSurfaceView.Renderer() {
            public void onSurfaceCreated(javax.microedition.khronos.opengles.GL10 g, javax.microedition.khronos.egl.EGLConfig c) { }
            public void onSurfaceChanged(javax.microedition.khronos.opengles.GL10 g, int w, int h) {
                System.out.println("GEOMETRY gl onSurfaceChanged " + w + "x" + h);
                if (!gles1Checked) {
                    gles1Checked = true;
                    gles1Oes(w, h);
                    System.out.println("GEOMETRY gles1-oes ok");
                    gles1Draws();
                    System.out.println("GEOMETRY gles1-draws ok");
                }
            }
            public void onDrawFrame(javax.microedition.khronos.opengles.GL10 g) { }
        });
        root.addView(gl, new FrameLayout.LayoutParams(-1, -1));
        root.addView(web, new FrameLayout.LayoutParams(-1, -1));
        marker(Gravity.TOP | Gravity.LEFT);
        marker(Gravity.TOP | Gravity.RIGHT);
        marker(Gravity.BOTTOM | Gravity.LEFT);
        marker(Gravity.BOTTOM | Gravity.RIGHT);
        setContentView(root);
        web.loadDataWithBaseURL("https://fixture.invalid/",
                "<html><head><meta name=viewport content='width=device-width,initial-scale=1'></head>"
                + "<body style='margin:0;background:#202020'>"
                + "<div style='position:fixed;left:0;top:0;width:100px;height:100px;background:#00ff00'></div>"
                + "<div style='position:fixed;right:0;bottom:0;width:100px;height:100px;background:#0000ff'></div>"
                + "<script>function r(){console.log('page inner=' + innerWidth + 'x' + innerHeight + ' dpr=' + devicePixelRatio"
                + " + ' screen=' + screen.width + 'x' + screen.height);} r(); addEventListener('resize', r);</script>"
                + "</body></html>", "text/html", "utf-8", null);
    }

    private void report(String tag) {
        android.view.Display display = getWindowManager().getDefaultDisplay();
        DisplayMetrics real = new DisplayMetrics(), current = new DisplayMetrics();
        display.getRealMetrics(real);
        display.getMetrics(current);
        Configuration config = getResources().getConfiguration();
        android.graphics.Rect bounds = getWindowManager().getCurrentWindowMetrics().getBounds();
        android.graphics.Rect max = getWindowManager().getMaximumWindowMetrics().getBounds();
        int[] location = new int[2];
        web.getLocationOnScreen(location);
        System.out.println("GEOMETRY " + tag + " activity=" + metrics(getResources().getDisplayMetrics())
                + " application=" + metrics(getApplicationContext().getResources().getDisplayMetrics())
                + " real=" + real.widthPixels + "x" + real.heightPixels + " displayMetrics=" + current.widthPixels + "x" + current.heightPixels
                + " window=" + bounds + " max=" + max
                + " config=" + config.screenWidthDp + "x" + config.screenHeightDp + "dp dpi=" + config.densityDpi
                + " decor=" + getWindow().getDecorView().getWidth() + "x" + getWindow().getDecorView().getHeight()
                + " root=" + root.getWidth() + "x" + root.getHeight()
                + " web=" + web.getWidth() + "x" + web.getHeight() + "@" + location[0] + "," + location[1]
                + " display=" + display.getWidth() + "x" + display.getHeight());
    }

    @Override public void onConfigurationChanged(Configuration config) {
        super.onConfigurationChanged(config);
        report("configuration-changed");
    }

    @Override public void onResume() {
        super.onResume();
        for (int i = 1; i <= 40; i++) main.postDelayed(() -> report("periodic"), i * 1500);
        main.postDelayed(() -> System.out.println("GEOMETRY_READY"), 4000);
        // A run for a person resizing the window can keep it open: BIFROST_GEOMETRY_SECONDS.
        main.postDelayed(this::finish, 1000L * Long.parseLong(System.getProperty("bifrost.geometry.seconds", "14")));
    }
}
