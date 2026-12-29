package dev.willsmanley.blood.androidos;

import android.app.Activity;
import android.content.Context;
import android.content.Intent;
import java.lang.ref.WeakReference;

/**
 * Central Android host registry and JNI dispatch entry point for Blood's {@code os.android}
 * backend. Pure Java with zero Kotlin or Jetpack dependencies.
 */
public final class AndroidOsHost {
    private static final Object LOCK = new Object();
    private static volatile Context sAppContext;
    private static volatile WeakReference<Activity> sActivityRef = new WeakReference<>(null);
    private static volatile boolean sNativeReady = false;

    private static final AndroidKeystore KEYSTORE = new AndroidKeystore();
    private static final AndroidClipboard CLIPBOARD = new AndroidClipboard();
    private static final AndroidNotifications NOTIFICATIONS = new AndroidNotifications();
    private static final AndroidSystem SYSTEM = new AndroidSystem();
    private static final AndroidBiometrics BIOMETRICS = new AndroidBiometrics();
    private static final AndroidContacts CONTACTS = new AndroidContacts();
    private static final AndroidAudio AUDIO = new AndroidAudio();
    private static final AndroidLocation LOCATION = new AndroidLocation();

    private AndroidOsHost() {}

    /** Initializes application context (safe to call from Application.onCreate or Service.onCreate). */
    public static void init(Context context) {
        if (context == null) return;
        synchronized (LOCK) {
            sAppContext = context.getApplicationContext();
        }
    }

    /** Attaches the active foreground Activity and handles any launch notification deep link. */
    public static void attach(Activity activity) {
        if (activity == null) return;
        synchronized (LOCK) {
            sAppContext = activity.getApplicationContext();
            sActivityRef = new WeakReference<>(activity);
        }
        Intent launchIntent = activity.getIntent();
        if (launchIntent != null) {
            NOTIFICATIONS.handleIntent(launchIntent);
        }
    }

    /** Detaches {@code activity} if it is still the active Activity reference. */
    public static void detach(Activity activity) {
        if (activity == null) return;
        synchronized (LOCK) {
            Activity current = sActivityRef.get();
            if (current == activity) {
                sActivityRef = new WeakReference<>(null);
            }
        }
    }

    /** Marks native JNI callbacks as ready after {@code System.loadLibrary} + {@code register_jni}. */
    public static void markNativeReady() {
        sNativeReady = true;
    }

    public static Context getApplicationContext() {
        return sAppContext;
    }

    public static Activity getActivity() {
        return sActivityRef.get();
    }

    /** Forwards {@code Activity.onNewIntent} so notification deep links reach Blood. */
    public static boolean onNewIntent(Intent intent) {
        return NOTIFICATIONS.handleIntent(intent);
    }

    /** Forwards {@code Activity.onRequestPermissionsResult} to {@link AndroidSystem}. */
    public static boolean onRequestPermissionsResult(
        int requestCode,
        String[] permissions,
        int[] grantResults
    ) {
        return SYSTEM.onRequestPermissionsResult(getActivity(), requestCode, permissions, grantResults);
    }

    /** Forwards {@code Activity.onActivityResult} to {@link AndroidSystem} and {@link BloodInCallService}. */
    public static boolean onActivityResult(int requestCode, int resultCode, Intent data) {
        if (SYSTEM.onActivityResult(sAppContext, requestCode, resultCode, data)) {
            return true;
        }
        return BloodInCallService.onActivityResult(requestCode, resultCode);
    }

    /** Pushes a binary host event frame into the C23 FIFO queue if native library is loaded. */
    public static void pushEvent(int kind, byte[] payload) {
        if (!sNativeReady) {
            try {
                nativePushEvent(kind, payload);
                sNativeReady = true;
            } catch (UnsatisfiedLinkError ignored) {
                // Native library not yet loaded; safe to drop early startup events.
            }
            return;
        }
        nativePushEvent(kind, payload);
    }

    /** Native method registered by {@code blood_android_os_register} in {@code native/android_os_jni.c}. */
    private static native void nativePushEvent(int kind, byte[] payload);

