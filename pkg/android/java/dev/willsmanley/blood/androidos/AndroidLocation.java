package dev.willsmanley.blood.androidos;

import android.Manifest;
import android.content.Context;
import android.content.pm.PackageManager;
import android.location.Location;
import android.location.LocationManager;
import android.os.Build;
import android.os.CancellationSignal;
import android.os.Looper;
import java.util.List;
import java.util.concurrent.CountDownLatch;
import java.util.concurrent.TimeUnit;
import java.util.concurrent.atomic.AtomicReference;

/**
 * Pure-Java Android {@link LocationManager} shim (API 28+) with zero Play Services dependency.
 */
public final class AndroidLocation {
    public byte[] handlePermissionState(Context ctx, WireCodec.Reader r) {
        r.finish();
        int stateTag = computePermissionStateTag(ctx);
        WireCodec.Writer w = new WireCodec.Writer(1);
        w.writeU8(stateTag);
        return WireCodec.ok(w.toByteArray());
    }

    public byte[] handleCurrentLocation(Context ctx, WireCodec.Reader r) {
        int accuracyTag = r.readU8();
        r.finish();
        if (accuracyTag != 0 && accuracyTag != 1) {
            throw new IllegalArgumentException("unknown location accuracy tag: " + accuracyTag);
        }

        boolean fineGranted = ctx.checkSelfPermission(Manifest.permission.ACCESS_FINE_LOCATION)
            == PackageManager.PERMISSION_GRANTED;
        boolean coarseGranted = ctx.checkSelfPermission(Manifest.permission.ACCESS_COARSE_LOCATION)
            == PackageManager.PERMISSION_GRANTED;

        if (!fineGranted && !coarseGranted) {
            return WireCodec.error(WireCodec.STATUS_PERMISSION_DENIED, Manifest.permission.ACCESS_FINE_LOCATION);
        }
        if (accuracyTag == 1 && !fineGranted) {
            return WireCodec.error(WireCodec.STATUS_PERMISSION_DENIED, Manifest.permission.ACCESS_FINE_LOCATION);
        }

        LocationManager lm = (LocationManager) ctx.getSystemService(Context.LOCATION_SERVICE);
        if (lm == null) {
            throw new UnsupportedOperationException("LocationManager unavailable");
        }

        boolean useFine = (accuracyTag == 1) && fineGranted;
        String preferredProvider = chooseProvider(lm, useFine);
        Location fix = null;

        if (Build.VERSION.SDK_INT >= 30
            && preferredProvider != null
            && Looper.myLooper() != Looper.getMainLooper()) {
            fix = fetchCurrentLocationApi30(ctx, lm, preferredProvider);
        }
        if (fix == null) {
            fix = bestLastKnownLocation(lm, useFine);
        }

        if (fix == null) {
            WireCodec.Writer w = new WireCodec.Writer(1);
            w.writeBool(false);
            return WireCodec.ok(w.toByteArray());
        }

        WireCodec.Writer w = new WireCodec.Writer(64);
        w.writeBool(true);
        w.writeF64(fix.getLatitude());
        w.writeF64(fix.getLongitude());
        w.writeF64(fix.hasAccuracy() ? (double) fix.getAccuracy() : 0.0);
        w.writeOptF64(fix.hasAltitude() ? Double.valueOf(fix.getAltitude()) : null);
        w.writeI64(fix.getTime());
        w.writeString(fix.getProvider() == null ? "" : fix.getProvider());
        return WireCodec.ok(w.toByteArray());
    }

    private static int computePermissionStateTag(Context ctx) {
        if (ctx.checkSelfPermission(Manifest.permission.ACCESS_FINE_LOCATION)
            == PackageManager.PERMISSION_GRANTED) {
            return 0; // GrantedFine
        }
        if (ctx.checkSelfPermission(Manifest.permission.ACCESS_COARSE_LOCATION)
            == PackageManager.PERMISSION_GRANTED) {
            return 1; // GrantedCoarse
        }
        return 2; // Denied
    }

    private static String chooseProvider(LocationManager lm, boolean fine) {
        if (Build.VERSION.SDK_INT >= 31 && lm.isProviderEnabled(LocationManager.FUSED_PROVIDER)) {
            return LocationManager.FUSED_PROVIDER;
        }
        if (fine && lm.isProviderEnabled(LocationManager.GPS_PROVIDER)) {
            return LocationManager.GPS_PROVIDER;
        }
        if (lm.isProviderEnabled(LocationManager.NETWORK_PROVIDER)) {
            return LocationManager.NETWORK_PROVIDER;
        }
        // PASSIVE_PROVIDER requires ACCESS_FINE_LOCATION on Android; never select it for coarse queries.
        if (fine && lm.isProviderEnabled(LocationManager.PASSIVE_PROVIDER)) {
            return LocationManager.PASSIVE_PROVIDER;
        }
        return null;
    }

    private static Location fetchCurrentLocationApi30(Context ctx, LocationManager lm, String provider) {
        CountDownLatch latch = new CountDownLatch(1);
        AtomicReference<Location> ref = new AtomicReference<>();
        CancellationSignal cancel = new CancellationSignal();
        try {
            lm.getCurrentLocation(provider, cancel, ctx.getMainExecutor(), loc -> {
                ref.set(loc);
                latch.countDown();
            });
            if (!latch.await(15, TimeUnit.SECONDS)) {
                cancel.cancel();
            }
        } catch (InterruptedException e) {
            cancel.cancel();
            Thread.currentThread().interrupt();
        } catch (SecurityException e) {
            throw e;
        } catch (Throwable ignored) {
            cancel.cancel();
        }
        return ref.get();
    }

    private static Location bestLastKnownLocation(LocationManager lm, boolean fine) {
        List<String> providers = lm.getProviders(true);
        Location best = null;
        for (String p : providers) {
            if (!fine && (LocationManager.GPS_PROVIDER.equals(p)
                || LocationManager.PASSIVE_PROVIDER.equals(p))) {
                continue;
            }
            Location candidate;
            try {
                candidate = lm.getLastKnownLocation(p);
            } catch (SecurityException ignored) {
                continue;
            }
            if (candidate == null) continue;
            if (best == null || candidate.getTime() > best.getTime()) {
                best = candidate;
            }
        }
        return best;
    }
}
