package dev.willsmanley.blood.androidos;

import android.app.Activity;
import android.app.KeyguardManager;
import android.content.Context;
import android.content.pm.PackageManager;
import android.hardware.biometrics.BiometricManager;
import android.hardware.biometrics.BiometricPrompt;
import android.os.Build;
import android.os.CancellationSignal;
import android.os.Looper;
import java.lang.reflect.Method;
import java.util.concurrent.CountDownLatch;
import java.util.concurrent.Executor;
import java.util.concurrent.TimeUnit;
import java.util.concurrent.atomic.AtomicReference;

/**
 * Pure-Java Android {@link BiometricPrompt} and {@link BiometricManager} shim (API 28+).
 *
 * <p>Note: {@link #handleAuthenticate} performs UI-level biometric confirmation (no
 * {@link BiometricPrompt.CryptoObject} key-unlock binding). On API 30+, strong biometrics
 * ({@link BiometricManager.Authenticators#BIOMETRIC_STRONG}) are enforced explicitly.
 */
public final class AndroidBiometrics {
    @SuppressWarnings("deprecation")
    public byte[] handleAvailability(Context ctx, WireCodec.Reader r) {
        boolean allowDeviceCredential = r.readBool();
        r.finish();

        int tag;
        if (Build.VERSION.SDK_INT >= 30) {
            BiometricManager bm = ctx.getSystemService(BiometricManager.class);
            if (bm == null) {
                tag = 5; // Unsupported
            } else {
                int authenticators = BiometricManager.Authenticators.BIOMETRIC_STRONG;
                if (allowDeviceCredential) {
                    authenticators |= BiometricManager.Authenticators.DEVICE_CREDENTIAL;
                }
                tag = mapBiometricManagerStatus(bm.canAuthenticate(authenticators));
            }
        } else if (Build.VERSION.SDK_INT >= 29) {
            BiometricManager bm = ctx.getSystemService(BiometricManager.class);
            tag = (bm == null) ? 5 : mapBiometricManagerStatus(bm.canAuthenticate());
            if (tag != 0 && allowDeviceCredential && isDeviceSecure(ctx)) {
                tag = 0; // Available via device credential on API 29
            }
        } else {
            // API 28: BiometricManager does not exist yet; query FingerprintManager enrollment via
            // runtime service lookup so compilation stays compatible with Android 37+ SDKs where
            // android.hardware.fingerprint.FingerprintManager was removed from compile stubs.
            PackageManager pm = ctx.getPackageManager();
            boolean hasFeature = pm != null && pm.hasSystemFeature(PackageManager.FEATURE_FINGERPRINT);
            if (!hasFeature) {
                tag = 1; // NoHardware
            } else {
                tag = queryApi28FingerprintEnrollment(ctx);
            }
        }

        WireCodec.Writer w = new WireCodec.Writer(1);
        w.writeU8(tag);
        return WireCodec.ok(w.toByteArray());
    }

