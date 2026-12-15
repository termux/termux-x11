package com.termux.x11;

import static android.system.Os.getuid;

import android.annotation.SuppressLint;
import android.app.IActivityManager;
import android.app.PendingIntent;
import android.content.Context;
import android.content.IIntentReceiver;
import android.content.IIntentSender;
import android.content.Intent;
import android.os.Binder;
import android.os.Build;
import android.os.Bundle;
import android.os.Handler;
import android.os.IBinder;
import android.os.Looper;
import android.os.ParcelFileDescriptor;
import android.os.RemoteException;
import android.util.Log;
import android.view.Surface;

import androidx.annotation.Keep;

import dalvik.annotation.optimization.CriticalNative;

import java.io.OutputStream;
import java.io.PrintStream;
import java.lang.reflect.Method;
import java.net.URL;

@Keep @SuppressLint({"StaticFieldLeak", "UnsafeDynamicallyLoadedCode"})
public class CmdEntryPoint extends ICmdEntryInterface.Stub {
    public static final String ACTION_START = "com.termux.x11.CmdEntryPoint.ACTION_START";
    public static final String EXTRA_DOCUMENT_TAG = "document_tag";
    static final Handler handler;
    public static Context ctx;
    private final Intent intent = createIntent(this);
    private boolean broadcastPending;

    /**
     * Command-line entry point.
     *
     * @param args The command-line arguments
     */
    public static void main(String[] args) {
        try {
            Method setExitWithoutCleanup = Class.forName("com.android.internal.os.RuntimeInit").getDeclaredMethod("nativeSetExitWithoutCleanup", boolean.class);
            setExitWithoutCleanup.setAccessible(true);
            setExitWithoutCleanup.invoke(null, true);
        } catch (ReflectiveOperationException e) {
            Log.e("CmdEntryPoint", "Failed to disable static destructors at exit", e);
        }

        if (args.length > 0 && "--client-info".equals(args[0]))
            System.exit(printClientInfo(args) ? 0 : 1);

        initEntryPoint();
        android.util.Log.i("CmdEntryPoint", "commit " + BuildConfig.COMMIT);
        handler.post(() -> new CmdEntryPoint(args));
        Looper.loop();
    }

    CmdEntryPoint(String[] args) {
        if (!start(args))
            System.exit(1);
    }

    // Called from native once OsVendorInit() resolves the "-tag" argument, if any.
    void setDocumentTag(String tag) {
        if (tag != null)
            intent.putExtra(EXTRA_DOCUMENT_TAG, tag);
    }

    @SuppressLint({"WrongConstant", "PrivateApi"})
    private static Intent createIntent(IBinder binder) {
        // We should not care about multiple instances, it should be called only by `Termux:X11` app
        // which is single instance...
        Bundle bundle = new Bundle();
        bundle.putBinder(null, binder);

        Intent intent = new Intent(ACTION_START);
        intent.putExtra(null, bundle);
        intent.setPackage(BuildConfig.APPLICATION_ID);

        if (getuid() == 0 || getuid() == 2000)
            intent.setFlags(0x00400000 /* FLAG_RECEIVER_FROM_SHELL */);

        return intent;
    }

    private void sendBroadcast() {
        // Called from native (the X server thread) on every knock on the port; coalesce
        // bursts into a single broadcast fired 250ms later.
        synchronized (this) {
            if (broadcastPending)
                return;
            broadcastPending = true;
        }
        handler.postDelayed(() -> {
            synchronized (this) { broadcastPending = false; }
            sendBroadcast(intent);
        }, 250);
    }

    static void sendBroadcast(Intent intent) {
        try {
            ctx.sendBroadcast(intent);
        } catch (Exception e) {
            if (e instanceof NullPointerException && ctx == null)
                Log.i("Broadcast", "Context is null, falling back to manual broadcasting");
            else
                Log.e("Broadcast", "Falling back to manual broadcasting, failed to broadcast intent through Context:", e);
            sendBroadcastManually(intent);
        }
    }

