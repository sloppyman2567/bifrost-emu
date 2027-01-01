package org.bifrost.fixture;

import android.app.Activity;
import android.app.AlarmManager;
import android.app.PendingIntent;
import android.content.BroadcastReceiver;
import android.content.Context;
import android.content.Intent;
import android.content.IntentFilter;
import android.os.Bundle;

/** An alarm app: setAlarmClock, the next alarm it reports, cancelling one, and the one that rings. */
public final class ManagedAlarmClock extends Activity {
    private static final String RING = "org.bifrost.fixture.RING";

    private PendingIntent ring(int id) {
        return PendingIntent.getBroadcast(this, id, new Intent(RING).setPackage(getPackageName()).putExtra("id", id),
                PendingIntent.FLAG_IMMUTABLE);
    }

    @Override public void onCreate(Bundle state) {
        super.onCreate(state);
        AlarmManager alarms = getSystemService(AlarmManager.class);
        long now = System.currentTimeMillis(), soon = now + 6000, later = now + 3600000;
        registerReceiver(new BroadcastReceiver() {
            @Override public void onReceive(Context context, Intent intent) {
                System.out.println("ALARM_CLOCK_RANG " + intent.getIntExtra("id", -1) + " early="
                        + (System.currentTimeMillis() < soon) + " next=" + alarms.getNextAlarmClock());
                finish();
            }
        }, new IntentFilter(RING), Context.RECEIVER_NOT_EXPORTED);
        alarms.setAlarmClock(new AlarmManager.AlarmClockInfo(later, null), ring(1));
        alarms.setAlarmClock(new AlarmManager.AlarmClockInfo(soon, null), ring(2));
        boolean first = alarms.getNextAlarmClock().getTriggerTime() == soon;
        alarms.cancel(ring(1));
        System.out.println("ALARM_CLOCK_SET first=" + first);
    }
}