    /**
     * Static JNI dispatch entry point invoked by {@code blood_android_os_invoke}.
     * Always returns a framed envelope {@code [i32_le status][payload bytes...]}.
     */
    public static byte[] dispatch(int opcode, byte[] request) {
        sNativeReady = true;
        Context ctx = sAppContext;
        Activity activity = sActivityRef.get();
        if (ctx == null && activity != null) {
            ctx = activity.getApplicationContext();
            sAppContext = ctx;
        }
        if (ctx == null) {
            return WireCodec.error(WireCodec.STATUS_NOT_ATTACHED, "AndroidOsHost.init/attach not called");
        }
        try {
            WireCodec.Reader reader = new WireCodec.Reader(request);
            switch (opcode) {
                case WireCodec.OP_KEYSTORE_GET:
                    return KEYSTORE.handleGet(ctx, reader);
                case WireCodec.OP_KEYSTORE_PUT:
                    return KEYSTORE.handlePut(ctx, reader);
                case WireCodec.OP_KEYSTORE_DELETE:
                    return KEYSTORE.handleDelete(ctx, reader);

                case WireCodec.OP_CLIPBOARD_GET:
                    return CLIPBOARD.handleGet(ctx, reader);
                case WireCodec.OP_CLIPBOARD_SET:
                    return CLIPBOARD.handleSet(ctx, reader);
                case WireCodec.OP_CLIPBOARD_CLEAR:
                    return CLIPBOARD.handleClear(ctx, reader);

                case WireCodec.OP_NOTIF_CREATE_CHANNEL:
                    return NOTIFICATIONS.handleCreateChannel(ctx, reader);
                case WireCodec.OP_NOTIF_POST:
                    return NOTIFICATIONS.handlePost(ctx, reader);
                case WireCodec.OP_NOTIF_CANCEL:
                    return NOTIFICATIONS.handleCancel(ctx, reader);
                case WireCodec.OP_NOTIF_CANCEL_ALL:
                    return NOTIFICATIONS.handleCancelAll(ctx, reader);

                case WireCodec.OP_SYS_HAPTIC:
                    return SYSTEM.handleHaptic(ctx, reader);
                case WireCodec.OP_SYS_SHARE:
                    return SYSTEM.handleShare(ctx, activity, reader);
                case WireCodec.OP_SYS_OPEN_URL:
                    return SYSTEM.handleOpenUrl(ctx, activity, reader);
                case WireCodec.OP_SYS_PICK_PHOTO:
                    return SYSTEM.handlePickPhoto(ctx, activity, reader);
                case WireCodec.OP_SYS_CHECK_PERMISSION:
                    return SYSTEM.handleCheckPermission(ctx, activity, reader);
                case WireCodec.OP_SYS_REQUEST_PERMISSIONS:
                    return SYSTEM.handleRequestPermissions(activity, reader);
                case WireCodec.OP_SYS_PICK_FILE:
                    return SYSTEM.handlePickFile(ctx, activity, reader);

                case WireCodec.OP_BIO_AVAILABILITY:
                    return BIOMETRICS.handleAvailability(ctx, reader);
                case WireCodec.OP_BIO_AUTHENTICATE:
                    return BIOMETRICS.handleAuthenticate(ctx, activity, reader);

                case WireCodec.OP_CONTACTS_QUERY:
                    return CONTACTS.handleQueryContacts(ctx, reader);
                case WireCodec.OP_CONTACTS_CALL_LOG:
                    return CONTACTS.handleQueryCallLog(ctx, reader);

                case WireCodec.OP_AUDIO_REQUEST_FOCUS:
                    return AUDIO.handleRequestFocus(ctx, reader);
                case WireCodec.OP_AUDIO_ABANDON_FOCUS:
                    return AUDIO.handleAbandonFocus(ctx, reader);
                case WireCodec.OP_AUDIO_LIST_DEVICES:
                    return AUDIO.handleListDevices(ctx, reader);
                case WireCodec.OP_AUDIO_ACTIVE_ROUTE:
                    return AUDIO.handleActiveRoute(ctx, reader);
                case WireCodec.OP_AUDIO_SET_ROUTE:
                    return AUDIO.handleSetRoute(ctx, reader);

                case WireCodec.OP_LOC_PERMISSION_STATE:
                    return LOCATION.handlePermissionState(ctx, reader);
                case WireCodec.OP_LOC_CURRENT:
                    return LOCATION.handleCurrentLocation(ctx, reader);

                case WireCodec.OP_TELECOM_GET_CALLS:
                    return BloodInCallService.handleGetCalls(reader);
                case WireCodec.OP_TELECOM_COMMAND:
                    return BloodInCallService.handleCommand(reader);
                case WireCodec.OP_TELECOM_SET_MUTED:
                    return BloodInCallService.handleSetMuted(reader);
                case WireCodec.OP_TELECOM_SET_AUDIO_ROUTE:
                    return BloodInCallService.handleSetAudioRoute(reader);
                case WireCodec.OP_TELECOM_GET_AUDIO_STATE:
                    return BloodInCallService.handleGetAudioState(reader);
                case WireCodec.OP_TELECOM_IS_DEFAULT_DIALER:
                    return BloodInCallService.handleIsDefaultDialer(ctx, reader);
                case WireCodec.OP_TELECOM_REQUEST_DEFAULT_DIALER:
                    return BloodInCallService.handleRequestDefaultDialer(ctx, activity, reader);

                default:
                    return WireCodec.error(WireCodec.STATUS_UNAVAILABLE, "unknown opcode: " + opcode);
            }
        } catch (SecurityException e) {
            return WireCodec.error(WireCodec.STATUS_PERMISSION_DENIED, e.getMessage());
        } catch (IllegalArgumentException e) {
            return WireCodec.error(WireCodec.STATUS_INVALID_ARG, e.getMessage());
        } catch (UnsupportedOperationException e) {
            return WireCodec.error(WireCodec.STATUS_UNAVAILABLE, e.getMessage());
        } catch (Throwable t) {
            String msg = t.getMessage();
            return WireCodec.error(
                WireCodec.STATUS_HOST_ERROR,
                (msg == null || msg.isEmpty()) ? t.getClass().getSimpleName() : msg
            );
        }
    }
}
