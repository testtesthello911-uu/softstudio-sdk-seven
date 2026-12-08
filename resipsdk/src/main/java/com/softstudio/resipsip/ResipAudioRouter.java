package com.softstudio.resipsip;

import android.bluetooth.BluetoothAdapter;
import android.bluetooth.BluetoothHeadset;
import android.bluetooth.BluetoothProfile;
import android.content.Context;
import android.media.AudioDeviceCallback;
import android.media.AudioDeviceInfo;
import android.media.AudioManager;
import android.os.Build;
import android.os.Handler;
import android.os.Looper;
import android.util.Log;

import java.util.ArrayList;
import java.util.List;
import java.util.concurrent.CopyOnWriteArrayList;

/**
 * Audio routing for a call: EARPIECE / SPEAKER / BLUETOOTH / WIRED (a USB-C
 * headset counts as WIRED). Used by AudioIo for the in-call route, and usable
 * standalone by hosts that drive their own audio.
 *
 * API 31+: AudioManager.setCommunicationDevice() on the matching
 * communication device (BLE headsets included), legacy fallback otherwise.
 * API &lt; 31: Bluetooth SCO is started first and setBluetoothScoOn(true) is
 * applied 600 ms later (500-800 ms: the SCO link needs time to come up --
 * switching SCO on immediately is the classic "no Bluetooth audio" bug).
 * A BluetoothHeadset profile proxy is kept so the route survives headset
 * reconnects (needs BLUETOOTH_CONNECT at runtime on API 31+; if the
 * permission is missing the proxy is skipped and SCO still works).
 * An AudioDeviceCallback reports plug/unplug (wired headset, Bluetooth,
 * USB-C) to listeners; a disappearing route falls back to the earpiece.
 * MODE_IN_COMMUNICATION is set on the first route change and restored on
 * release(). Device proof is the user's phone test only.
 */
public final class ResipAudioRouter {
    public static final int ROUTE_EARPIECE = 0, ROUTE_SPEAKER = 1, ROUTE_BLUETOOTH = 2, ROUTE_WIRED = 3;
    private static final String TAG = "ResipAudioRouter";
    private static final int SCO_DELAY_MS = 600;   /* 500-800 ms, see class doc */

    public interface Listener {
        void onRouteChanged(int route);
        void onDeviceChanged();
    }

    private final Context ctx;
    private final AudioManager am;
    private final Handler main = new Handler(Looper.getMainLooper());
    private final CopyOnWriteArrayList<Listener> listeners = new CopyOnWriteArrayList<>();
    private int route = ROUTE_EARPIECE;
    private int savedMode = AudioManager.MODE_NORMAL;
    private boolean modeSaved;
    private boolean scoStarted;
    private boolean scoOnPending;
    private BluetoothHeadset btHeadset;
    private BluetoothProfile.ServiceListener btListener;
    private AudioDeviceCallback deviceCb;

    public ResipAudioRouter(Context c) {
        ctx = c.getApplicationContext();
        am = (AudioManager) ctx.getSystemService(Context.AUDIO_SERVICE);
        keepBluetoothHeadset();
        registerDeviceCallback();
    }

    public synchronized int getRoute() { return route; }

    public void addListener(Listener l) { if (l != null) listeners.addIfAbsent(l); }
    public void removeListener(Listener l) { listeners.remove(l); }

    /** Earpiece / speaker / Bluetooth / wired. Can be changed during a call. */
    public synchronized void setRoute(int r) {
        if (r < ROUTE_EARPIECE || r > ROUTE_WIRED) r = ROUTE_EARPIECE;
        route = r;
        if (am == null) return;
        try {
            if (!modeSaved) { savedMode = am.getMode(); modeSaved = true; }
            am.setMode(AudioManager.MODE_IN_COMMUNICATION);
            if (Build.VERSION.SDK_INT >= 31) applyModern(r);
            else applyLegacy(r);
        } catch (Throwable t) {
            Log.e(TAG, "setRoute(" + r + ") failed: " + t);
        }
        for (Listener l : listeners) l.onRouteChanged(r);
    }

