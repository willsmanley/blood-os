package dev.willsmanley.blood.androidos;

import android.app.Activity;
import android.app.role.RoleManager;
import android.content.Context;
import android.content.Intent;
import android.net.Uri;
import android.os.Build;
import android.os.Looper;
import android.telecom.Call;
import android.telecom.CallAudioState;
import android.telecom.InCallService;
import android.telecom.TelecomManager;
import android.telecom.VideoProfile;
import java.util.ArrayList;
import java.util.List;
import java.util.Map;
import java.util.concurrent.ConcurrentHashMap;
import java.util.concurrent.CountDownLatch;
import java.util.concurrent.TimeUnit;
import java.util.concurrent.atomic.AtomicLong;

/**
 * Optional generic Android {@link InCallService} bridge forwarding typed call state, audio
 * routing, and call commands between Telecom and Blood's {@code os.Telecom} service.
 */
public class BloodInCallService extends InCallService {
    public static final int REQUEST_CODE_DEFAULT_DIALER = 0x5B02;

    private static final AtomicLong NEXT_CALL_ID = new AtomicLong(1L);
    private static volatile BloodInCallService sInstance;
    private static final Map<String, Call> CALLS_BY_ID = new ConcurrentHashMap<>();
    private static final Map<Call, String> IDS_BY_CALL = new ConcurrentHashMap<>();
    private static final Map<Call, Call.Callback> CALLBACKS_BY_CALL = new ConcurrentHashMap<>();

    private static final Object DIALER_LOCK = new Object();
    private static PendingDialerRequest sPendingDialer;

    private static final class PendingDialerRequest {
        final CountDownLatch latch = new CountDownLatch(1);
        volatile boolean granted;
        volatile boolean cancelled;
        volatile Throwable launchError;
    }

    @Override
    public void onCreate() {
        super.onCreate();
        AndroidOsHost.init(getApplicationContext());
        sInstance = this;
    }

    @Override
    public void onDestroy() {
        if (sInstance == this) {
            sInstance = null;
        }
        for (Map.Entry<Call, Call.Callback> entry : CALLBACKS_BY_CALL.entrySet()) {
            entry.getKey().unregisterCallback(entry.getValue());
        }
        CALLBACKS_BY_CALL.clear();
        CALLS_BY_ID.clear();
        IDS_BY_CALL.clear();
        super.onDestroy();
    }

    @Override
    public void onCallAdded(Call call) {
        super.onCallAdded(call);
        if (call == null) return;
        String id = "call-" + NEXT_CALL_ID.getAndIncrement();
        CALLS_BY_ID.put(id, call);
        IDS_BY_CALL.put(call, id);

        Call.Callback cb = new Call.Callback() {
            @Override
            public void onStateChanged(Call c, int state) {
                emitCallState(id, c);
            }

            @Override
            public void onDetailsChanged(Call c, Call.Details details) {
                emitCallState(id, c);
            }
        };
        CALLBACKS_BY_CALL.put(call, cb);
        call.registerCallback(cb);
        emitCallState(id, call);
    }

    @Override
    public void onCallRemoved(Call call) {
        super.onCallRemoved(call);
        if (call == null) return;
        Call.Callback cb = CALLBACKS_BY_CALL.remove(call);
        if (cb != null) {
            call.unregisterCallback(cb);
        }
        String id = IDS_BY_CALL.remove(call);
        if (id != null) {
            CALLS_BY_ID.remove(id);
            WireCodec.Writer w = new WireCodec.Writer(id.length() + 4);
            w.writeString(id);
            AndroidOsHost.pushEvent(WireCodec.EV_CALL_REMOVED, w.toByteArray());
        }
    }

    @Override
    @SuppressWarnings("deprecation")
    public void onCallAudioStateChanged(CallAudioState audioState) {
        super.onCallAudioStateChanged(audioState);
        if (audioState == null) return;
        AndroidOsHost.pushEvent(WireCodec.EV_CALL_AUDIO, encodeAudioState(audioState));
    }

    public static byte[] handleGetCalls(WireCodec.Reader r) {
        r.finish();
        List<Map.Entry<String, Call>> snapshot = new ArrayList<>(CALLS_BY_ID.entrySet());
        WireCodec.Writer w = new WireCodec.Writer(snapshot.size() * 64 + 4);
        w.writeU32(snapshot.size());
        for (Map.Entry<String, Call> entry : snapshot) {
            writeCallInfo(w, entry.getKey(), entry.getValue());
        }
        return WireCodec.ok(w.toByteArray());
    }