    @SuppressWarnings("deprecation")
    public byte[] handleAuthenticate(Context ctx, Activity activity, WireCodec.Reader r) {
        String title = r.readString();
        String subtitle = r.readString();
        String description = r.readString();
        String negativeButton = r.readString();
        boolean allowDeviceCredential = r.readBool();
        r.finish();

        if (title.isEmpty()) {
            throw new IllegalArgumentException("biometric prompt title cannot be empty");
        }
        if (activity == null) {
            return WireCodec.error(WireCodec.STATUS_NOT_ATTACHED, "no foreground Activity attached");
        }
        if (Looper.myLooper() == Looper.getMainLooper()) {
            return WireCodec.error(
                WireCodec.STATUS_UNAVAILABLE,
                "Biometrics.authenticate must be called off the Android main UI thread"
            );
        }
        if (Build.VERSION.SDK_INT < 29 && allowDeviceCredential) {
            return WireCodec.error(
                WireCodec.STATUS_UNAVAILABLE,
                "BiometricPrompt device credential fallback requires Android API 29+"
            );
        }

        CountDownLatch latch = new CountDownLatch(1);
        AtomicReference<byte[]> encodedResult = new AtomicReference<>();
        AtomicReference<Throwable> launchError = new AtomicReference<>();
        CancellationSignal cancelSignal = new CancellationSignal();
        Executor callbackExec = ctx.getMainExecutor();

        activity.runOnUiThread(() -> {
            try {
                BiometricPrompt.Builder builder = new BiometricPrompt.Builder(activity)
                    .setTitle(title);
                if (!subtitle.isEmpty()) {
                    builder.setSubtitle(subtitle);
                }
                if (!description.isEmpty()) {
                    builder.setDescription(description);
                }
                if (Build.VERSION.SDK_INT >= 30) {
                    if (allowDeviceCredential) {
                        builder.setAllowedAuthenticators(
                            BiometricManager.Authenticators.BIOMETRIC_STRONG
                                | BiometricManager.Authenticators.DEVICE_CREDENTIAL
                        );
                    } else {
                        // Explicitly require BIOMETRIC_STRONG so BIOMETRIC_WEAK is never silently accepted.
                        builder.setAllowedAuthenticators(BiometricManager.Authenticators.BIOMETRIC_STRONG);
                        String neg = negativeButton.isEmpty() ? "Cancel" : negativeButton;
                        builder.setNegativeButton(neg, callbackExec, (dialog, which) -> {
                            encodedResult.compareAndSet(null, encodeSimpleResult(1)); // Cancelled
                            latch.countDown();
                        });
                    }
                } else if (Build.VERSION.SDK_INT >= 29 && allowDeviceCredential) {
                    builder.setDeviceCredentialAllowed(true);
                } else {
                    String neg = negativeButton.isEmpty() ? "Cancel" : negativeButton;
                    builder.setNegativeButton(neg, callbackExec, (dialog, which) -> {
                        encodedResult.compareAndSet(null, encodeSimpleResult(1)); // Cancelled
                        latch.countDown();
                    });
                }

                BiometricPrompt prompt = builder.build();
                prompt.authenticate(cancelSignal, callbackExec, new BiometricPrompt.AuthenticationCallback() {
                    @Override
                    public void onAuthenticationSucceeded(BiometricPrompt.AuthenticationResult result) {
                        encodedResult.compareAndSet(null, encodeSimpleResult(0)); // Authenticated
                        latch.countDown();
                    }

                    @Override
                    public void onAuthenticationError(int errorCode, CharSequence errString) {
                        if (errorCode == BiometricPrompt.BIOMETRIC_ERROR_USER_CANCELED
                            || errorCode == BiometricPrompt.BIOMETRIC_ERROR_CANCELED) {
                            encodedResult.compareAndSet(null, encodeSimpleResult(1)); // Cancelled
                        } else if (errorCode == BiometricPrompt.BIOMETRIC_ERROR_LOCKOUT
                            || errorCode == BiometricPrompt.BIOMETRIC_ERROR_LOCKOUT_PERMANENT) {
                            encodedResult.compareAndSet(null, encodeSimpleResult(2)); // Lockout
                        } else {
                            String msg = (errString == null) ? "biometric error " + errorCode : errString.toString();
                            encodedResult.compareAndSet(null, encodeFailedResult(msg));
                        }
                        latch.countDown();
                    }
                });
            } catch (Throwable t) {
                launchError.set(t);
                latch.countDown();
            }
        });

        try {
            if (!latch.await(120, TimeUnit.SECONDS)) {
                cancelSignal.cancel();
                return WireCodec.ok(encodeSimpleResult(1)); // Cancelled
            }
            Throwable err = launchError.get();
            if (err != null) {
                return AndroidSystem.mapLaunchError(err);
            }
            byte[] res = encodedResult.get();
            return WireCodec.ok(res == null ? encodeSimpleResult(1) : res);
        } catch (InterruptedException e) {
            cancelSignal.cancel();
            Thread.currentThread().interrupt();
            return WireCodec.error(WireCodec.STATUS_CANCELLED, "biometric authentication interrupted");
        }
    }

    private static int queryApi28FingerprintEnrollment(Context ctx) {
        try {
            Object fm = ctx.getSystemService("fingerprint");
            if (fm == null) {
                return 1; // NoHardware
            }
            Method hwDetected = fm.getClass().getMethod("isHardwareDetected");
            Object hwRes = hwDetected.invoke(fm);
            if (!(hwRes instanceof Boolean) || !((Boolean) hwRes).booleanValue()) {
                return 1; // NoHardware
            }
            Method hasEnrolled = fm.getClass().getMethod("hasEnrolledFingerprints");
            Object enrRes = hasEnrolled.invoke(fm);
            if (!(enrRes instanceof Boolean) || !((Boolean) enrRes).booleanValue()) {
                return 3; // NoneEnrolled
            }
            return 0; // Available
        } catch (Throwable ignored) {
            return 5; // Unsupported
        }
    }

    private static boolean isDeviceSecure(Context ctx) {
        KeyguardManager km = ctx.getSystemService(KeyguardManager.class);
        return km != null && km.isDeviceSecure();
    }

    private static int mapBiometricManagerStatus(int status) {
        switch (status) {
            case BiometricManager.BIOMETRIC_SUCCESS:
                return 0; // Available
            case BiometricManager.BIOMETRIC_ERROR_NO_HARDWARE:
                return 1; // NoHardware
            case BiometricManager.BIOMETRIC_ERROR_HW_UNAVAILABLE:
                return 2; // HardwareUnavailable
            case BiometricManager.BIOMETRIC_ERROR_NONE_ENROLLED:
                return 3; // NoneEnrolled
            case BiometricManager.BIOMETRIC_ERROR_SECURITY_UPDATE_REQUIRED:
                return 4; // SecurityUpdateRequired
            default:
                return 5; // Unsupported
        }
    }

    private static byte[] encodeSimpleResult(int tag) {
        WireCodec.Writer w = new WireCodec.Writer(1);
        w.writeU8(tag);
        return w.toByteArray();
    }

    private static byte[] encodeFailedResult(String reason) {
        WireCodec.Writer w = new WireCodec.Writer(reason.length() + 8);
        w.writeU8(3); // Failed
        w.writeString(reason);
        return w.toByteArray();
    }
}
