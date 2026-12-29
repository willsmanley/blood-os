package dev.willsmanley.blood.androidos;

import android.app.Notification;
import android.app.NotificationChannel;
import android.app.NotificationManager;
import android.app.PendingIntent;
import android.content.Context;
import android.content.Intent;
import android.graphics.drawable.Icon;
import android.net.Uri;
import android.os.Build;

/**
 * Android {@link NotificationManager} shim supporting channels, actions, cancellation,
 * and typed deep-link tap payload forwarding to Blood.
 */
public final class AndroidNotifications {
    public static final String EXTRA_NOTIFICATION_ID = "dev.willsmanley.blood.androidos.NOTIF_ID";
    public static final String EXTRA_NOTIFICATION_TAG = "dev.willsmanley.blood.androidos.NOTIF_TAG";
    public static final String EXTRA_ACTION_ID = "dev.willsmanley.blood.androidos.ACTION_ID";
    public static final String EXTRA_DEEP_LINK = "dev.willsmanley.blood.androidos.DEEP_LINK";

    public byte[] handleCreateChannel(Context ctx, WireCodec.Reader r) {
        String id = r.readString();
        String name = r.readString();
        String description = r.readString();
        int importanceTag = r.readU8();
        boolean vibration = r.readBool();
        boolean badge = r.readBool();
        r.finish();

        NotificationManager mgr = (NotificationManager) ctx.getSystemService(Context.NOTIFICATION_SERVICE);
        if (mgr == null) {
            throw new UnsupportedOperationException("NotificationManager unavailable");
        }
        if (Build.VERSION.SDK_INT >= 26) {
            NotificationChannel ch = new NotificationChannel(id, name, mapImportance(importanceTag));
            ch.setDescription(description);
            ch.enableVibration(vibration);
            ch.setShowBadge(badge);
            mgr.createNotificationChannel(ch);
        }
        return WireCodec.okEmpty();
    }

    public byte[] handlePost(Context ctx, WireCodec.Reader r) {
        int id = r.readI32();
        String tag = r.readString();
        String channelId = r.readString();
        String title = r.readString();
        String body = r.readString();
        String deepLink = r.readString();
        String groupKey = r.readString();
        boolean ongoing = r.readBool();
        boolean autoCancel = r.readBool();
        int actionCount = r.readU32();
        if (actionCount < 0 || actionCount > 32) {
            throw new IllegalArgumentException("invalid notification action count: " + actionCount);
        }

        NotificationManager mgr = (NotificationManager) ctx.getSystemService(Context.NOTIFICATION_SERVICE);
        if (mgr == null) {
            throw new UnsupportedOperationException("NotificationManager unavailable");
        }

        Notification.Builder builder = new Notification.Builder(ctx, channelId);

        int iconRes = ctx.getApplicationInfo().icon;
        if (iconRes != 0) {
            builder.setSmallIcon(iconRes);
        } else {
            builder.setSmallIcon(android.R.drawable.ic_dialog_info);
        }
        builder.setContentTitle(title);
        builder.setContentText(body);
        builder.setOngoing(ongoing);
        builder.setAutoCancel(autoCancel);
        if (!groupKey.isEmpty()) {
            builder.setGroup(groupKey);
        }

        PendingIntent contentIntent = buildTapIntent(ctx, id, tag, "", deepLink);
        if (contentIntent != null) {
            builder.setContentIntent(contentIntent);
        }

        for (int i = 0; i < actionCount; i++) {
            String actId = r.readString();
            String actTitle = r.readString();
            String actDeepLink = r.readString();
            PendingIntent actPi = buildTapIntent(ctx, id, tag, actId, actDeepLink);
            if (actPi != null) {
                Notification.Action action = new Notification.Action.Builder(
                    (Icon) null,
                    actTitle,
                    actPi
                ).build();
                builder.addAction(action);
            }
        }
        r.finish();

        Notification notification = builder.build();
        if (tag.isEmpty()) {
            mgr.notify(id, notification);
        } else {
            mgr.notify(tag, id, notification);
        }
        return WireCodec.okEmpty();
    }

