# R8 / ProGuard keep rules for blood-os Android backend (`os.android`, safe under R8 full mode).
# Include this file in your Android module's build.gradle.kts proguardFiles.

# Entry point looked up by native/android_os_jni.c via JNI FindClass + GetStaticMethodID + RegisterNatives.
-keep class dev.willsmanley.blood.androidos.AndroidOsHost {
    public static byte[] dispatch(int, byte[]);
    private static native void nativePushEvent(int, byte[]);
    public static void init(android.content.Context);
    public static void attach(android.app.Activity);
    public static void detach(android.app.Activity);
    public static boolean onNewIntent(android.content.Intent);
    public static boolean onRequestPermissionsResult(int, java.lang.String[], int[]);
    public static boolean onActivityResult(int, int, android.content.Intent);
}

# Keep optional InCallService subclass/component instantiated by Android Telecom framework.
-keep public class dev.willsmanley.blood.androidos.BloodInCallService {
    public <init>();
}
-keep public class * extends dev.willsmanley.blood.androidos.BloodInCallService {
    public <init>();
}

# Preserve Throwable.getMessage() used by native/android_os_jni.c when capturing host exceptions.
-keepclassmembers class java.lang.Throwable {
    public java.lang.String getMessage();
}
