-keepattributes SourceFile,LineNumberTable

# Keep classes/members referenced from JNI (FindClass/GetMethodID/RegisterNatives) + main entrypoint
-keep class com.termux.x11.LorieView {
    native <methods>;
    void resetIme();
}

-keep class com.termux.x11.LorieView$CriticalNativeProbe {
    native <methods>;
}

-keep class com.termux.x11.CmdEntryPoint {
    public static void main(java.lang.String[]);
}

-keep class com.termux.x11.LorieBinder {
    <init>(java.lang.String);
    native <methods>;
    static android.os.IBinder transact(android.os.IBinder, java.lang.String, int, int, long[], android.os.IBinder);
    static android.os.IBinder getService(java.lang.String);
    static android.view.Surface readSurface(android.os.Parcel);
    static void writeFileDescriptor(android.os.Parcel, int);
}

# CmdEntryPoint reaches these hidden framework classes via reflection; they
# exist at runtime but aren't in the public SDK stub jar R8 resolves against.
-dontwarn android.app.ActivityThread
-dontwarn android.app.ContextImpl
-dontwarn android.app.IActivityManager
-dontwarn android.content.IIntentReceiver
-dontwarn android.content.IIntentReceiver$Stub
-dontwarn android.content.IIntentSender
-dontwarn android.content.pm.IPackageManager

-keepclassmembers class com.termux.x11.** {
    void performReceive(android.content.Intent, int, java.lang.String, android.os.Bundle, boolean, boolean, int);
}

# Keep Preference subclasses' onSetInitialValue for reflective calls
-keepclassmembers class * extends android.preference.Preference {
    void onSetInitialValue(boolean, java.lang.Object);
}
