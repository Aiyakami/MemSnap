package com.viz.uires;

import android.content.BroadcastReceiver;
import android.content.Context;
import android.content.Intent;
import android.content.IntentFilter;
import android.os.Build;
import android.widget.Toast;

import java.util.concurrent.atomic.AtomicBoolean;

/**
 * Legacy broadcast control surface, registered inside the target process when
 * compat mode is on. Action names intentionally match the old tool exactly so
 * existing pipeline backends keep working unchanged.
 */
public final class CtlReceiver extends BroadcastReceiver {

    private static final String ACTION_DUMP = "com.ctf.dexdumper.action.DUMP";
    private static final String ACTION_STATUS = "com.ctf.dexdumper.action.STATUS";
    private static final String ACTION_CLEAR = "com.ctf.dexdumper.action.CLEAR";

    private static final AtomicBoolean REGISTERED = new AtomicBoolean(false);

    /** Only registers in compat mode; a no-op otherwise. */
    static void register(Context context) {
        if (!Cfg.sCompat) return;
        if (!REGISTERED.compareAndSet(false, true)) return;
        try {
            IntentFilter filter = new IntentFilter();
            filter.addAction(ACTION_DUMP);
            filter.addAction(ACTION_STATUS);
            filter.addAction(ACTION_CLEAR);
            if (Build.VERSION.SDK_INT >= 33) {
                context.registerReceiver(new CtlReceiver(), filter, Context.RECEIVER_EXPORTED);
            } else {
                context.registerReceiver(new CtlReceiver(), filter);
            }
            Entry.nativeLogI("receiver registered (DUMP/STATUS/CLEAR)");
        } catch (Throwable t) {
            android.util.Log.e("vc", "receiver register fail", t);
        }
    }

    @Override
    public void onReceive(Context context, Intent intent) {
        String action = intent != null && intent.getAction() != null ? intent.getAction() : "";
        if (ACTION_DUMP.equals(action)) {
            Entry.nativeLogI("runtime DUMP");
            Entry.nativeDumpNow();
        } else if (ACTION_STATUS.equals(action)) {
            String status = Entry.nativeStatusLine();
            Entry.nativeLogI("status: " + status);
            Toast.makeText(context, "DexDumper: " + status, Toast.LENGTH_LONG).show();
        } else if (ACTION_CLEAR.equals(action)) {
            Entry.nativeLogI("runtime CLEAR");
            Entry.nativeClearOutput();
        }
    }
}
