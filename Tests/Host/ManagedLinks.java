package org.bifrost.fixture;
// A link opened on the desktop comes back to the running app (test_android_package.py plays the desktop), as when a sign-in in the
// browser ends. It reaches the Activity whose intent filter matches; a link no filter matches reaches nothing.
import android.app.Activity;
import android.content.Intent;
import android.os.Bundle;

public class ManagedLinks extends Activity {
    @Override protected void onCreate(Bundle state) {
        super.onCreate(state);
        System.out.println("LINK_CREATED " + getIntent().getData());
        moveTaskToBack(true);
    }

    @Override protected void onNewIntent(Intent intent) {
        System.out.println("LINK_RECEIVED " + intent.getAction() + " " + intent.getData().getQueryParameter("code")
                + " browsable=" + intent.hasCategory(Intent.CATEGORY_BROWSABLE));
        finish();
    }
}
