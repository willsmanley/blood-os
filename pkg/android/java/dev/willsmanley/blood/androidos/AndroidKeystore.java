package dev.willsmanley.blood.androidos;

import android.content.Context;
import android.content.SharedPreferences;
import android.security.keystore.KeyGenParameterSpec;
import android.security.keystore.KeyProperties;
import android.util.Base64;
import java.nio.charset.StandardCharsets;
import java.security.KeyStore;
import javax.crypto.Cipher;
import javax.crypto.KeyGenerator;
import javax.crypto.SecretKey;
import javax.crypto.spec.GCMParameterSpec;

/**
 * Hardware-backed Android Keystore AES-256-GCM secret storage.
 *
 * <p>Uses a non-exportable 256-bit AES-GCM master key in {@code AndroidKeyStore} with
 * per-encryption randomized 96-bit IVs and alias-bound GCM Additional Authenticated Data (AAD)
 * so stored ciphertexts cannot be swapped across aliases. Preference XML keys are Base64url-encoded
 * so arbitrary UTF-8 aliases never corrupt SharedPreferences XML serialization.
 */
public final class AndroidKeystore {
    private static final String ANDROID_KEYSTORE = "AndroidKeyStore";
    private static final String MASTER_KEY_ALIAS = "dev.willsmanley.blood.androidos.master_v1";
    private static final String PREFS_NAME = "blood_android_os_keystore_v1";
    private static final String CIPHER_TRANSFORMATION = "AES/GCM/NoPadding";
    private static final int GCM_TAG_BITS = 128;

    private final Object keyLock = new Object();

    private static void validateAlias(String alias) {
        if (alias == null || alias.isEmpty()) {
            throw new IllegalArgumentException("keystore alias cannot be empty");
        }
        for (int i = 0; i < alias.length(); i++) {
            char ch = alias.charAt(i);
            if (ch < 0x20 || ch == 0x7F) {
                throw new IllegalArgumentException("keystore alias contains an ASCII control character");
            }
        }
    }

    private static String prefsKeyForAlias(String alias) {
        byte[] utf8 = alias.getBytes(StandardCharsets.UTF_8);
        return "k_" + Base64.encodeToString(utf8, Base64.URL_SAFE | Base64.NO_WRAP | Base64.NO_PADDING);
    }

    public byte[] handleGet(Context ctx, WireCodec.Reader r) throws Exception {
        String alias = r.readString();
        r.finish();
        validateAlias(alias);
        byte[] plaintext = get(ctx, alias);
        WireCodec.Writer w = new WireCodec.Writer(plaintext == null ? 1 : plaintext.length + 5);
        w.writeOptBytes(plaintext);
        return WireCodec.ok(w.toByteArray());
    }

    public byte[] handlePut(Context ctx, WireCodec.Reader r) throws Exception {
        String alias = r.readString();
        byte[] value = r.readBytes();
        r.finish();
        validateAlias(alias);
        put(ctx, alias, value);
        return WireCodec.okEmpty();
    }

    public byte[] handleDelete(Context ctx, WireCodec.Reader r) {
        String alias = r.readString();
        r.finish();
        validateAlias(alias);
        boolean removed = delete(ctx, alias);
        return WireCodec.okBool(removed);
    }

    public byte[] get(Context ctx, String alias) throws Exception {
        validateAlias(alias);
        SharedPreferences prefs = ctx.getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE);
        String encoded = prefs.getString(prefsKeyForAlias(alias), null);
        if (encoded == null) {
            return null;
        }
        byte[] blob = Base64.decode(encoded, Base64.NO_WRAP);
        if (blob.length < 2) {
            throw new IllegalStateException("corrupt keystore blob");
        }
        int ivLen = blob[0] & 0xFF;
        if (ivLen < 12 || blob.length <= 1 + ivLen) {
            throw new IllegalStateException("corrupt keystore IV length");
        }
        byte[] iv = new byte[ivLen];
        System.arraycopy(blob, 1, iv, 0, ivLen);
        int ctLen = blob.length - 1 - ivLen;

        SecretKey key = getOrCreateMasterKey();
        Cipher cipher = Cipher.getInstance(CIPHER_TRANSFORMATION);
        cipher.init(Cipher.DECRYPT_MODE, key, new GCMParameterSpec(GCM_TAG_BITS, iv));
        cipher.updateAAD(alias.getBytes(StandardCharsets.UTF_8));
        return cipher.doFinal(blob, 1 + ivLen, ctLen);
    }

    public void put(Context ctx, String alias, byte[] value) throws Exception {
        validateAlias(alias);
        SecretKey key = getOrCreateMasterKey();
        Cipher cipher = Cipher.getInstance(CIPHER_TRANSFORMATION);
        cipher.init(Cipher.ENCRYPT_MODE, key);
        cipher.updateAAD(alias.getBytes(StandardCharsets.UTF_8));
        byte[] ciphertext = cipher.doFinal(value);
        byte[] iv = cipher.getIV();
        if (iv == null || iv.length == 0 || iv.length > 255) {
            throw new IllegalStateException("unexpected AES-GCM IV length");
        }

        byte[] blob = new byte[1 + iv.length + ciphertext.length];
        blob[0] = (byte) iv.length;
        System.arraycopy(iv, 0, blob, 1, iv.length);
        System.arraycopy(ciphertext, 0, blob, 1 + iv.length, ciphertext.length);

        String encoded = Base64.encodeToString(blob, Base64.NO_WRAP);
        SharedPreferences prefs = ctx.getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE);
        if (!prefs.edit().putString(prefsKeyForAlias(alias), encoded).commit()) {
            throw new IllegalStateException("failed to persist keystore entry");
        }
    }

    public boolean delete(Context ctx, String alias) {
        validateAlias(alias);
        SharedPreferences prefs = ctx.getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE);
        String key = prefsKeyForAlias(alias);
        if (!prefs.contains(key)) {
            return false;
        }
        return prefs.edit().remove(key).commit();
    }

    private SecretKey getOrCreateMasterKey() throws Exception {
        synchronized (keyLock) {
            KeyStore ks = KeyStore.getInstance(ANDROID_KEYSTORE);
            ks.load(null);
            KeyStore.Entry entry = ks.getEntry(MASTER_KEY_ALIAS, null);
            if (entry instanceof KeyStore.SecretKeyEntry) {
                return ((KeyStore.SecretKeyEntry) entry).getSecretKey();
            }
            KeyGenerator gen = KeyGenerator.getInstance(KeyProperties.KEY_ALGORITHM_AES, ANDROID_KEYSTORE);
            KeyGenParameterSpec spec = new KeyGenParameterSpec.Builder(
                MASTER_KEY_ALIAS,
                KeyProperties.PURPOSE_ENCRYPT | KeyProperties.PURPOSE_DECRYPT
            )
                .setBlockModes(KeyProperties.BLOCK_MODE_GCM)
                .setEncryptionPaddings(KeyProperties.ENCRYPTION_PADDING_NONE)
                .setKeySize(256)
                .setRandomizedEncryptionRequired(true)
                .build();
            gen.init(spec);
            return gen.generateKey();
        }
    }
}