    public static byte[] handleCommand(WireCodec.Reader r) {
        String callId = r.readString();
        int cmdTag = r.readU8();
        int dtmfTone = r.readU8();
        r.finish();

        Call call = CALLS_BY_ID.get(callId);
        if (call == null) {
            throw new IllegalArgumentException("unknown call_id: " + callId);
        }
        switch (cmdTag) {
            case 0: // Answer
                call.answer(VideoProfile.STATE_AUDIO_ONLY);
                break;
            case 1: // Reject
                call.reject(false, null);
                break;
            case 2: // Disconnect
                call.disconnect();
                break;
            case 3: // Hold
                call.hold();
                break;
            case 4: // Unhold
                call.unhold();
                break;
            case 5: // Merge
                List<Call> conferenceable = call.getConferenceableCalls();
                if (conferenceable != null && !conferenceable.isEmpty()) {
                    call.conference(conferenceable.get(0));
                } else {
                    call.mergeConference();
                }
                break;
            case 6: // Swap
                call.swapConference();
                break;
            case 7: // PlayDtmf
                call.playDtmfTone((char) dtmfTone);
                break;
            case 8: // StopDtmf
                call.stopDtmfTone();
                break;
            default:
                throw new IllegalArgumentException("unknown call command tag: " + cmdTag);
        }
        return WireCodec.okEmpty();
    }

    public static byte[] handleSetMuted(WireCodec.Reader r) {
        boolean muted = r.readBool();
        r.finish();
        BloodInCallService svc = sInstance;
        if (svc == null) {
            throw new UnsupportedOperationException("BloodInCallService not bound");
        }
        svc.setMuted(muted);
        return WireCodec.okEmpty();
    }

    @SuppressWarnings("deprecation")
    public static byte[] handleSetAudioRoute(WireCodec.Reader r) {
        int routeMask = r.readU32();
        r.finish();
        BloodInCallService svc = sInstance;
        if (svc == null) {
            throw new UnsupportedOperationException("BloodInCallService not bound");
        }
        svc.setAudioRoute(routeMask);
        return WireCodec.okEmpty();
    }

    @SuppressWarnings("deprecation")
    public static byte[] handleGetAudioState(WireCodec.Reader r) {
        r.finish();
        BloodInCallService svc = sInstance;
        if (svc == null) {
            WireCodec.Writer w = new WireCodec.Writer(9);
            w.writeBool(false);
            w.writeU32(CallAudioState.ROUTE_EARPIECE);
            w.writeU32(CallAudioState.ROUTE_EARPIECE | CallAudioState.ROUTE_SPEAKER);
            return WireCodec.ok(w.toByteArray());
        }
        CallAudioState state = svc.getCallAudioState();
        return WireCodec.ok(encodeAudioState(state));
    }

    public static byte[] handleIsDefaultDialer(Context ctx, WireCodec.Reader r) {
        r.finish();
        return WireCodec.okBool(isDefaultDialer(ctx));
    }

    @SuppressWarnings("deprecation")
    public static byte[] handleRequestDefaultDialer(Context ctx, Activity activity, WireCodec.Reader r) {
        r.finish();
        if (isDefaultDialer(ctx)) {
            return WireCodec.okBool(true);
        }
        if (activity == null) {
            return WireCodec.error(WireCodec.STATUS_NOT_ATTACHED, "no foreground Activity attached");
        }

        final Intent intent;
        if (Build.VERSION.SDK_INT >= 29) {
            RoleManager rm = (RoleManager) ctx.getSystemService(Context.ROLE_SERVICE);
            if (rm == null || !rm.isRoleAvailable(RoleManager.ROLE_DIALER)) {
                return WireCodec.error(WireCodec.STATUS_UNAVAILABLE, "ROLE_DIALER unavailable");
            }
            intent = rm.createRequestRoleIntent(RoleManager.ROLE_DIALER);
        } else {
            intent = new Intent(TelecomManager.ACTION_CHANGE_DEFAULT_DIALER);
            intent.putExtra(TelecomManager.EXTRA_CHANGE_DEFAULT_DIALER_PACKAGE_NAME, ctx.getPackageName());
        }

        PendingDialerRequest req = new PendingDialerRequest();
        PendingDialerRequest previous;
        synchronized (DIALER_LOCK) {
            previous = sPendingDialer;
            sPendingDialer = req;
        }
        if (previous != null) {
            previous.cancelled = true;
            previous.latch.countDown();
        }

        if (Looper.myLooper() == Looper.getMainLooper()) {
            try {
                activity.startActivityForResult(intent, REQUEST_CODE_DEFAULT_DIALER);
            } catch (Throwable t) {
                clearPendingDialer(req);
                return AndroidSystem.mapLaunchError(t);
            }
            return WireCodec.okBool(false);
        }

        activity.runOnUiThread(() -> {
            try {
                activity.startActivityForResult(intent, REQUEST_CODE_DEFAULT_DIALER);
            } catch (Throwable t) {
                req.launchError = t;
                req.latch.countDown();
            }
        });

        try {
            if (!req.latch.await(120, TimeUnit.SECONDS)) {
                return WireCodec.error(WireCodec.STATUS_CANCELLED, "default dialer request timed out");
            }
            if (req.launchError != null) {
                return AndroidSystem.mapLaunchError(req.launchError);
            }
            if (req.cancelled) {
                return WireCodec.error(WireCodec.STATUS_CANCELLED, "default dialer request superseded");
            }
            return WireCodec.okBool(req.granted || isDefaultDialer(ctx));
        } catch (InterruptedException e) {
            Thread.currentThread().interrupt();
            return WireCodec.error(WireCodec.STATUS_CANCELLED, "default dialer request interrupted");
        } finally {
            clearPendingDialer(req);
        }
    }

