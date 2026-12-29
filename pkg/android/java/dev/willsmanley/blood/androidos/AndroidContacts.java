package dev.willsmanley.blood.androidos;

import android.content.ContentResolver;
import android.content.Context;
import android.database.Cursor;
import android.provider.CallLog;
import android.provider.ContactsContract;
import java.util.ArrayList;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Locale;
import java.util.Map;

/**
 * Typed Android {@link ContactsContract} and {@link CallLog} query shim.
 */
public final class AndroidContacts {
    private static final int DEFAULT_CONTACT_LIMIT = 250;
    private static final int DEFAULT_CALL_LOG_LIMIT = 100;
    private static final int MAX_CONTACT_LIMIT = 100_000;
    private static final int MAX_CALL_LOG_LIMIT = 100_000;
    private static final int MAX_PHONES_PER_CONTACT = 128;
    private static final int MAX_INITIAL_WRITER_CAP = 4096;

    private static final class ContactAcc {
        final long id;
        final String lookupKey;
        final String displayName;
        final String photoUri;
        final boolean starred;
        final List<String> phones = new ArrayList<>();

        ContactAcc(long id, String lookupKey, String displayName, String photoUri, boolean starred) {
            this.id = id;
            this.lookupKey = lookupKey;
            this.displayName = displayName;
            this.photoUri = photoUri;
            this.starred = starred;
        }
    }

    public byte[] handleQueryContacts(Context ctx, WireCodec.Reader r) {
        String search = r.readString();
        long rawLimit = Integer.toUnsignedLong(r.readU32());
        boolean starredOnly = r.readBool();
        r.finish();

        int limit = (rawLimit == 0L)
            ? DEFAULT_CONTACT_LIMIT
            : (int) Math.min(rawLimit, (long) MAX_CONTACT_LIMIT);
        String needle = search.toLowerCase(Locale.ROOT);

        ContentResolver resolver = ctx.getContentResolver();
        String[] projection = new String[] {
            ContactsContract.CommonDataKinds.Phone.CONTACT_ID,
            ContactsContract.CommonDataKinds.Phone.LOOKUP_KEY,
            ContactsContract.CommonDataKinds.Phone.DISPLAY_NAME_PRIMARY,
            ContactsContract.CommonDataKinds.Phone.NUMBER,
            ContactsContract.CommonDataKinds.Phone.PHOTO_URI,
            ContactsContract.CommonDataKinds.Phone.STARRED,
        };
        String selection = starredOnly
            ? (ContactsContract.CommonDataKinds.Phone.STARRED + " = 1")
            : null;
        String sortOrder = ContactsContract.CommonDataKinds.Phone.DISPLAY_NAME_PRIMARY + " ASC";

        Map<Long, ContactAcc> byId = new LinkedHashMap<>();
        try (Cursor cursor = resolver.query(
            ContactsContract.CommonDataKinds.Phone.CONTENT_URI,
            projection,
            selection,
            null,
            sortOrder
        )) {
            if (cursor != null) {
                int idxId = cursor.getColumnIndexOrThrow(ContactsContract.CommonDataKinds.Phone.CONTACT_ID);
                int idxLookup = cursor.getColumnIndexOrThrow(ContactsContract.CommonDataKinds.Phone.LOOKUP_KEY);
                int idxName = cursor.getColumnIndexOrThrow(ContactsContract.CommonDataKinds.Phone.DISPLAY_NAME_PRIMARY);
                int idxNumber = cursor.getColumnIndexOrThrow(ContactsContract.CommonDataKinds.Phone.NUMBER);
                int idxPhoto = cursor.getColumnIndexOrThrow(ContactsContract.CommonDataKinds.Phone.PHOTO_URI);
                int idxStarred = cursor.getColumnIndexOrThrow(ContactsContract.CommonDataKinds.Phone.STARRED);

                while (cursor.moveToNext()) {
                    long id = cursor.getLong(idxId);
                    String lookup = cursor.isNull(idxLookup) ? "" : cursor.getString(idxLookup);
                    String name = cursor.isNull(idxName) ? "" : cursor.getString(idxName);
                    String number = cursor.isNull(idxNumber) ? "" : cursor.getString(idxNumber);
                    String photo = cursor.isNull(idxPhoto) ? null : cursor.getString(idxPhoto);
                    boolean starred = cursor.getInt(idxStarred) != 0;

                    if (!needle.isEmpty()) {
                        boolean match = name.toLowerCase(Locale.ROOT).contains(needle)
                            || number.toLowerCase(Locale.ROOT).contains(needle);
                        if (!match) continue;
                    }

                    ContactAcc acc = byId.get(id);
                    if (acc == null) {
                        if (byId.size() >= limit) continue;
                        acc = new ContactAcc(id, lookup, name, photo, starred);
                        byId.put(id, acc);
                    }
                    if (!number.isEmpty()
                        && acc.phones.size() < MAX_PHONES_PER_CONTACT
                        && !acc.phones.contains(number)) {
                        acc.phones.add(number);
                    }
                }
            }
        }

        int initCap = Math.min(Math.max(64, byId.size() * 64 + 8), MAX_INITIAL_WRITER_CAP);
        WireCodec.Writer w = new WireCodec.Writer(initCap);
        w.writeU32(byId.size());
        for (ContactAcc c : byId.values()) {
            w.writeI64(c.id);
            w.writeString(c.lookupKey);
            w.writeString(c.displayName);
            w.writeU32(c.phones.size());
            for (String phone : c.phones) {
                w.writeString(phone);
            }
            w.writeOptString(c.photoUri);
            w.writeBool(c.starred);
        }
        return WireCodec.ok(w.toByteArray());
    }

