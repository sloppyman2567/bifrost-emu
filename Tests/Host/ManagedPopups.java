package org.bifrost.fixture;

import android.app.Activity;
import android.app.Dialog;
import android.graphics.PixelFormat;
import android.os.Bundle;
import android.os.Handler;
import android.view.Gravity;
import android.view.SurfaceView;
import android.view.View;
import android.view.WindowManager;
import android.widget.FrameLayout;
import android.widget.PopupWindow;
import android.widget.TextView;
import java.lang.reflect.Field;
import java.util.List;
import java.util.Map;

/** The order of windows and their SurfaceViews, a tap beside a PopupWindow without focus, and a drop-down inside a dialog. */
public final class ManagedPopups extends Activity {
    private final Handler main = new Handler();
    private TextView background;

    @Override public void onCreate(Bundle state) {
        super.onCreate(state);
        FrameLayout content = new FrameLayout(this);
        background = label("Activity", 0xff1d3557);
        background.setOnClickListener(view -> System.out.println("POPUPS_TAP activity"));
        content.addView(background);
        // Added from top to bottom, so that neither the views' order nor the surfaces' gives the right one by itself.
        SurfaceView top = surface(content, "top", 300);
        top.setZOrderOnTop(true);
        top.getHolder().setFormat(PixelFormat.TRANSLUCENT);
        surface(content, "overlay", 320).setZOrderMediaOverlay(true);
        surface(content, "video", 340);
        surface(content, "video2", 360);
        setContentView(content);
        main.postDelayed(() -> { printOrder("POPUPS_ORDER"); showHint(); }, 1500);
    }

    // Back from Engine.
    @Override protected void onRestart() {
        super.onRestart();
        finish();
    }

    /** A game's Activity as Unity declares it, not hardware accelerated, whose window is a solid picture. */
    public static final class Engine extends Activity {
        @Override public void onCreate(Bundle state) {
            super.onCreate(state);
            FrameLayout content = new FrameLayout(this);
            content.setBackgroundColor(0xff101010);
            SurfaceView top = surface(content, "top", 300);
            top.setZOrderOnTop(true);
            setContentView(content);
            new Handler().postDelayed(() -> startActivity(new android.content.Intent(this, Sheet.class)), 600);
        }

        // The sheet is gone. Nothing covered this Activity, so it only paused.
        private boolean covered;
        @Override protected void onPause() { super.onPause(); covered = true; }
        @Override protected void onResume() { super.onResume(); if (covered) finish(); }
    }

    /** A login window over the game: translucent and drawn on the GPU. */
    public static final class Sheet extends Activity {
        @Override public void onCreate(Bundle state) {
            super.onCreate(state);
            setContentView(label(this, "Log in", 0xff457b9d), new FrameLayout.LayoutParams(300, 200));
            new Handler().postDelayed(() -> { printOrder("POPUPS_SHEET_ORDER"); finish(); }, 1200);
        }
    }

    private TextView label(String text, int color) { return label(this, text, color); }

    private static TextView label(Activity activity, String text, int color) {
        TextView view = new TextView(activity);
        view.setText(text);
        view.setBackgroundColor(color);
        return view;
    }

    private static SurfaceView surface(FrameLayout content, String name, int left) {
        SurfaceView view = new SurfaceView(content.getContext());
        view.setTag(name);
        FrameLayout.LayoutParams params = new FrameLayout.LayoutParams(100, 100);
        params.leftMargin = left;
        params.topMargin = 300;
        content.addView(view, params);
        return view;
    }

    private static Object read(Object target, Class<?> type, String name) throws ReflectiveOperationException {
        Field field = type.getDeclaredField(name);
        field.setAccessible(true);
        return field.get(target);
    }

    // The order the launcher last gave the host, bottom to top.
    private static void printOrder(String marker) {
        try {
            Object windows = read(null, ClassLoader.getSystemClassLoader().loadClass("ManagedLauncher"), "windows");
            Object surfaces = read(windows, windows.getClass(), "surfaces");
            Map<?, ?> entries = (Map<?, ?>) read(surfaces, surfaces.getClass(), "entries");
            StringBuilder order = new StringBuilder();
            for (Object layer : (List<?>) read(windows, windows.getClass(), "stacked")) {
                String name = (Long) layer < 0 ? "picture" : "window";
                for (Map.Entry<?, ?> entry : entries.entrySet())
                    if (read(entry.getValue(), entry.getValue().getClass(), "window").equals(layer))
                        name = (String) ((View) entry.getKey()).getTag();
                order.append(order.length() > 0 ? "," : "").append(name);
            }
            System.out.println(marker + " " + order);
        } catch (ReflectiveOperationException error) {
            throw new IllegalStateException(error);
        }
    }

    private void showHint() {
        TextView hint = label("Hint", 0xff336699);
        hint.setOnClickListener(view -> System.out.println("POPUPS_TAP hint"));
        PopupWindow popup = new PopupWindow(hint, 200, 80);
        popup.showAtLocation(background, Gravity.TOP | Gravity.START, 20, 20);
        main.postDelayed(() -> ManagedDialog.tap(this, background), 800);
        main.postDelayed(() -> ManagedDialog.tap(this, hint), 1300);
        main.postDelayed(() -> { popup.dismiss(); showDropDown(); }, 1800);
    }

    private void showDropDown() {
        Dialog dialog = new Dialog(this, android.R.style.Theme_DeviceDefault_Dialog_NoActionBar);
        FrameLayout content = new FrameLayout(this);
        TextView anchor = label("Anchor", 0xffe63946);
        FrameLayout.LayoutParams params = new FrameLayout.LayoutParams(160, 40);
        params.leftMargin = 30;
        params.topMargin = 20;
        content.addView(anchor, params);
        dialog.setContentView(content);
        dialog.getWindow().setLayout(400, 260);
        dialog.show();
        TextView list = label("Drop-down", 0xff2a9d8f);
        PopupWindow popup = new PopupWindow(list, 160, 100);
        main.postDelayed(() -> popup.showAsDropDown(anchor), 800);
        main.postDelayed(() -> {
            printDropDown(anchor, list);
            WindowManager.LayoutParams moved = dialog.getWindow().getAttributes();
            moved.x = 50;
            moved.y = -40;
            dialog.getWindow().setAttributes(moved);
        }, 1500);
        main.postDelayed(() -> printDropDown(anchor, list), 2200);
        main.postDelayed(() -> {
            popup.dismiss();
            dialog.dismiss();
            startActivity(new android.content.Intent(this, Engine.class));
        }, 2500);
    }

    // How far the list is from the bottom left corner of its anchor.
    private static void printDropDown(View anchor, View list) {
        int[] from = new int[2], to = new int[2];
        anchor.getLocationOnScreen(from);
        list.getLocationOnScreen(to);
        System.out.println("POPUPS_DROPDOWN " + (to[0] - from[0]) + "," + (to[1] - from[1] - anchor.getHeight()));
    }
}
