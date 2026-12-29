# blood-os

Cross-platform OS capability bindings for [Blood](https://github.com/anomalyco/blood) 0.0.26.

Write application code once against pure-Blood capability services in `os` (`caps: []`, zero FFI), test every flow deterministically offline with `provide { os.Memory }`, and swap platform backends at the binary entry point (`os.android`, `os.linux`, `os.ios`, `os.macos`).

## Workspace Packages & Verification Status

| Package | Path | Capabilities | Status | Verification |
| --- | --- | --- | --- | --- |
| `os` | `pkg/os` | Pure Blood (`caps: []`, zero FFI) | Verified | `blood check --all-errors`, `blood lint`, `blood test`, `blood test --release` |
| `os.android` | `pkg/android` | C23 JNI bridge + 11 pure-Java Android shims (API 28+) + R8 rules | Verified | `blood check`, `blood lint`, `blood test`, `blood test --release`, `android-arm64` `cdylib`, NDK C23 `-Wall -Wextra -Werror`, `javac -Xlint:all -Werror` (Android 35 & 37 SDKs) |
| `os.linux` | `pkg/linux` | C23 dynamic `libdbus-1` / `OpenURI` portal / `zenity` / Wayland-X11 / PipeWire-Pulse shim | Verified | `blood check`, `blood lint`, `blood test`, `blood test --release`, host `clang -std=c23 -Wall -Wextra -Werror` |
| `os.apple` | `pkg/apple/common` | Shared Darwin Objective-C bindings (`Foundation`, `CoreFoundation`, `Security`, `UserNotifications`, `LocalAuthentication`, `Contacts`, `CoreLocation`) via `pkg/objc` | Compile-checked (Apple SDK gated) | `blood check`, `blood lint`, `blood test` on Linux; runtime & linking require macOS/Xcode SDK |
| `os.ios` | `pkg/apple/ios` | iOS `UIPasteboard`, `UIKit`, `AVAudioSession`, `CallKit` + `os.apple` | Compile-checked (Apple SDK gated) | `blood check`, `blood lint`, `blood test` on Linux; `--target ios-arm64` linking & runtime require macOS/Xcode iOS SDK |
| `os.macos` | `pkg/apple/macos` | macOS `NSPasteboard`, `AppKit`, `NSWorkspace`, `NSOpenPanel`, CoreAudio mapping + `os.apple` | Compile-checked + IR-verified (Apple SDK gated) | `blood check`, `blood lint`, `blood test`, host-free `--target macos-arm64 --emit ir` on Linux; linking & runtime require macOS/Xcode SDK |

## OS Surface Support Matrix

Every cell below distinguishes **full** bindings, **partial** bindings (listing exact unimplemented methods), and **typed `Unavailable` fallbacks** honestly:

| Surface (`pkg/os`) | `os.Memory` | `os.android` | `os.linux` | `os.ios` (Apple SDK gated) | `os.macos` (Apple SDK gated) |
| --- | --- | --- | --- | --- | --- |
| `Keystore` | Full in-memory map | Full: Android Keystore AES-256-GCM + alias AAD (Base64url prefs key) | Full: Freedesktop Secret Service (`org.freedesktop.secrets`); returns `AuthFailed` when keyring is locked | Full: Security Keychain (`SecItemCopyMatching` + `CFDataGetBytes`/`CFRelease`, atomic `SecItemAdd`/`SecItemUpdate`, `SecItemDelete`) | Full: Security Keychain (`SecItemCopyMatching` + `CFDataGetBytes`/`CFRelease`, atomic `SecItemAdd`/`SecItemUpdate`, `SecItemDelete`) |
| `Clipboard` | Full in-memory + sensitive flag | Full: `ClipboardManager` + Android 13+ `EXTRA_IS_SENSITIVE` | Partial: Wayland (`wl-copy`/`wl-paste`) & X11 (`xclip`/`xsel`) plain text + clear; CLI tools do not advertise multi-MIME `sensitive` hints | Full: `UIPasteboard` (`setString:`, `setItems:options:` with `UIPasteboardOptionLocalOnly`, empty-items clear) | Full: `NSPasteboard` + `org.nspasteboard.ConcealedType` |
| `Notifications` | Full channels, active list, tap queue | Full: `NotificationManager` channels, actions, cancel, tap events | Full: `org.freedesktop.Notifications` D-Bus (`Notify`, `CloseNotification`, dynamic tag tracking) | Full: `UNUserNotificationCenter` (`addNotificationRequest:`, cancel, cancel_all) | Full: `UNUserNotificationCenter` (`addNotificationRequest:`, cancel, cancel_all) |
| `System` | Full haptics, share, URLs, photo/file pickers, permissions | Full: haptics, share sheet, allowlisted `open_url`, Photo Picker, SAF File Picker, runtime permissions | Partial: allowlisted `org.freedesktop.portal.OpenURI` / `xdg-open`, `zenity` file/photo chooser (ignores `mime_types`), no-op haptics, `share` returns `Unavailable` | Partial: `UIKit` haptics & allowlisted `openURL`; `share`, `pick_photo`, `pick_file`, and generic permission queries return `Unavailable` (require host `UIViewController` / domain services) | Partial: `AppKit` haptics, `NSWorkspace.openURL`, `NSOpenPanel` URI/name (`bytes`/`size_bytes` omitted); `share` and generic permission queries return `Unavailable` |
| `Biometrics` | Full availability + prompt spy | Full UI confirmation: `BiometricManager` + `BiometricPrompt` (`BIOMETRIC_STRONG` enforced on API 30+; no `CryptoObject` binding; device credential requires API 29+) | Typed `Unavailable` fallback | Partial: `LAContext.canEvaluatePolicy` availability implemented; interactive `authenticate` returns `Unavailable` (requires Xcode SDK async reply bridge) | Partial: `LAContext.canEvaluatePolicy` availability implemented; interactive `authenticate` returns `Unavailable` (requires Xcode SDK async reply bridge) |
| `Contacts` | Full contacts + call log filter | Full: `ContactsContract` + `CallLog.Calls` | Typed `Unavailable` fallback | Partial: `CNContactStore` authorization check implemented; contact enumeration block returns `Unavailable` (call log unavailable on Apple) | Partial: `CNContactStore` authorization check implemented; contact enumeration block returns `Unavailable` (call log unavailable on Apple) |
| `Audio` | Full focus, devices, route | Full: `AudioManager` focus, device enumeration, active route, speaker/headset/BT routing | Full: PipeWire / PulseAudio (`pactl`) sink list, active route, and default sink switch (`--` guarded); focus is desktop no-op | Full: `AVAudioSession` active/focus, route ports, active route, speaker override (`NSUInteger`) | Partial: CoreAudio transport fourCC mapping & desktop focus no-op; `list_devices`/`active_route`/`set_route` return `Unavailable` (require CoreAudio Xcode SDK runtime) |
| `Location` | Full permission state + WGS-84 fix | Full: `LocationManager` (zero Play Services; coarse queries skip `GPS` and `PASSIVE_PROVIDER`) | Typed `Unavailable` fallback | Full: `CLLocationManager` (`authorizationStatus`, `accuracyAuthorization`, last-known `CLLocationCoordinate2D`, altitude, `timeIntervalSince1970`) | Full: `CLLocationManager` (`authorizationStatus`, `accuracyAuthorization`, last-known `CLLocationCoordinate2D`, altitude, `timeIntervalSince1970`) |
| `Telecom` | Full active calls, commands, audio | Full (optional): `BloodInCallService` + default-dialer role | Typed `Unavailable` fallback | Partial: `CXCallObserver` active calls + `AVAudioSession` audio state & route override; `send_command` & `set_muted` return `Unavailable` (require app-owned `CXProvider` host) | Typed `Unavailable` fallback |

> **Security invariant:** `os.validate_open_url` enforces a strict URL scheme allowlist (`http`, `https`, `mailto`, `tel`, `geo`, `sms`) in pure Blood and again inside both the Android Java and Linux C23 shims, rejecting `file:`, `content:`, `intent:`, `javascript:`, embedded NUL bytes, and schemeless inputs. `os.validate_keystore_alias` rejects empty aliases, aliases exceeding 256 bytes, and all ASCII control characters (`0x00..0x1F`, `0x7F`).

## Quickstart

### 1. Write Portable Application Logic (`pkg/os` only)

```blood
pub fn save_and_copy_otp(token: str, otp: str) needs { os.Keystore, os.Clipboard } fails { os.Error } {
    os.Keystore.put_str("session_token", token)?
    os.Clipboard.set_sensitive(otp, "Verification code")?
}
```

### 2. Test Offline with Zero FFI (`provide { os.Memory }`)

```blood
test "stores token and copies OTP with sensitive flag" {
    provide { os.Memory } {
        save_and_copy_otp("example-token", "482910")?
        assert os.Keystore.get_str("session_token")? == .Some("example-token")
        assert os.ClipboardControl.last_entry() is .Some(e) && e.sensitive && e.text == "482910"
    }
}
```

### 3. Wire Your Target Backend at Entry

- **Android:** call `os.android.register_jni(vm)` in `JNI_OnLoad`, attach `AndroidOsHost.attach(this)` in your `Activity`, and run inside `provide { os.android.BridgeNative, os.android.Live } { ... }`.
- **Linux desktop:** run inside `provide { os.linux.BridgeNative, os.linux.LiveDesktop } { ... }` (or `os.linux.Live` for all 9 surfaces including typed `Unavailable` fallbacks).
- **iOS:** run inside `provide { objc.Runtime, objc.TryRuntime, objc.ArcRuntime, objc.DarwinArc, objc.DarwinAutoreleasePool, os.apple.FoundationObjc, ..., os.ios.Live } { ... }` on macOS/Xcode.
- **macOS:** wire `os.macos.Live` with the Darwin `objc` runtime layers on macOS/Xcode.

## Android / Gradle Integration

All 11 Android shims under `pkg/android/java/dev/willsmanley/blood/androidos/` are pure Java targeting Android API 28+ with zero Kotlin stdlib, AndroidX, or Play Services dependencies:

```kotlin
// app/build.gradle.kts
android {
    compileSdk = 35
    defaultConfig { minSdk = 28 }
    sourceSets["main"].java.srcDir("../third_party/blood-os/pkg/android/java")
    buildTypes {
        release {
            isMinifyEnabled = true
            proguardFiles(
                getDefaultProguardFile("proguard-android-optimize.txt"),
                "proguard-rules.pro",
                "../third_party/blood-os/pkg/android/consumer-rules.pro",
            )
        }
    }
}
```

Forward Activity callbacks to `AndroidOsHost`:
- `AndroidOsHost.attach(this)` in `onCreate` and `AndroidOsHost.detach(this)` in `onDestroy`
- `AndroidOsHost.onNewIntent(intent)` in `onNewIntent` (notification deep links)
- `AndroidOsHost.onActivityResult(requestCode, resultCode, data)` in `onActivityResult` (photo picker, SAF file picker, default-dialer role)
- `AndroidOsHost.onRequestPermissionsResult(requestCode, permissions, grantResults)` in `onRequestPermissionsResult`

Background-thread calls to `pick_photo`, `pick_file`, and `request_permissions` return synchronously without emitting duplicate `EV_*` events; main-thread calls launch non-blockingly and deliver results via `os.android.poll_event()`.

### Auto Backup Exclusion for `AndroidKeystore`

`AndroidKeystore` stores AES-256-GCM ciphertexts in `blood_android_os_keystore_v1.xml` under a non-exportable `AndroidKeyStore` master key. Exclude it from Android Auto Backup (`backup_rules.xml` and `data_extraction_rules.xml`) so restored devices never load undecryptable ciphertexts.

### Optional `BloodInCallService`

Only declare `dev.willsmanley.blood.androidos.BloodInCallService` in `AndroidManifest.xml` if your app acts as a dialer or in-call UI.

## Linux Desktop Notes

`pkg/linux/native/linux_os_shim.c` compiles cleanly with `-std=c23 -Wall -Wextra -Werror` and zero distro-specific header paths:
- Dynamically loads `libdbus-1.so.3` at runtime via `dlopen` (caching a single shared session bus connection and checking every D-Bus iterator operation) for Freedesktop Secret Service (`org.freedesktop.secrets`), `org.freedesktop.Notifications`, and `org.freedesktop.portal.OpenURI`.
- Detects locked Secret Service collections and returns `os.Error.AuthFailed` instead of silent data loss or false `.None`/`false`.
- Uses `SIGPIPE`-safe `fork` + `execvp` (never shell invocation) for Wayland (`wl-copy`/`wl-paste`), X11 (`xclip`/`xsel`), `xdg-open`, `zenity`, and PipeWire/PulseAudio (`pactl`).
- On headless machines without a desktop session bus, calls fail closed with typed `os.Error.Unavailable`.

## Apple (`os.ios` / `os.macos`) Notes

- `pkg/apple/common`, `pkg/apple/ios`, and `pkg/apple/macos` depend on Blood's official `pkg/objc` (`Dep { name: "objc", source: .Blood, allow_ffi: true }`).
- Runtime verification, Darwin framework linking (`UIKit`, `AppKit`, `CoreFoundation`, `Security`, `UserNotifications`, `LocalAuthentication`, `Contacts`, `CoreLocation`, `AVFAudio`, `CallKit`), and `--target ios-arm64` builds require macOS with Xcode SDK (`BLOOD_IOS_SDK`).
- Note on Blood 0.0.26 `pkg/objc`: as documented in upstream `pkg/objc/README.md`, bare `blood check` over fetched `objc` trips on unused `std.Unsafe` helpers in upstream `class_builder.blood`; pass the workspace member paths (`blood check --all-errors pkg/os/ pkg/android/ pkg/linux/ pkg/apple/common/ pkg/apple/ios/ pkg/apple/macos/`) and run `blood test` across the full workspace.

## Development & Verification

```sh
# Lock dependencies
blood pkg lock

# Typecheck and lint every workspace member
blood check --all-errors pkg/os/ pkg/android/ pkg/linux/ pkg/apple/common/ pkg/apple/ios/ pkg/apple/macos/
blood lint pkg/os/ pkg/android/ pkg/linux/ pkg/apple/common/ pkg/apple/ios/ pkg/apple/macos/

# Run all workspace unit tests (debug and release)
blood test
blood test --release

# Cross-compile Android ARM64 cdylib (requires ANDROID_NDK_HOME)
blood build os.android --target android-arm64 --emit cdylib -o build/libos_android.so

# Compile Android Java shims with all warnings treated as errors
javac -Xlint:all -Werror -cp "$ANDROID_HOME/platforms/android-35/android.jar" \
    -d build/classes pkg/android/java/dev/willsmanley/blood/androidos/*.java

# Verify C23 shims under strict flags
"$ANDROID_NDK_HOME/toolchains/llvm/prebuilt/linux-x86_64/bin/aarch64-linux-android28-clang" \
    -std=c23 -Wall -Wextra -Werror -c pkg/android/native/android_os_jni.c -Ipkg/android/native -o build/android_os_jni.o
clang -std=c23 -Wall -Wextra -Werror -c pkg/linux/native/linux_os_shim.c -Ipkg/linux/native -o build/linux_os_shim.o

# Emit macOS ARM64 LLVM IR shards host-free on Linux
blood build os.macos.abi_version --target macos-arm64 --emit ir -o build/os_macos_ir
```

## License

MIT — see [LICENSE](LICENSE).