    private static void sendBroadcastManually(Intent intent) {
        String packageName;
        try {
            packageName = android.app.ActivityThread.getPackageManager().getPackagesForUid(getuid())[0];
        } catch (RemoteException ex) {
            throw new RuntimeException(ex);
        }
        IActivityManager am;
        try {
            //noinspection JavaReflectionMemberAccess
            am = (IActivityManager) android.app.ActivityManager.class
                    .getMethod("getService")
                    .invoke(null);
        } catch (Exception e2) {
            try {
                am = (IActivityManager) Class.forName("android.app.ActivityManagerNative")
                        .getMethod("getDefault")
                        .invoke(null);
            } catch (Exception e3) {
                throw new RuntimeException(e3);
            }
        }

        assert am != null;
        IIntentSender sender = am.getIntentSender(1, packageName, null, null, 0, new Intent[] { intent },
                null, PendingIntent.FLAG_CANCEL_CURRENT | PendingIntent.FLAG_ONE_SHOT, null, 0);
        IIntentReceiver receiver = new IIntentReceiver.Stub() {
            @Override public void performReceive(Intent i, int r, String d, Bundle e, boolean o, boolean s, int a) {}
        };
        // The signature differs between Android versions (7.x has no whitelist token), so arguments go by parameter type.
        try {
            for (java.lang.reflect.Method send : IIntentSender.class.getMethods()) {
                if (!"send".equals(send.getName()))
                    continue;
                Class<?>[] types = send.getParameterTypes();
                Object[] args = new Object[types.length];
                for (int i = 0; i < types.length; i++)
                    args[i] = types[i].isPrimitive() ? java.lang.reflect.Array.get(java.lang.reflect.Array.newInstance(types[i], 1), 0)
                            : types[i] == Intent.class ? intent : types[i] == IIntentReceiver.class ? receiver : null;
                send.invoke(sender, args);
                return;
            }
            throw new NoSuchMethodException("IIntentSender.send");
        } catch (Exception ex) {
            throw new RuntimeException(ex);
        }
    }

    // In some cases Android Activity part can not connect opened port.
    // In this case opened port works like a lock file.
    private void sendBroadcastDelayed() {
        if (!connected())
            sendBroadcast(intent);

        handler.postDelayed(this::sendBroadcastDelayed, 1000);
    }

    /** @noinspection DataFlowIssue*/
    @SuppressLint("DiscouragedPrivateApi")
    public static Context createContext() {
        Context context;
        PrintStream err = System.err;
        try {
            java.lang.reflect.Field f = Class.forName("sun.misc.Unsafe").getDeclaredField("theUnsafe");
            f.setAccessible(true);
            Object unsafe = f.get(null);
            // Hiding harmless framework errors, like this:
            // java.io.FileNotFoundException: /data/system/theme_config/theme_compatibility.xml: open failed: ENOENT (No such file or directory)
            System.setErr(new PrintStream(new OutputStream() { public void write(int arg0) {} }));
            if (System.getenv("OLD_CONTEXT") != null) {
                context = android.app.ActivityThread.systemMain().getSystemContext();
            } else {
                context = ((android.app.ActivityThread) Class.
                        forName("sun.misc.Unsafe").
                        getMethod("allocateInstance", Class.class).
                        invoke(unsafe, android.app.ActivityThread.class))
                        .getSystemContext();
            }
        } catch (Exception e) {
            Log.e("Context", "Failed to instantiate context:", e);
            context = null;
        } finally {
            System.setErr(err);
        }
        return context;
    }

    public native boolean start(String[] args);
    public native void windowChanged(Surface surface);
    public native void cursorWindowChanged(Surface surface);
    public static native boolean isCursorOverlayEnabled();
    public static native void setCursorOverlayEnabled(boolean enabled);
    public static native void setCursorScale(float scale);
    public native ParcelFileDescriptor getXConnection();
    public native ParcelFileDescriptor getLogcatOutput();
    public native void reportFatalError(String message);
    public boolean isProbing() { return false; }
    public void probeDrawn(int pixel) {}
    @CriticalNative private static native boolean connected();

    static {
        try {
            if (Looper.getMainLooper() == null)
                Looper.prepareMainLooper();
        } catch (Exception e) {
            Log.e("CmdEntryPoint", "Something went wrong when preparing MainLooper", e);
        }
        handler = new Handler();
    }