    public byte[] handleQueryCallLog(Context ctx, WireCodec.Reader r) {
        long rawLimit = Integer.toUnsignedLong(r.readU32());
        long sinceMs = r.readI64();
        boolean missedOnly = r.readBool();
        r.finish();

        int limit = (rawLimit == 0L)
            ? DEFAULT_CALL_LOG_LIMIT
            : (int) Math.min(rawLimit, (long) MAX_CALL_LOG_LIMIT);

        ContentResolver resolver = ctx.getContentResolver();
        String[] projection = new String[] {
            CallLog.Calls._ID,
            CallLog.Calls.NUMBER,
            CallLog.Calls.CACHED_NAME,
            CallLog.Calls.TYPE,
            CallLog.Calls.DATE,
            CallLog.Calls.DURATION,
            CallLog.Calls.NEW,
        };

        StringBuilder sel = new StringBuilder();
        List<String> selArgs = new ArrayList<>();
        if (sinceMs > 0L) {
            sel.append(CallLog.Calls.DATE).append(" >= ?");
            selArgs.add(Long.toString(sinceMs));
        }
        if (missedOnly) {
            if (sel.length() > 0) sel.append(" AND ");
            sel.append(CallLog.Calls.TYPE).append(" = ?");
            selArgs.add(Integer.toString(CallLog.Calls.MISSED_TYPE));
        }
        String selection = sel.length() > 0 ? sel.toString() : null;
        String[] selectionArgs = selArgs.isEmpty() ? null : selArgs.toArray(new String[0]);

        WireCodec.Writer items = new WireCodec.Writer(Math.min(Math.max(64, limit * 48), MAX_INITIAL_WRITER_CAP));
        int count = 0;

        try (Cursor cursor = resolver.query(
            CallLog.Calls.CONTENT_URI,
            projection,
            selection,
            selectionArgs,
            CallLog.Calls.DATE + " DESC"
        )) {
            if (cursor != null) {
                int idxId = cursor.getColumnIndexOrThrow(CallLog.Calls._ID);
                int idxNum = cursor.getColumnIndexOrThrow(CallLog.Calls.NUMBER);
                int idxName = cursor.getColumnIndexOrThrow(CallLog.Calls.CACHED_NAME);
                int idxType = cursor.getColumnIndexOrThrow(CallLog.Calls.TYPE);
                int idxDate = cursor.getColumnIndexOrThrow(CallLog.Calls.DATE);
                int idxDur = cursor.getColumnIndexOrThrow(CallLog.Calls.DURATION);
                int idxNew = cursor.getColumnIndexOrThrow(CallLog.Calls.NEW);

                while (count < limit && cursor.moveToNext()) {
                    long id = cursor.getLong(idxId);
                    String number = cursor.isNull(idxNum) ? "" : cursor.getString(idxNum);
                    String cachedName = cursor.isNull(idxName) ? null : cursor.getString(idxName);
                    int type = cursor.getInt(idxType);
                    long dateMs = cursor.getLong(idxDate);
                    long durationSecs = cursor.getLong(idxDur);
                    boolean isNew = cursor.getInt(idxNew) != 0;

                    items.writeI64(id);
                    items.writeString(number);
                    items.writeOptString(cachedName);
                    items.writeU8(mapCallType(type));
                    items.writeI64(dateMs);
                    items.writeI64(durationSecs);
                    items.writeBool(isNew);
                    count++;
                }
            }
        }

        byte[] body = items.toByteArray();
        WireCodec.Writer out = new WireCodec.Writer(body.length + 4);
        out.writeU32(count);
        byte[] prefix = out.toByteArray();
        byte[] combined = new byte[prefix.length + body.length];
        System.arraycopy(prefix, 0, combined, 0, prefix.length);
        System.arraycopy(body, 0, combined, prefix.length, body.length);
        return WireCodec.ok(combined);
    }

    private static int mapCallType(int androidType) {
        switch (androidType) {
            case CallLog.Calls.INCOMING_TYPE:
                return 1;
            case CallLog.Calls.OUTGOING_TYPE:
                return 2;
            case CallLog.Calls.MISSED_TYPE:
                return 3;
            case CallLog.Calls.VOICEMAIL_TYPE:
                return 4;
            case CallLog.Calls.REJECTED_TYPE:
                return 5;
            case CallLog.Calls.BLOCKED_TYPE:
                return 6;
            case CallLog.Calls.ANSWERED_EXTERNALLY_TYPE:
                return 7;
            default:
                return 0;
        }
    }
}
