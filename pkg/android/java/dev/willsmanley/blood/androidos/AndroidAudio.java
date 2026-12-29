package dev.willsmanley.blood.androidos;

import android.content.Context;
import android.media.AudioAttributes;
import android.media.AudioDeviceInfo;
import android.media.AudioFocusRequest;
import android.media.AudioManager;
import android.os.Build;
import java.util.List;

/**
 * Pure-Java Android {@link AudioManager} shim supporting audio focus, connected device
 * enumeration, active route inspection, and speaker/earpiece/Bluetooth/headset routing.
 */
public final class AndroidAudio {
    private static final int ROUTE_EARPIECE = 1;
    private static final int ROUTE_BLUETOOTH = 2;
    private static final int ROUTE_WIRED_HEADSET = 4;
    private static final int ROUTE_SPEAKER = 8;

    private final Object focusLock = new Object();
    private AudioFocusRequest activeFocusRequest;

    public byte[] handleRequestFocus(Context ctx, WireCodec.Reader r) {
        int focusKindTag = r.readU8();
        r.finish();

        AudioManager am = (AudioManager) ctx.getSystemService(Context.AUDIO_SERVICE);
        if (am == null) {
            throw new UnsupportedOperationException("AudioManager unavailable");
        }
        int gainType;
        switch (focusKindTag) {
            case 0:
                gainType = AudioManager.AUDIOFOCUS_GAIN;
                break;
            case 1:
                gainType = AudioManager.AUDIOFOCUS_GAIN_TRANSIENT;
                break;
            case 2:
                gainType = AudioManager.AUDIOFOCUS_GAIN_TRANSIENT_MAY_DUCK;
                break;
            case 3:
                gainType = AudioManager.AUDIOFOCUS_GAIN_TRANSIENT_EXCLUSIVE;
                break;
            default:
                throw new IllegalArgumentException("unknown audio focus kind tag: " + focusKindTag);
        }

        AudioAttributes attrs = new AudioAttributes.Builder()
            .setUsage(AudioAttributes.USAGE_MEDIA)
            .setContentType(AudioAttributes.CONTENT_TYPE_SPEECH)
            .build();
        AudioFocusRequest req = new AudioFocusRequest.Builder(gainType)
            .setAudioAttributes(attrs)
            .setOnAudioFocusChangeListener(change -> { })
            .build();

        int granted;
        synchronized (focusLock) {
            if (activeFocusRequest != null) {
                am.abandonAudioFocusRequest(activeFocusRequest);
            }
            granted = am.requestAudioFocus(req);
            activeFocusRequest = (granted == AudioManager.AUDIOFOCUS_REQUEST_GRANTED
                || granted == AudioManager.AUDIOFOCUS_REQUEST_DELAYED) ? req : null;
        }

        int outTag;
        if (granted == AudioManager.AUDIOFOCUS_REQUEST_GRANTED) {
            outTag = 0; // Granted
        } else if (granted == AudioManager.AUDIOFOCUS_REQUEST_DELAYED) {
            outTag = 1; // Delayed
        } else {
            outTag = 2; // Failed
        }
        WireCodec.Writer w = new WireCodec.Writer(1);
        w.writeU8(outTag);
        return WireCodec.ok(w.toByteArray());
    }

    public byte[] handleAbandonFocus(Context ctx, WireCodec.Reader r) {
        r.finish();
        AudioManager am = (AudioManager) ctx.getSystemService(Context.AUDIO_SERVICE);
        if (am == null) {
            throw new UnsupportedOperationException("AudioManager unavailable");
        }
        synchronized (focusLock) {
            if (activeFocusRequest != null) {
                am.abandonAudioFocusRequest(activeFocusRequest);
                activeFocusRequest = null;
            }
        }
        return WireCodec.okEmpty();
    }

    public byte[] handleListDevices(Context ctx, WireCodec.Reader r) {
        r.finish();
        AudioManager am = (AudioManager) ctx.getSystemService(Context.AUDIO_SERVICE);
        if (am == null) {
            throw new UnsupportedOperationException("AudioManager unavailable");
        }
        AudioDeviceInfo[] devices = am.getDevices(AudioManager.GET_DEVICES_ALL);
        int activeCommId = -1;
        if (Build.VERSION.SDK_INT >= 31) {
            AudioDeviceInfo comm = am.getCommunicationDevice();
            if (comm != null) {
                activeCommId = comm.getId();
            }
        }

        WireCodec.Writer w = new WireCodec.Writer(devices.length * 48 + 4);
        w.writeU32(devices.length);
        for (AudioDeviceInfo dev : devices) {
            w.writeString(Integer.toString(dev.getId()));
            CharSequence prod = dev.getProductName();
            w.writeString(prod == null ? "" : prod.toString());
            w.writeU8(mapDeviceKind(dev.getType()));
            w.writeBool(dev.isSink());
            w.writeBool(dev.isSource());
            w.writeBool(activeCommId != -1 && dev.getId() == activeCommId);
        }
        return WireCodec.ok(w.toByteArray());
    }

