package org.bifrost.stress;

import android.app.Activity;
import android.app.Dialog;
import android.content.Intent;
import android.content.pm.ActivityInfo;
import android.graphics.Canvas;
import android.os.Bundle;
import android.view.Gravity;
import android.view.MotionEvent;
import android.view.SurfaceHolder;
import android.view.SurfaceView;
import android.view.View;
import android.view.WindowManager;
import android.widget.FrameLayout;
import android.widget.PopupWindow;
import java.util.ArrayList;
import java.util.List;
import java.util.TreeMap;

/** One screen of the test app. It checks the order of its own callbacks and shows the windows its Model.Page has. */
public class Screen extends Activity implements SurfaceHolder.Callback {
    public static final class Home extends Screen {}
    public static final class Opaque extends Screen {}
    public static final class Handles extends Screen {}   // declares configChanges, drawn in software as an engine's Activity
    public static final class Clear extends Screen {}     // a see-through theme
    public static final class Floating extends Screen {}  // a dialog's theme

    static final Class<?>[] KINDS = {Home.class, Opaque.class, Handles.class, Clear.class, Floating.class};
    static final TreeMap<Integer, Screen> live = new TreeMap<>();  // the newest instance of each that is not destroyed

    private static final int NEW = 0, CREATED = 1, STARTED = 2, RESUMED = 3, PAUSED = 4, STOPPED = 5, RESTARTED = 6, DESTROYED = 7;
    private static final String[] NAMES = {"new", "created", "started", "resumed", "paused", "stopped", "restarted", "destroyed"};
    int state = NEW, id, note, intents;
    final List<Integer> results = new ArrayList<>();
    boolean surfaceUp;
    FrameLayout content;
    private SurfaceView surface;
    private boolean saved;

    boolean active() { return state == RESUMED; }
    boolean paused() { return state == PAUSED || state == STARTED; }
    boolean down() { return state == STOPPED; }
    boolean hasSurface() { return surface != null; }

    private void enter(String callback, int next, int... from) {
        boolean right = false;
        for (int each : from) right |= each == state;
        Stress.event("s" + id + "." + callback);
        if (!right) Stress.broken("s" + id + " got " + callback + " while " + NAMES[state]);
        state = next;
    }

    private Model.Page page() {
        for (Model.Page page : Stress.model.stack) if (page.id == id) return page;
        return null;
    }

    @Override public void onCreate(Bundle state) {
        id = getIntent().getIntExtra("id", 0);
        super.onCreate(state);
        enter("onCreate" + (state != null ? "(state)" : ""), CREATED, NEW);
        live.put(id, this);
        if (state != null) {
            note = state.getInt("note");
            intents = state.getInt("intents");
            results.addAll(state.getIntegerArrayList("results"));
        } else {
            int turn = getIntent().getIntExtra("turn", this instanceof Home ? Model.LANDSCAPE : Model.ANY);
            if (turn != Model.ANY) turn(turn);
        }
        content = new FrameLayout(this);
        content.setBackgroundColor(0xff000000 | 0x203040 + id * 0x112233 & 0xffffff);
        content.setOnTouchListener((view, event) -> tapped("s" + id, event));
        if (getIntent().getBooleanExtra("surface", false)) {
            surface = new SurfaceView(this);
            surface.getHolder().addCallback(this);
            FrameLayout.LayoutParams place = new FrameLayout.LayoutParams(120, 90, Gravity.BOTTOM | Gravity.END);
            content.addView(surface, place);
        }
        if (this instanceof Floating) setContentView(content, new FrameLayout.LayoutParams(400, 300));
        else setContentView(content);
        // A new instance shows the windows the old one had, once its own is there.
        content.addOnAttachStateChangeListener(new View.OnAttachStateChangeListener() {
            @Override public void onViewAttachedToWindow(View view) { view.post(() -> openPanes()); }
            @Override public void onViewDetachedFromWindow(View view) {}
        });
    }

    void turn(int turn) {
        setRequestedOrientation(turn == Model.LANDSCAPE ? ActivityInfo.SCREEN_ORIENTATION_LANDSCAPE
                : turn == Model.PORTRAIT ? ActivityInfo.SCREEN_ORIENTATION_PORTRAIT : ActivityInfo.SCREEN_ORIENTATION_UNSPECIFIED);
    }

    @Override protected void onStart() { super.onStart(); enter("onStart", STARTED, CREATED, RESTARTED); saved = false; }
    @Override protected void onRestart() { super.onRestart(); enter("onRestart", RESTARTED, STOPPED); }
    private static boolean running;
    @Override protected void onResume() {
        super.onResume();
        enter("onResume", RESUMED, STARTED, PAUSED);
        if (running) return;
        running = true;
        new Thread(new Stress(getApplicationContext(), plan()), "stress").start();
    }

    /** From `am start --es plan` on a device, from the app's files in Asgard. */
    private String plan() {
        String plan = getIntent().getStringExtra("plan");
        if (plan != null) return plan.replace(';', '\n');
        try (java.util.Scanner file = new java.util.Scanner(new java.io.File(getFilesDir(), "plan"))) {
            return file.useDelimiter("\\A").next();
        } catch (java.io.IOException error) { throw new IllegalStateException(error); }
    }