    /** Routes available right now (from the communication devices / outputs). */
    public List<Integer> availableRoutes() {
        List<Integer> out = new ArrayList<>();
        out.add(ROUTE_EARPIECE);
        out.add(ROUTE_SPEAKER);
        try {
            if (Build.VERSION.SDK_INT >= 31) {
                for (AudioDeviceInfo d : am.getAvailableCommunicationDevices()) {
                    int t = d.getType();
                    if (t == AudioDeviceInfo.TYPE_BLUETOOTH_SCO || t == AudioDeviceInfo.TYPE_BLE_HEADSET) {
                        if (!out.contains(ROUTE_BLUETOOTH)) out.add(ROUTE_BLUETOOTH);
                    } else if (t == AudioDeviceInfo.TYPE_WIRED_HEADSET || t == AudioDeviceInfo.TYPE_WIRED_HEADPHONES
                            || t == AudioDeviceInfo.TYPE_USB_HEADSET || t == AudioDeviceInfo.TYPE_USB_DEVICE) {
                        if (!out.contains(ROUTE_WIRED)) out.add(ROUTE_WIRED);
                    }
                }
            } else if (Build.VERSION.SDK_INT >= 23) {
                for (AudioDeviceInfo d : am.getDevices(AudioManager.GET_DEVICES_OUTPUTS)) {
                    int t = d.getType();
                    if (t == AudioDeviceInfo.TYPE_BLUETOOTH_SCO || t == AudioDeviceInfo.TYPE_BLE_HEADSET) {
                        if (!out.contains(ROUTE_BLUETOOTH)) out.add(ROUTE_BLUETOOTH);
                    } else if (t == AudioDeviceInfo.TYPE_WIRED_HEADSET || t == AudioDeviceInfo.TYPE_WIRED_HEADPHONES
                            || t == AudioDeviceInfo.TYPE_USB_HEADSET || t == AudioDeviceInfo.TYPE_USB_DEVICE) {
                        if (!out.contains(ROUTE_WIRED)) out.add(ROUTE_WIRED);
                    }
                }
            }
        } catch (Throwable t) {
            Log.w(TAG, "availableRoutes: " + t);
        }
        return out;
    }

    /** Stop routing: SCO off, communication device cleared, audio mode restored. */
    public synchronized void release() {
        main.removeCallbacks(scoOnRunnable);
        scoOnPending = false;
        try {
            if (deviceCb != null && Build.VERSION.SDK_INT >= 23) { am.unregisterAudioDeviceCallback(deviceCb); deviceCb = null; }
        } catch (Throwable ignored) { }
        try {
            if (btListener != null) {
                BluetoothAdapter adapter = BluetoothAdapter.getDefaultAdapter();
                if (adapter != null) adapter.closeProfileProxy(BluetoothProfile.HEADSET, btHeadset);
                btListener = null; btHeadset = null;
            }
        } catch (Throwable ignored) { }
        try {
            if (Build.VERSION.SDK_INT >= 31) am.clearCommunicationDevice();
            else {
                if (scoStarted) { am.setBluetoothScoOn(false); am.stopBluetoothSco(); scoStarted = false; }
                am.setSpeakerphoneOn(false);
            }
            if (modeSaved) { am.setMode(savedMode); modeSaved = false; }
        } catch (Throwable ignored) { }
    }

    // ---- internals ----