    public static boolean onActivityResult(int requestCode, int resultCode) {
        if (requestCode != REQUEST_CODE_DEFAULT_DIALER) {
            return false;
        }
        PendingDialerRequest req;
        synchronized (DIALER_LOCK) {
            req = sPendingDialer;
            sPendingDialer = null;
        }
        if (req != null) {
            req.granted = (resultCode == Activity.RESULT_OK);
            req.latch.countDown();
        }
        return true;
    }

    private static void clearPendingDialer(PendingDialerRequest req) {
        synchronized (DIALER_LOCK) {
            if (sPendingDialer == req) {
                sPendingDialer = null;
            }
        }
    }

    private static boolean isDefaultDialer(Context ctx) {
        if (Build.VERSION.SDK_INT >= 29) {
            RoleManager rm = (RoleManager) ctx.getSystemService(Context.ROLE_SERVICE);
            if (rm != null) {
                return rm.isRoleHeld(RoleManager.ROLE_DIALER);
            }
        }
        TelecomManager tm = (TelecomManager) ctx.getSystemService(Context.TELECOM_SERVICE);
        return tm != null && ctx.getPackageName().equals(tm.getDefaultDialerPackage());
    }

    private static void emitCallState(String id, Call call) {
        WireCodec.Writer w = new WireCodec.Writer(64);
        writeCallInfo(w, id, call);
        AndroidOsHost.pushEvent(WireCodec.EV_CALL_STATE, w.toByteArray());
    }

    @SuppressWarnings("deprecation")
    private static void writeCallInfo(WireCodec.Writer w, String id, Call call) {
        Call.Details details = call.getDetails();
        String handle = "";
        String callerName = "";
        int state = Call.STATE_NEW;
        int direction = 2; // Unknown
        long connectTimeMs = 0L;
        boolean isConference = false;
        int capBits = 0;

        if (details != null) {
            Uri uri = details.getHandle();
            if (uri != null) {
                handle = uri.getSchemeSpecificPart();
                if (handle == null) handle = uri.toString();
            }
            if (details.getCallerDisplayName() != null) {
                callerName = details.getCallerDisplayName();
            }
            state = (Build.VERSION.SDK_INT >= 31) ? details.getState() : call.getState();
            if (Build.VERSION.SDK_INT >= 29) {
                int dir = details.getCallDirection();
                if (dir == Call.Details.DIRECTION_INCOMING) {
                    direction = 0;
                } else if (dir == Call.Details.DIRECTION_OUTGOING) {
                    direction = 1;
                }
            }
            connectTimeMs = details.getConnectTimeMillis();
            isConference = details.hasProperty(Call.Details.PROPERTY_CONFERENCE);
            if (details.can(Call.Details.CAPABILITY_HOLD)) capBits |= 1;
            if (details.can(Call.Details.CAPABILITY_MUTE)) capBits |= 2;
            if (details.can(Call.Details.CAPABILITY_MERGE_CONFERENCE)) capBits |= 4;
            if (details.can(Call.Details.CAPABILITY_SWAP_CONFERENCE)) capBits |= 8;
            if (details.can(Call.Details.CAPABILITY_SEPARATE_FROM_CONFERENCE)) capBits |= 16;
        } else {
            state = call.getState();
        }

        w.writeString(id);
        w.writeString(handle);
        w.writeString(callerName);
        w.writeU8(state & 0xFF);
        w.writeU8(direction);
        w.writeI64(connectTimeMs);
        w.writeBool(isConference);
        w.writeU8(capBits);
    }

    private static byte[] encodeAudioState(CallAudioState state) {
        WireCodec.Writer w = new WireCodec.Writer(9);
        if (state == null) {
            w.writeBool(false);
            w.writeU32(CallAudioState.ROUTE_EARPIECE);
            w.writeU32(CallAudioState.ROUTE_EARPIECE | CallAudioState.ROUTE_SPEAKER);
        } else {
            w.writeBool(state.isMuted());
            w.writeU32(state.getRoute());
            w.writeU32(state.getSupportedRouteMask());
        }
        return w.toByteArray();
    }
}
