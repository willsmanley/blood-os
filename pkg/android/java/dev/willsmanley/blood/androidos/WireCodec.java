package dev.willsmanley.blood.androidos;

import java.io.ByteArrayOutputStream;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.nio.charset.StandardCharsets;

/**
 * Compact little-endian binary wire codec shared with Blood's {@code os.android} package
 * and {@code native/android_os_jni.c}. Zero reflection or JSON dependencies.
 */
public final class WireCodec {
    public static final int ABI_VERSION = 1;

    // Status codes matching native/android_os_jni.h and pkg/os/error.blood
    public static final int STATUS_OK = 0;
    public static final int STATUS_NOT_ATTACHED = -1;
    public static final int STATUS_PERMISSION_DENIED = -2;
    public static final int STATUS_UNAVAILABLE = -3;
    public static final int STATUS_INVALID_ARG = -4;
    public static final int STATUS_CANCELLED = -5;
    public static final int STATUS_HOST_ERROR = -6;
    public static final int STATUS_AUTH_FAILED = -7;

    // Opcodes matching pkg/android/*.blood
    public static final int OP_KEYSTORE_GET = 0x0101;
    public static final int OP_KEYSTORE_PUT = 0x0102;
    public static final int OP_KEYSTORE_DELETE = 0x0103;

    public static final int OP_CLIPBOARD_GET = 0x0201;
    public static final int OP_CLIPBOARD_SET = 0x0202;
    public static final int OP_CLIPBOARD_CLEAR = 0x0203;

    public static final int OP_NOTIF_CREATE_CHANNEL = 0x0301;
    public static final int OP_NOTIF_POST = 0x0302;
    public static final int OP_NOTIF_CANCEL = 0x0303;
    public static final int OP_NOTIF_CANCEL_ALL = 0x0304;

    public static final int OP_SYS_HAPTIC = 0x0401;
    public static final int OP_SYS_SHARE = 0x0402;
    public static final int OP_SYS_OPEN_URL = 0x0403;
    public static final int OP_SYS_PICK_PHOTO = 0x0404;
    public static final int OP_SYS_CHECK_PERMISSION = 0x0405;
    public static final int OP_SYS_REQUEST_PERMISSIONS = 0x0406;
    public static final int OP_SYS_PICK_FILE = 0x0407;

    public static final int OP_CONTACTS_QUERY = 0x0501;
    public static final int OP_CONTACTS_CALL_LOG = 0x0502;

    public static final int OP_TELECOM_GET_CALLS = 0x0601;
    public static final int OP_TELECOM_COMMAND = 0x0602;
    public static final int OP_TELECOM_SET_MUTED = 0x0603;
    public static final int OP_TELECOM_SET_AUDIO_ROUTE = 0x0604;
    public static final int OP_TELECOM_GET_AUDIO_STATE = 0x0605;
    public static final int OP_TELECOM_IS_DEFAULT_DIALER = 0x0606;
    public static final int OP_TELECOM_REQUEST_DEFAULT_DIALER = 0x0607;

    public static final int OP_BIO_AVAILABILITY = 0x0701;
    public static final int OP_BIO_AUTHENTICATE = 0x0702;

    public static final int OP_AUDIO_REQUEST_FOCUS = 0x0801;
    public static final int OP_AUDIO_ABANDON_FOCUS = 0x0802;
    public static final int OP_AUDIO_LIST_DEVICES = 0x0803;
    public static final int OP_AUDIO_ACTIVE_ROUTE = 0x0804;
    public static final int OP_AUDIO_SET_ROUTE = 0x0805;

    public static final int OP_LOC_PERMISSION_STATE = 0x0901;
    public static final int OP_LOC_CURRENT = 0x0902;

    // Async event kinds matching native/android_os_jni.h and pkg/android/bridge.blood
    public static final int EV_NOTIFICATION_TAP = 1;
    public static final int EV_PERMISSION_RESULT = 2;
    public static final int EV_PHOTO_PICKED = 3;
    public static final int EV_CALL_STATE = 4;
    public static final int EV_CALL_AUDIO = 5;
    public static final int EV_CALL_REMOVED = 6;
    public static final int EV_FILE_PICKED = 7;

    public static final int MAX_FIELD_BYTES = 16 * 1024 * 1024;
    public static final int MAX_FRAME_BYTES = MAX_FIELD_BYTES + 65536;

    private WireCodec() {}

    public static byte[] okEmpty() {
        return envelope(STATUS_OK, null);
    }

    public static byte[] ok(byte[] payload) {
        return envelope(STATUS_OK, payload);
    }

    public static byte[] okBool(boolean value) {
        Writer w = new Writer(1);
        w.writeBool(value);
        return ok(w.toByteArray());
    }

    public static byte[] error(int status, String message) {
        byte[] utf8 = (message == null || message.isEmpty())
            ? null
            : message.getBytes(StandardCharsets.UTF_8);
        return envelope(status, utf8);
    }