    public byte[] handleCancel(Context ctx, WireCodec.Reader r) {
        int id = r.readI32();
        String tag = r.readString();
        r.finish();

        NotificationManager mgr = (NotificationManager) ctx.getSystemService(Context.NOTIFICATION_SERVICE);
        if (mgr == null) {
            throw new UnsupportedOperationException("NotificationManager unavailable");
        }
        if (tag.isEmpty()) {
            mgr.cancel(id);
        } else {
            mgr.cancel(tag, id);
        }
        return WireCodec.okEmpty();
    }

    public byte[] handleCancelAll(Context ctx, WireCodec.Reader r) {
        r.finish();
        NotificationManager mgr = (NotificationManager) ctx.getSystemService(Context.NOTIFICATION_SERVICE);
        if (mgr == null) {
            throw new UnsupportedOperationException("NotificationManager unavailable");
        }
        mgr.cancelAll();
        return WireCodec.okEmpty();
    }

    /**
     * Inspects an Activity launch or {@code onNewIntent} {@link Intent} for notification tap
     * extras and pushes a typed {@code EV_NOTIFICATION_TAP} frame to Blood.
     */
    public boolean handleIntent(Intent intent) {
        if (intent == null || !intent.hasExtra(EXTRA_NOTIFICATION_ID)) {
            return false;
        }
        int id = intent.getIntExtra(EXTRA_NOTIFICATION_ID, 0);
        String tag = intent.getStringExtra(EXTRA_NOTIFICATION_TAG);
        String actionId = intent.getStringExtra(EXTRA_ACTION_ID);
        String deepLink = intent.getStringExtra(EXTRA_DEEP_LINK);

        // Strip tap extras once consumed so Activity recreation does not replay the tap.
        intent.removeExtra(EXTRA_NOTIFICATION_ID);
        intent.removeExtra(EXTRA_NOTIFICATION_TAG);
        intent.removeExtra(EXTRA_ACTION_ID);
        intent.removeExtra(EXTRA_DEEP_LINK);

        WireCodec.Writer w = new WireCodec.Writer(64);
        w.writeI32(id);
        w.writeString(tag == null ? "" : tag);
        w.writeString(actionId == null ? "" : actionId);
        w.writeString(deepLink == null ? "" : deepLink);
        AndroidOsHost.pushEvent(WireCodec.EV_NOTIFICATION_TAP, w.toByteArray());
        return true;
    }

    private PendingIntent buildTapIntent(
        Context ctx,
        int id,
        String tag,
        String actionId,
        String deepLink
    ) {
        Intent launch = ctx.getPackageManager().getLaunchIntentForPackage(ctx.getPackageName());
        if (launch == null) {
            return null;
        }
        String safeTag = (tag == null) ? "" : tag;
        String safeAction = (actionId == null) ? "" : actionId;
        launch.addFlags(Intent.FLAG_ACTIVITY_SINGLE_TOP | Intent.FLAG_ACTIVITY_CLEAR_TOP);
        launch.setAction("dev.willsmanley.blood.androidos.NOTIFICATION_TAP." + id + "." + safeTag + "." + safeAction);
        launch.putExtra(EXTRA_NOTIFICATION_ID, id);
        launch.putExtra(EXTRA_NOTIFICATION_TAG, safeTag);
        launch.putExtra(EXTRA_ACTION_ID, safeAction);
        launch.putExtra(EXTRA_DEEP_LINK, deepLink == null ? "" : deepLink);
        if (deepLink != null && !deepLink.isEmpty()) {
            launch.setData(Uri.parse(deepLink));
        }
        int requestCode = 31 * (31 * id + safeTag.hashCode()) + safeAction.hashCode();
        int flags = PendingIntent.FLAG_UPDATE_CURRENT | PendingIntent.FLAG_IMMUTABLE;
        return PendingIntent.getActivity(ctx, requestCode, launch, flags);
    }

    private static int mapImportance(int tag) {
        switch (tag) {
            case 0:
                return NotificationManager.IMPORTANCE_MIN;
            case 1:
                return NotificationManager.IMPORTANCE_LOW;
            case 2:
                return NotificationManager.IMPORTANCE_DEFAULT;
            case 3:
                return NotificationManager.IMPORTANCE_HIGH;
            default:
                throw new IllegalArgumentException("unknown notification importance tag: " + tag);
        }
    }
}
