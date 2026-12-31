package org.bifrost.fixture;

import android.app.Activity;
import android.content.Context;
import android.content.ContextWrapper;
import android.content.Intent;
import android.os.Bundle;
import android.os.Handler;

/**
 * A splash screen: the launcher Activity starts the main one and finishes at
 * once. The app keeps running in the started Activity, and destroying the
 * splash skips final cleanup of its wrapped (non-ContextImpl) base context.
 */
public final class ManagedSplash extends Activity {
    @Override protected void attachBaseContext(Context base) {
        super.attachBaseContext(new ContextWrapper(base));
    }

    @Override public void onCreate(Bundle state) {
        super.onCreate(state);
        // A data file (OBB) installed beside the app, where Android says to look for it.
        java.io.File[] data = getObbDir().listFiles();
        for (java.io.File file : data == null ? new java.io.File[0] : data) {
            try (java.io.BufferedReader reader = new java.io.BufferedReader(new java.io.FileReader(file))) {
                System.out.println("MANAGED_SPLASH_OBB " + file + " " + reader.readLine());
            } catch (java.io.IOException error) { throw new AssertionError(error); }
        }
        startActivity(new Intent(this, Main.class));
        finish();
        System.out.println("MANAGED_SPLASH_FINISHING");
    }

    @Override public void onDestroy() {
        super.onDestroy();
        System.out.println("MANAGED_SPLASH_DESTROYED");
    }

    public static final class Main extends Activity {
        @Override public void onResume() {
            super.onResume();
            System.out.println("MANAGED_SPLASH_MAIN_RESUMED");
            new Handler().postDelayed(this::finish, 1000);
        }

        @Override public void onDestroy() {
            super.onDestroy();
            System.out.println("MANAGED_SPLASH_MAIN_DESTROYED");
        }
    }
}