    @Override protected void onPause() { super.onPause(); enter("onPause", PAUSED, RESUMED); }
    @Override protected void onStop() {
        super.onStop();
        enter("onStop", STOPPED, PAUSED, STARTED);
        // ActivityThread.callActivityOnStop: the state is saved right after, unless the screen is finishing.
        if (!isFinishing()) content.post(() -> {
            if (!saved && state == STOPPED) Stress.broken("s" + id + " stopped without onSaveInstanceState");
        });
    }

    @Override protected void onSaveInstanceState(Bundle out) {
        super.onSaveInstanceState(out);
        Stress.event("s" + id + ".onSaveInstanceState");
        if (state != STOPPED) Stress.broken("s" + id + " got onSaveInstanceState while " + NAMES[state]);
        saved = true;
        out.putInt("note", note);
        out.putInt("intents", intents);
        out.putIntegerArrayList("results", new ArrayList<>(results));
    }

    @Override protected void onDestroy() {
        super.onDestroy();
        enter("onDestroy", DESTROYED, STOPPED, CREATED);
        if (live.get(id) == this) live.remove(id);
        // Half of the screens leave their windows to Android, which closes them (WindowManagerGlobal.closeAll).
        Model.Page page = page();
        for (Model.Pane pane : page != null ? page.panes : closing) {
            if (id % 2 == 0) dismiss(pane);
            pane.window = null;
            pane.content = null;
        }
    }

    List<Model.Pane> closing = new ArrayList<>();  // what it had open when it finished

    @Override protected void onNewIntent(Intent intent) {
        super.onNewIntent(intent);
        Stress.event("s" + id + ".onNewIntent");
        if (state != PAUSED && state != STARTED) Stress.broken("s" + id + " got onNewIntent while " + NAMES[state]);
        intents++;
    }

    @Override protected void onActivityResult(int request, int result, Intent data) {
        super.onActivityResult(request, result, data);
        Stress.event("s" + id + ".onActivityResult");
        if (state != PAUSED && state != STARTED) Stress.broken("s" + id + " got onActivityResult while " + NAMES[state]);
        results.add(data == null ? result : data.getIntExtra("value", -1));
    }

    private static boolean tapped(String name, MotionEvent event) {
        if (event.getActionMasked() == MotionEvent.ACTION_UP) Stress.taps.merge(name, 1, Integer::sum);
        return true;
    }

    void openPanes() {
        Model.Page page = page();
        if (page == null || isFinishing() || state == DESTROYED || content.getWindowToken() == null) return;
        for (Model.Pane pane : new ArrayList<>(page.panes)) if (pane.window == null) open(pane);
    }

    private void open(Model.Pane pane) {
        View view = new View(this);
        view.setBackgroundColor(0xff000000 | 0x804020 + pane.id * 0x051505 & 0xffffff);
        view.setOnTouchListener((each, event) -> tapped(pane.name(), event));
        if (pane.popup()) {
            View parent = pane.over != null ? pane.over.content : content;
            if (parent == null || parent.getWindowToken() == null) {  // the dialog's window comes with its first layout
                content.post(this::openPanes);
                return;
            }
            PopupWindow popup = new PopupWindow(view, 160, 120, pane.kind == Model.MENU);
            popup.setOnDismissListener(() -> Stress.event(pane.name() + ".dismissed"));
            popup.showAtLocation(parent, Gravity.TOP | Gravity.START, pane.x, pane.y);
            pane.window = popup;
        } else {
            Dialog dialog = new Dialog(this, android.R.style.Theme_DeviceDefault_Dialog_NoActionBar);
            dialog.setContentView(view, new FrameLayout.LayoutParams(260, 200));
            dialog.setCanceledOnTouchOutside(pane.kind == Model.CANCELED_OUTSIDE);
            WindowManager.LayoutParams place = dialog.getWindow().getAttributes();
            place.gravity = Gravity.TOP | Gravity.START;
            place.x = pane.x;
            place.y = pane.y;
            if (pane.kind == Model.PASSIVE) place.flags |= WindowManager.LayoutParams.FLAG_NOT_FOCUSABLE;
            dialog.getWindow().setAttributes(place);
            dialog.setOnDismissListener(each -> Stress.event(pane.name() + ".dismissed"));
            dialog.show();
            pane.window = dialog;
        }
        pane.content = view;
    }

    static void dismiss(Model.Pane pane) {
        if (pane.window instanceof Dialog) ((Dialog) pane.window).dismiss();
        else if (pane.window != null) ((PopupWindow) pane.window).dismiss();
    }

    @Override public void surfaceCreated(SurfaceHolder holder) {
        if (surfaceUp) Stress.broken("s" + id + " got surfaceCreated twice");
        surfaceUp = true;
        Canvas canvas = holder.lockCanvas();
        if (canvas == null) { Stress.broken("s" + id + " got a surface that can't be drawn on"); return; }
        canvas.drawColor(0xffcc3333);
        holder.unlockCanvasAndPost(canvas);
    }
    @Override public void surfaceChanged(SurfaceHolder holder, int format, int width, int height) {
        if (!surfaceUp) Stress.broken("s" + id + " got surfaceChanged without a surface");
    }
    @Override public void surfaceDestroyed(SurfaceHolder holder) {
        if (!surfaceUp) Stress.broken("s" + id + " got surfaceDestroyed without a surface");
        surfaceUp = false;
    }
}