    @SuppressWarnings("deprecation")
    public byte[] handleActiveRoute(Context ctx, WireCodec.Reader r) {
        r.finish();
        AudioManager am = (AudioManager) ctx.getSystemService(Context.AUDIO_SERVICE);
        if (am == null) {
            throw new UnsupportedOperationException("AudioManager unavailable");
        }
        int routeMask = 0;
        if (Build.VERSION.SDK_INT >= 31) {
            AudioDeviceInfo comm = am.getCommunicationDevice();
            if (comm != null) {
                routeMask = deviceTypeToRouteMask(comm.getType());
            }
        }
        if (routeMask == 0) {
            if (am.isBluetoothScoOn()) {
                routeMask = ROUTE_BLUETOOTH;
            } else if (am.isSpeakerphoneOn()) {
                routeMask = ROUTE_SPEAKER;
            } else if (am.isWiredHeadsetOn()) {
                routeMask = ROUTE_WIRED_HEADSET;
            } else {
                routeMask = ROUTE_EARPIECE;
            }
        }
        WireCodec.Writer w = new WireCodec.Writer(4);
        w.writeU32(routeMask);
        return WireCodec.ok(w.toByteArray());
    }

    @SuppressWarnings("deprecation")
    public byte[] handleSetRoute(Context ctx, WireCodec.Reader r) {
        int routeMask = r.readU32();
        r.finish();
        AudioManager am = (AudioManager) ctx.getSystemService(Context.AUDIO_SERVICE);
        if (am == null) {
            throw new UnsupportedOperationException("AudioManager unavailable");
        }

        if (Build.VERSION.SDK_INT >= 31) {
            List<AudioDeviceInfo> available = am.getAvailableCommunicationDevices();
            AudioDeviceInfo target = null;
            for (AudioDeviceInfo info : available) {
                if (deviceTypeToRouteMask(info.getType()) == routeMask) {
                    target = info;
                    break;
                }
            }
            if (target == null) {
                return WireCodec.error(WireCodec.STATUS_UNAVAILABLE, "requested audio route device not available");
            }
            if (!am.setCommunicationDevice(target)) {
                return WireCodec.error(WireCodec.STATUS_HOST_ERROR, "AudioManager.setCommunicationDevice failed");
            }
            return WireCodec.okEmpty();
        }

        switch (routeMask) {
            case ROUTE_SPEAKER:
                am.stopBluetoothSco();
                am.setBluetoothScoOn(false);
                am.setSpeakerphoneOn(true);
                break;
            case ROUTE_BLUETOOTH:
                am.setSpeakerphoneOn(false);
                am.startBluetoothSco();
                am.setBluetoothScoOn(true);
                break;
            case ROUTE_EARPIECE:
            case ROUTE_WIRED_HEADSET:
                am.stopBluetoothSco();
                am.setBluetoothScoOn(false);
                am.setSpeakerphoneOn(false);
                break;
            default:
                throw new IllegalArgumentException("unsupported audio route mask: " + routeMask);
        }
        return WireCodec.okEmpty();
    }

    private static int mapDeviceKind(int type) {
        switch (type) {
            case AudioDeviceInfo.TYPE_BUILTIN_EARPIECE:
                return 1;
            case AudioDeviceInfo.TYPE_BUILTIN_SPEAKER:
                return 2;
            case AudioDeviceInfo.TYPE_WIRED_HEADSET:
                return 3;
            case AudioDeviceInfo.TYPE_WIRED_HEADPHONES:
                return 4;
            case AudioDeviceInfo.TYPE_BLUETOOTH_SCO:
                return 5;
            case AudioDeviceInfo.TYPE_BLUETOOTH_A2DP:
                return 6;
            case AudioDeviceInfo.TYPE_BLE_HEADSET:
            case AudioDeviceInfo.TYPE_BLE_SPEAKER:
                return 7;
            case AudioDeviceInfo.TYPE_USB_DEVICE:
            case AudioDeviceInfo.TYPE_USB_HEADSET:
                return 8;
            case AudioDeviceInfo.TYPE_HDMI:
                return 9;
            default:
                return 0;
        }
    }

    private static int deviceTypeToRouteMask(int type) {
        switch (type) {
            case AudioDeviceInfo.TYPE_BUILTIN_EARPIECE:
                return ROUTE_EARPIECE;
            case AudioDeviceInfo.TYPE_BLUETOOTH_SCO:
            case AudioDeviceInfo.TYPE_BLUETOOTH_A2DP:
            case AudioDeviceInfo.TYPE_BLE_HEADSET:
            case AudioDeviceInfo.TYPE_BLE_SPEAKER:
                return ROUTE_BLUETOOTH;
            case AudioDeviceInfo.TYPE_WIRED_HEADSET:
            case AudioDeviceInfo.TYPE_WIRED_HEADPHONES:
            case AudioDeviceInfo.TYPE_USB_HEADSET:
                return ROUTE_WIRED_HEADSET;
            case AudioDeviceInfo.TYPE_BUILTIN_SPEAKER:
                return ROUTE_SPEAKER;
            default:
                return 0;
        }
    }
}
