package com.softstudio.resipsip;

import java.util.concurrent.ConcurrentHashMap;
import java.util.concurrent.CopyOnWriteArrayList;

/**
 * Presence / BLF manager: subscribes to contacts and reports their state.
 * States (ResipSip "PRESENCE &lt;target&gt; &lt;state&gt;" event text):
 * "pending" (1xx), "active" (200 OK), "open" / "closed" (NOTIFY with PIDF
 * &lt;basic&gt;), "busy" / "ringing" / "idle" (NOTIFY with dialog-info
 * &lt;state&gt;), "message-waiting" / "no-message" (NOTIFY with
 * message-summary, MWI), "terminated" (NOTIFY Subscription-State:
 * terminated, or unsubscribe confirmed), "failed" (4xx/5xx/6xx or no
 * answer). Subscriptions are keyed by the subscription id
 * ResipSip.presenceSubscribe() returns. The engine refreshes nothing
 * automatically — call refresh() before the expiry, or re-subscribe.
 * 401/407 is retried automatically once the DUM has a credential (call
 * ResipSip.dumSetCredential() with the REGISTER credentials first).
 * The SIP status code is NOT carried in the native event string, so the
 * listener gets target + state + sid only (unlike oSIP, which also
 * reports the code).
 */
public final class PresenceManager {
    public interface Listener {
        /** target = the subscribed URI, state = one of the states above, sid = subscription id. */
        void onPresenceChanged(String target, String state, int sid);
    }

    /** Event types for subscribe(): presence (PIDF), dialog (BLF), message-summary (MWI). */
    public static final String EVENT_PRESENCE = "presence";
    public static final String EVENT_DIALOG = "dialog";
    public static final String EVENT_MESSAGE_SUMMARY = "message-summary";

    private final long dumHandle;
    private final CopyOnWriteArrayList<Listener> listeners = new CopyOnWriteArrayList<>();
    private final ConcurrentHashMap<Integer, String> targetBySid = new ConcurrentHashMap<>();

    public PresenceManager(long dumHandle) {
        this.dumHandle = dumHandle;
        ResipSip.addListener(new ResipSip.Listener() {
            @Override public void onEvent(String event) { onEventString(event); }
        });
    }

    public void addListener(Listener l) { if (l != null) listeners.addIfAbsent(l); }
    public void removeListener(Listener l) { listeners.remove(l); }

    /** Subscribe to a contact (full URI, e.g. "sip:bob@127.0.0.1"). Returns the
     *  subscription id (>0), or negative on error. eventType is one of
     *  EVENT_PRESENCE / EVENT_DIALOG / EVENT_MESSAGE_SUMMARY. */
    public int subscribe(String targetUri, String eventType) {
        return subscribe(targetUri, eventType, 3600);
    }

    public int subscribe(String targetUri, String eventType, int expiresSecs) {
        int sid = ResipSip.presenceSubscribe(dumHandle, targetUri, eventType, expiresSecs);
        if (sid > 0) targetBySid.put(sid, targetUri);
        return sid;
    }

    /** Manual refresh of a subscription (by subscription id). 0 = sent, -2 = unknown id. */
    public int refresh(int sid) {
        return refresh(sid, 3600);
    }

    public int refresh(int sid, int expiresSecs) {
        if (!targetBySid.containsKey(sid)) return -2;
        return ResipSip.presenceRefresh(dumHandle, sid, expiresSecs);
    }

    /** Unsubscribe (by subscription id). 0 = sent, -2 = unknown id. */
    public int unsubscribe(int sid) {
        if (!targetBySid.containsKey(sid)) return -2;
        int rc = ResipSip.presenceUnsubscribe(dumHandle, sid);
        if (rc == 0) targetBySid.remove(sid);
        return rc;
    }

    public String targetFor(int sid) { return targetBySid.get(sid); }

    private void onEventString(String event) {
        if (event == null || !event.startsWith("PRESENCE ")) return;
        // "PRESENCE <target> <state>"
        String rest = event.substring("PRESENCE ".length());
        int sp = rest.lastIndexOf(' ');
        if (sp <= 0) return;
        String target = rest.substring(0, sp);
        String state = rest.substring(sp + 1);
        int sid = -1;
        for (Integer k : targetBySid.keySet()) {
            String t = targetBySid.get(k);
            if (t != null && !t.isEmpty() &&
                    (target.equals(t) || target.contains(t) || t.contains(target))) {
                sid = k;
                break;
            }
        }
        if ("terminated".equals(state) || "failed".equals(state)) {
            if (sid > 0) targetBySid.remove(sid);
        }
        for (Listener l : listeners) l.onPresenceChanged(target, state, sid);
    }
}
