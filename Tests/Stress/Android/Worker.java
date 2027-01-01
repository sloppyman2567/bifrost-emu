package org.bifrost.stress;

import android.app.Service;
import android.content.Intent;
import android.os.Binder;
import android.os.IBinder;

/** The app's service, which checks the order of its own callbacks. */
public final class Worker extends Service {
    static boolean up;
    private boolean bound;

    @Override public void onCreate() {
        super.onCreate();
        Stress.event("service.onCreate");
        if (up) Stress.broken("the service was created twice");
        up = true;
    }
    @Override public int onStartCommand(Intent intent, int flags, int startId) {
        Stress.event("service.onStartCommand");
        return START_NOT_STICKY;
    }
    @Override public IBinder onBind(Intent intent) {
        Stress.event("service.onBind");
        if (bound) Stress.broken("the service got onBind twice");
        bound = true;
        return new Binder();
    }
    @Override public boolean onUnbind(Intent intent) {
        Stress.event("service.onUnbind");
        if (!bound) Stress.broken("the service got onUnbind without onBind");
        return false;
    }
    @Override public void onDestroy() {
        super.onDestroy();
        Stress.event("service.onDestroy");
        up = false;
    }
}