    // Path of the APK this class was loaded from; its native libraries are reachable as "<apk>!/lib/<abi>/<library>".
    private static String apkPath() {
        ClassLoader loader = CmdEntryPoint.class.getClassLoader();
        URL res = loader != null ? loader.getResource("AndroidManifest.xml") : null;
        String path = res != null ? res.getFile().replace("file:", "") : null;
        return path != null && path.contains("!/") ? path.substring(0, path.indexOf("!/")) : null;
    }

    // Records one way of sending the intent; a way that throws is dropped whole so no half of it gets replayed.
    private static BroadcastRecorder.Session record(Intent intent, IBinder self, String tag, boolean manually) throws Exception {
        BroadcastRecorder.Session session = new BroadcastRecorder.Session(self, tag);
        BroadcastRecorder.install(session);
        try {
            if (manually)
                sendBroadcastManually(intent);
            else if (ctx != null)
                ctx.sendBroadcast(intent);
        } catch (Exception e) {
            Log.w("CmdEntryPoint", "Not recording the " + (manually ? "manual" : "Context") + " broadcast", e);
            session.out.setLength(0);
        }
        return session;
    }

    // Records sending the intent through Context and, after a "|" line, manually; null if it could not be recorded cleanly.
    private static String recordBroadcast(Intent intent, Binder self, String placeholder) throws Exception {
        BroadcastRecorder.Session direct = record(intent, self, placeholder, false), manual = record(intent, self, placeholder, true);

        String error = direct.error != null ? direct.error : manual.error;
        String recording = direct.out + "|\n" + manual.out;
        if (error == null && direct.out.length() + manual.out.length() == 0)
            error = "nothing was sent";
        if (error == null && placeholder != null && !recording.contains(" <TAG> "))
            error = "the placeholder was not found";
        if (error != null)
            System.err.println("Failed to record the " + intent.getAction() + " broadcast: " + error);
        return error == null ? recording : null;
    }

    private static String recordStart(String tag) throws Exception {
        Binder self = new Binder();
        Intent intent = createIntent(self);
        if (tag != null)
            intent.putExtra(EXTRA_DOCUMENT_TAG, tag);
        return recordBroadcast(intent, self, tag);
    }

    private static String recordPreference() throws Exception {
        String placeholder = "termux-x11-preference-request-placeholder";
        Binder self = new Binder();
        Intent intent = LoriePreferences.Receiver.createIntent(self);
        intent.putExtra(LoriePreferences.Receiver.EXTRA_REQUEST, placeholder);
        return recordBroadcast(intent, self, placeholder);
    }

    // Prints the APK path and, separated by "-" lines, the recorded ACTION_START broadcast, the one with a tag
    // placeholder and the CHANGE_PREFERENCE one with a request placeholder.
    private static boolean printClientInfo(String[] args) {
        if (args.length > 1)
            return false;
        String path = apkPath();

        String untagged = null, tagged = null, preference = null;
        try {
            ctx = createContext();
            untagged = recordStart(null);
            tagged = recordStart("termux-x11-document-tag-placeholder");
            preference = recordPreference();
        } catch (Exception e) {
            Log.e("CmdEntryPoint", "Failed to record the broadcast", e);
        }
        if (path == null || untagged == null || tagged == null || preference == null)
            return false;
        System.out.print(path + "\n" + untagged + "-\n" + tagged + "-\n" + preference);
        return true;
    }

    private static void initEntryPoint() {
        ctx = createContext();

        String path = "lib/" + (android.os.Process.is64Bit() ? Build.SUPPORTED_64_BIT_ABIS[0] : Build.SUPPORTED_32_BIT_ABIS[0]) + "/libXlorie.so";
        ClassLoader loader = CmdEntryPoint.class.getClassLoader();
        URL res = loader != null ? loader.getResource(path) : null;
        String libPath = res != null ? res.getFile().replace("file:", "") : null;
        if (libPath != null) {
            try {
                System.load(libPath);
            } catch (Exception e) {
                Log.e("CmdEntryPoint", "Failed to dlopen " + libPath, e);
                System.err.println("Failed to load native library.");
                System.exit(134);
            }
        }
    }
}