    private void applyModern(int r) {
        int want;
        if (r == ROUTE_SPEAKER) want = AudioDeviceInfo.TYPE_BUILTIN_SPEAKER;
        else if (r == ROUTE_BLUETOOTH) want = AudioDeviceInfo.TYPE_BLUETOOTH_SCO;
        else if (r == ROUTE_WIRED) want = AudioDeviceInfo.TYPE_WIRED_HEADSET;
        else want = AudioDeviceInfo.TYPE_BUILTIN_EARPIECE;
        boolean ok = false;
        for (AudioDeviceInfo d : am.getAvailableCommunicationDevices()) {
            if (d.getType() == want) { ok = am.setCommunicationDevice(d); break; }
        }
        if (!ok && r == ROUTE_BLUETOOTH) {   // BLE headsets show up as TYPE_BLE_HEADSET
            for (AudioDeviceInfo d : am.getAvailableCommunicationDevices()) {
                if (d.getType() == AudioDeviceInfo.TYPE_BLE_HEADSET) { ok = am.setCommunicationDevice(d); break; }
            }
        }
        if (!ok && r == ROUTE_WIRED) {       // USB-C / wired headphones variants
            for (AudioDeviceInfo d : am.getAvailableCommunicationDevices()) {
                int t = d.getType();
                if (t == AudioDeviceInfo.TYPE_WIRED_HEADPHONES || t == AudioDeviceInfo.TYPE_USB_HEADSET
                        || t == AudioDeviceInfo.TYPE_USB_DEVICE) { ok = am.setCommunicationDevice(d); break; }
            }
        }
        if (!ok) am.clearCommunicationDevice();   // fall back to the system default route
    }

    private void applyLegacy(int r) {
        if (r == ROUTE_BLUETOOTH) {
            am.setSpeakerphoneOn(false);
            if (!scoStarted) { am.startBluetoothSco(); scoStarted = true; }
            if (!scoOnPending) {
                scoOnPending = true;
                main.postDelayed(scoOnRunnable, SCO_DELAY_MS);
            }
        } else {
            main.removeCallbacks(scoOnRunnable);
            scoOnPending = false;
            if (scoStarted) { am.setBluetoothScoOn(false); am.stopBluetoothSco(); scoStarted = false; }
            am.setSpeakerphoneOn(r == ROUTE_SPEAKER);
        }
    }

    private final Runnable scoOnRunnable = new Runnable() {
        @Override public void run() {
            scoOnPending = false;
            try {
                if (route == ROUTE_BLUETOOTH && scoStarted) am.setBluetoothScoOn(true);
            } catch (Throwable t) {
                Log.e(TAG, "SCO on failed: " + t);
            }
        }
    };

    private void keepBluetoothHeadset() {
        try {
            BluetoothAdapter adapter = BluetoothAdapter.getDefaultAdapter();
            if (adapter == null) return;
            btListener = new BluetoothProfile.ServiceListener() {
                @Override public void onServiceConnected(int profile, BluetoothProfile proxy) {
                    if (profile == BluetoothProfile.HEADSET) btHeadset = (BluetoothHeadset) proxy;
                }
                @Override public void onServiceDisconnected(int profile) {
                    if (profile == BluetoothProfile.HEADSET) btHeadset = null;
                }
            };
            adapter.getProfileProxy(ctx, btListener, BluetoothProfile.HEADSET);
        } catch (Throwable t) {
            // No BLUETOOTH_CONNECT runtime permission (API 31+) or no adapter:
            // SCO routing still works without the proxy.
            Log.i(TAG, "BluetoothHeadset proxy unavailable: " + t);
        }
    }

    private void registerDeviceCallback() {
        if (Build.VERSION.SDK_INT < 23) return;
        try {
            deviceCb = new AudioDeviceCallback() {
                @Override public void onAudioDevicesAdded(AudioDeviceInfo[] added) { onDevicesChanged(); }
                @Override public void onAudioDevicesRemoved(AudioDeviceInfo[] removed) { onDevicesChanged(); }
            };
            am.registerAudioDeviceCallback(deviceCb, main);
        } catch (Throwable t) {
            Log.w(TAG, "AudioDeviceCallback not available: " + t);
            deviceCb = null;
        }
    }

    private void onDevicesChanged() {
        for (Listener l : listeners) l.onDeviceChanged();
        // The current route's device vanished: re-apply (falls back to the system default).
        if (route == ROUTE_BLUETOOTH || route == ROUTE_WIRED) {
            List<Integer> avail = availableRoutes();
            if (!avail.contains(route)) setRoute(ROUTE_EARPIECE);
        }
    }
}
