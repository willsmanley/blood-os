package dev.willsmanley.blood.androidos;

import android.content.ClipData;
import android.content.ClipDescription;
import android.content.ClipboardManager;
import android.content.Context;
import android.os.Build;
import android.os.PersistableBundle;

/**
 * Android {@link ClipboardManager} shim with Android 13+ ({@code EXTRA_IS_SENSITIVE}) support
 * for masking OTPs, passwords, and secrets in the system clipboard preview.
 */
public final class AndroidClipboard {
    private static final String EXTRA_IS_SENSITIVE_KEY = "android.content.extra.IS_SENSITIVE";

    public byte[] handleGet(Context ctx, WireCodec.Reader r) {
        r.finish();
        ClipboardManager mgr = (ClipboardManager) ctx.getSystemService(Context.CLIPBOARD_SERVICE);
        if (mgr == null) {
            throw new UnsupportedOperationException("ClipboardManager unavailable");
        }
        String text = null;
        if (mgr.hasPrimaryClip()) {
            ClipData clip = mgr.getPrimaryClip();
            if (clip != null && clip.getItemCount() > 0) {
                CharSequence cs = clip.getItemAt(0).coerceToText(ctx);
                if (cs != null) {
                    text = cs.toString();
                }
            }
        }
        WireCodec.Writer w = new WireCodec.Writer(text == null ? 1 : text.length() + 8);
        w.writeOptString(text);
        return WireCodec.ok(w.toByteArray());
    }

    public byte[] handleSet(Context ctx, WireCodec.Reader r) {
        String text = r.readString();
        String label = r.readString();
        boolean sensitive = r.readBool();
        r.finish();

        ClipboardManager mgr = (ClipboardManager) ctx.getSystemService(Context.CLIPBOARD_SERVICE);
        if (mgr == null) {
            throw new UnsupportedOperationException("ClipboardManager unavailable");
        }
        ClipData clip = ClipData.newPlainText(label, text);
        if (sensitive) {
            PersistableBundle extras = new PersistableBundle();
            if (Build.VERSION.SDK_INT >= 33) {
                extras.putBoolean(ClipDescription.EXTRA_IS_SENSITIVE, true);
            } else {
                extras.putBoolean(EXTRA_IS_SENSITIVE_KEY, true);
            }
            clip.getDescription().setExtras(extras);
        }
        mgr.setPrimaryClip(clip);
        return WireCodec.okEmpty();
    }

    public byte[] handleClear(Context ctx, WireCodec.Reader r) {
        r.finish();
        ClipboardManager mgr = (ClipboardManager) ctx.getSystemService(Context.CLIPBOARD_SERVICE);
        if (mgr == null) {
            throw new UnsupportedOperationException("ClipboardManager unavailable");
        }
        if (Build.VERSION.SDK_INT >= 28) {
            mgr.clearPrimaryClip();
        } else {
            mgr.setPrimaryClip(ClipData.newPlainText("", ""));
        }
        return WireCodec.okEmpty();
    }
}