    private static byte[] envelope(int status, byte[] body) {
        int bodyLen = (body == null) ? 0 : body.length;
        byte[] out = new byte[4 + bodyLen];
        out[0] = (byte) (status & 0xFF);
        out[1] = (byte) ((status >>> 8) & 0xFF);
        out[2] = (byte) ((status >>> 16) & 0xFF);
        out[3] = (byte) ((status >>> 24) & 0xFF);
        if (bodyLen > 0) {
            System.arraycopy(body, 0, out, 4, bodyLen);
        }
        return out;
    }

    public static final class Writer {
        private final ByteArrayOutputStream out;

        public Writer() {
            this(64);
        }

        public Writer(int initialCapacity) {
            this.out = new ByteArrayOutputStream(Math.max(16, initialCapacity));
        }

        private void ensureBudget(int additionalBytes) {
            if (additionalBytes < 0 || out.size() > MAX_FRAME_BYTES - additionalBytes) {
                throw new IllegalStateException("wire frame exceeds MAX_FRAME_BYTES limit");
            }
        }

        public void writeU8(int value) {
            ensureBudget(1);
            out.write(value & 0xFF);
        }

        public void writeBool(boolean value) {
            ensureBudget(1);
            out.write(value ? 1 : 0);
        }

        public void writeI32(int value) {
            ensureBudget(4);
            out.write(value & 0xFF);
            out.write((value >>> 8) & 0xFF);
            out.write((value >>> 16) & 0xFF);
            out.write((value >>> 24) & 0xFF);
        }

        public void writeU32(int value) {
            writeI32(value);
        }

        public void writeI64(long value) {
            ensureBudget(8);
            for (int shift = 0; shift < 64; shift += 8) {
                out.write((int) ((value >>> shift) & 0xFFL));
            }
        }

        public void writeU64(long value) {
            writeI64(value);
        }

        public void writeF64(double value) {
            writeU64(Double.doubleToRawLongBits(value));
        }

        public void writeOptF64(Double value) {
            if (value == null) {
                writeBool(false);
            } else {
                writeBool(true);
                writeF64(value.doubleValue());
            }
        }

        public void writeBytes(byte[] data) {
            if (data == null || data.length == 0) {
                writeU32(0);
                return;
            }
            if (data.length > MAX_FIELD_BYTES) {
                throw new IllegalArgumentException("wire payload exceeds 16 MiB limit");
            }
            ensureBudget(4 + data.length);
            writeU32(data.length);
            out.write(data, 0, data.length);
        }

        public void writeString(String text) {
            if (text == null || text.isEmpty()) {
                writeU32(0);
                return;
            }
            writeBytes(text.getBytes(StandardCharsets.UTF_8));
        }

        public void writeOptString(String text) {
            if (text == null) {
                writeBool(false);
            } else {
                writeBool(true);
                writeString(text);
            }
        }

        public void writeOptBytes(byte[] data) {
            if (data == null) {
                writeBool(false);
            } else {
                writeBool(true);
                writeBytes(data);
            }
        }

        public byte[] toByteArray() {
            return out.toByteArray();
        }
    }

    public static final class Reader {
        private final ByteBuffer buf;

        public Reader(byte[] src) {
            byte[] safe = (src == null) ? new byte[0] : src;
            this.buf = ByteBuffer.wrap(safe).order(ByteOrder.LITTLE_ENDIAN);
        }

        public int readU8() {
            if (buf.remaining() < 1) {
                throw new IllegalArgumentException("unexpected end of wire payload (u8)");
            }
            return buf.get() & 0xFF;
        }

        public boolean readBool() {
            int b = readU8();
            if (b == 0) return false;
            if (b == 1) return true;
            throw new IllegalArgumentException("invalid boolean wire tag: " + b);
        }

        public int readI32() {
            if (buf.remaining() < 4) {
                throw new IllegalArgumentException("unexpected end of wire payload (i32)");
            }
            return buf.getInt();
        }

        public int readU32() {
            return readI32();
        }

        public long readI64() {
            if (buf.remaining() < 8) {
                throw new IllegalArgumentException("unexpected end of wire payload (i64)");
            }
            return buf.getLong();
        }

        public byte[] readBytes() {
            int len = readU32();
            if (len < 0 || len > MAX_FIELD_BYTES || len > buf.remaining()) {
                throw new IllegalArgumentException("wire byte length out of bounds: " + len);
            }
            byte[] out = new byte[len];
            buf.get(out);
            return out;
        }

        public String readString() {
            byte[] bytes = readBytes();
            return new String(bytes, StandardCharsets.UTF_8);
        }

        public void finish() {
            if (buf.remaining() != 0) {
                throw new IllegalArgumentException("trailing bytes in wire request: " + buf.remaining());
            }
        }
    }
}
