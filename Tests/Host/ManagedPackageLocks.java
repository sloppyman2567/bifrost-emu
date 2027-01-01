package org.bifrost.fixture;

import android.app.Activity;
import android.content.pm.PackageManager;
import android.os.Bundle;
import java.util.concurrent.CountDownLatch;
import java.util.concurrent.TimeUnit;

/**
 * The first questions about Play services, from several threads at once, as Firebase and Google's measurement library ask them in
 * an app's first start. Each needs the package's archive parsed, and the parser asks the permission service.
 */
public class ManagedPackageLocks extends Activity {
    private static final String GMS = "com.google.android.gms";

    private interface Question { void ask(PackageManager manager, int round) throws Exception; }

    @Override protected void onCreate(Bundle state) {
        super.onCreate(state);
        Question[] questions = {
            (manager, round) -> manager.resolveContentProvider("org.bifrost.nobody" + round, 0),
            // A new name each time: PackageManager remembers the answers.
            (manager, round) -> manager.checkPermission("org.bifrost.permission" + round, GMS),
            (manager, round) -> manager.checkPermission("org.bifrost.permission" + round, getPackageName()),
            (manager, round) -> manager.getPackageInfo(GMS, round % 2),
            (manager, round) -> manager.getPermissionInfo("android.permission.INTERNET", 0),
        };
        CountDownLatch start = new CountDownLatch(1), done = new CountDownLatch(questions.length);
        for (int i = 0; i < questions.length; i++) {
            Question question = questions[i];
            Thread thread = new Thread(() -> {
                try {
                    start.await();
                    for (int round = 0; round < 200; round++) question.ask(getPackageManager(), round);
                    done.countDown();
                } catch (Exception error) { error.printStackTrace(); }
            }, "question-" + i);
            thread.setDaemon(true);
            thread.start();
        }
        start.countDown();
        new Thread(() -> {
            try { System.out.println(done.await(40, TimeUnit.SECONDS) ? "PACKAGE_LOCKS_OK" : "PACKAGE_LOCKS_STUCK " + done.getCount()); }
            catch (InterruptedException ignored) { }
            runOnUiThread(this::finish);
        }).start();
    }
}
