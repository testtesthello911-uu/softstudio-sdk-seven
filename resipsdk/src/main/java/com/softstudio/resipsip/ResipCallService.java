package com.softstudio.resipsip;

import android.app.Activity;
import android.app.Notification;
import android.app.NotificationChannel;
import android.app.NotificationManager;
import android.app.Service;
import android.content.Context;
import android.content.Intent;
import android.content.pm.ServiceInfo;
import android.net.ConnectivityManager;
import android.net.Network;
import android.net.NetworkCapabilities;
import android.net.NetworkRequest;
import android.os.Build;
import android.os.Handler;
import android.os.IBinder;
import android.os.Looper;
import android.os.PowerManager;
import android.provider.Settings;
import android.util.Log;

/**
 * Always-on holder for the SIP stack, inside the AAR -- ZERO Firebase:
 * no Firebase / FCM / google-services anywhere in this module (checked by
 * verify_resiprocate_aar.sh). The service keeps the process alive in the
 * foreground, re-REGISTERs on network change (debounced 1 s, via the
 * RegistrationHook the host app sets — reSIProcate has no
 * OsipSip.networkChanged() equivalent, so the app owns the re-REGISTER),
 * and relies on the native UDP keep-alive to hold the registration. The
 * host app must:
 *  - call ResipSip.stackNew()/dumNew(...) itself, then ResipCallService.start(ctx);
 *  - set a RegistrationHook that re-REGISTERs (or the service just keeps
 *    the process alive and re-REGISTER never fires);
 *  - keep the FOREGROUND_SERVICE permission (merged from this library's
 *    manifest) and, on API 34+, the phoneCall/microphone foreground
 *    service types (declared in this library's manifest);
 *  - set stopWithTask=false (already in this library's manifest);
 *  - request the battery-optimisation exemption itself via
 *    requestBatteryExemption(activity) -- a library cannot request it,
 *    and without it Doze can still delay the keep-alive;
 *  - restore the registration itself if the process is killed and the
 *    service restarts (START_STICKY brings the service back, but the
 *    SIP credentials live in the host app, not here).
 * Push is an optional hook only: a host FCM receiver calls
 * onPushReceived(ctx); if a PushHook is set it runs, otherwise the
 * service is simply started. There is no FCM code in this AAR.
 * The notification is deliberately plain (no host Activity is known here).
 */
public class ResipCallService extends Service {
    public static final String ACTION_START = "com.softstudio.resipsip.action.START_CALL_SERVICE";
    public static final String ACTION_STOP = "com.softstudio.resipsip.action.STOP_CALL_SERVICE";
    private static final String TAG = "ResipCallService";
    private static final String CHANNEL_ID = "resipsip-call";
    private static final int NOTIF_ID = 4201;
    private static final int REREG_DELAY_MS = 1000;

    /** Optional push hook, set by the host app. Runs when onPushReceived() is called. */
    public interface PushHook { void onPushWake(Context ctx); }
    private static volatile PushHook pushHook;
    public static void setPushHook(PushHook h) { pushHook = h; }

    /** Re-REGISTER hook, set by the host app. Runs (debounced 1 s) when the network changes. */
    public interface RegistrationHook { void onNetworkChanged(); }
    private static volatile RegistrationHook registrationHook;
    public static void setRegistrationHook(RegistrationHook h) { registrationHook = h; }

    /** Host push receiver (FCM or any other) calls this. No Firebase code lives here. */
    public static void onPushReceived(Context ctx) {
        PushHook h = pushHook;
        if (h != null) { try { h.onPushWake(ctx); } catch (Throwable t) { Log.w(TAG, "PushHook failed: " + t); } }
        else start(ctx);
    }

    public static void start(Context ctx) {
        Intent i = new Intent(ctx, ResipCallService.class);
        i.setAction(ACTION_START);
        if (Build.VERSION.SDK_INT >= 26) ctx.startForegroundService(i);
        else ctx.startService(i);
    }

    public static void stop(Context ctx) {
        ctx.stopService(new Intent(ctx, ResipCallService.class));
    }

    /**
     * Helper the HOST app calls from an Activity: fires the system
     * "ignore battery optimisations" request for this app. Returns true
     * when already exempt or the request was fired, false when it could
     * not be fired (call again from a foreground Activity).
     */
    public static boolean requestBatteryExemption(Activity activity) {
        try {
            PowerManager pm = (PowerManager) activity.getSystemService(Context.POWER_SERVICE);
            if (pm != null && pm.isIgnoringBatteryOptimizations(activity.getPackageName())) return true;
            Intent i = new Intent(Settings.ACTION_REQUEST_IGNORE_BATTERY_OPTIMIZATIONS);
            i.setData(android.net.Uri.parse("package:" + activity.getPackageName()));
            activity.startActivity(i);
            return true;
        } catch (Throwable t) {
            Log.w(TAG, "battery exemption request failed: " + t);
            return false;
        }
    }

    private ConnectivityManager cm;
    private ConnectivityManager.NetworkCallback netCb;
    private final Handler main = new Handler(Looper.getMainLooper());

    private final Runnable rereg = new Runnable() {
        @Override public void run() {
            try {
                RegistrationHook h = registrationHook;
                if (h != null) h.onNetworkChanged();
            } catch (Throwable t) {
                Log.w(TAG, "re-register failed: " + t);
            }
        }
    };

    @Override public void onCreate() {
        super.onCreate();
        createChannel();
        registerNetworkCallback();
    }

    @Override public int onStartCommand(Intent intent, int flags, int startId) {
        if (intent != null && ACTION_STOP.equals(intent.getAction())) {
            stopSelf();
            return START_NOT_STICKY;
        }
        if (!enterForeground()) {
            stopSelf();
            return START_NOT_STICKY;
        }
        return START_STICKY;
    }

    @Override public void onDestroy() {
        main.removeCallbacks(rereg);
        try {
            if (cm != null && netCb != null) cm.unregisterNetworkCallback(netCb);
        } catch (Throwable ignored) { }
        netCb = null;
        try { stopForeground(true); } catch (Throwable ignored) { }
        super.onDestroy();
    }

    @Override public IBinder onBind(Intent intent) { return null; }

    private boolean enterForeground() {
        Notification n = buildNotification();
        try {
            if (Build.VERSION.SDK_INT >= 29) {
                int type = ServiceInfo.FOREGROUND_SERVICE_TYPE_PHONE_CALL;
                if (Build.VERSION.SDK_INT >= 30) type |= ServiceInfo.FOREGROUND_SERVICE_TYPE_MICROPHONE;
                try {
                    startForeground(NOTIF_ID, n, type);
                } catch (SecurityException se) {
                    // The phoneCall type was refused (missing permission on
                    // this device): retry with microphone only, never loop.
                    Log.w(TAG, "phoneCall service type refused, retrying microphone only: " + se);
                    startForeground(NOTIF_ID, n, ServiceInfo.FOREGROUND_SERVICE_TYPE_MICROPHONE);
                }
            } else {
                startForeground(NOTIF_ID, n);
            }
            return true;
        } catch (Throwable t) {
            Log.e(TAG, "startForeground failed: " + t);
            return false;
        }
    }

    private Notification buildNotification() {
        Notification.Builder b;
        if (Build.VERSION.SDK_INT >= 26) b = new Notification.Builder(this, CHANNEL_ID);
        else b = new Notification.Builder(this);
        b.setSmallIcon(android.R.drawable.ic_menu_call)
                .setContentTitle("ResipSip")
                .setContentText("SIP registration active")
                .setOngoing(true);
        if (Build.VERSION.SDK_INT >= 31) b.setForegroundServiceBehavior(Notification.FOREGROUND_SERVICE_IMMEDIATE);
        return b.build();
    }

    private void createChannel() {
        if (Build.VERSION.SDK_INT < 26) return;
        try {
            NotificationManager nm = (NotificationManager) getSystemService(Context.NOTIFICATION_SERVICE);
            if (nm == null) return;
            NotificationChannel ch = new NotificationChannel(CHANNEL_ID, "ResipSip calls",
                    NotificationManager.IMPORTANCE_LOW);
            ch.setShowBadge(false);
            nm.createNotificationChannel(ch);
        } catch (Throwable t) {
            Log.w(TAG, "notification channel failed: " + t);
        }
    }

    private void registerNetworkCallback() {
        try {
            cm = (ConnectivityManager) getSystemService(Context.CONNECTIVITY_SERVICE);
            if (cm == null) return;
            netCb = new ConnectivityManager.NetworkCallback() {
                @Override public void onAvailable(Network n) { poke(); }
                @Override public void onLost(Network n) { poke(); }
                @Override public void onCapabilitiesChanged(Network n, NetworkCapabilities c) { poke(); }
            };
            if (Build.VERSION.SDK_INT >= 24) cm.registerDefaultNetworkCallback(netCb);
            else cm.registerNetworkCallback(new NetworkRequest.Builder()
                    .addCapability(NetworkCapabilities.NET_CAPABILITY_INTERNET).build(), netCb);
        } catch (Throwable t) {
            // No ACCESS_NETWORK_STATE or a restricted device: the service
            // still keeps the process alive; re-REGISTER just won't fire.
            Log.w(TAG, "network callback not available: " + t);
            netCb = null;
        }
    }

    private void poke() {
        main.removeCallbacks(rereg);
        main.postDelayed(rereg, REREG_DELAY_MS);
    }
}
