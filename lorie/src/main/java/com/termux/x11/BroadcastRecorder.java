package com.termux.x11;

import android.annotation.SuppressLint;
import android.os.Binder;
import android.os.IBinder;
import android.os.Parcel;
import android.os.RemoteException;

import java.lang.reflect.Field;

// Records transactions as "<descriptor> <code> <flags> <token>... .", a token being a hex word, B (the recorded
// binder), <TAG> (the placeholder string) or L<hex> (length of a bundle holding the placeholder, not counting it).
class BroadcastRecorder extends Binder {
    private static final int BINDER_TYPE_BINDER = 0x73622a85;
    private static final int BUNDLE_MAGIC = 0x4c444e42, BUNDLE_MAGIC_NATIVE = 0x4c444e44;
    private static final String RECEIVER = "android.content.IIntentReceiver";

    static class Session {
        final StringBuilder out = new StringBuilder();
        final IBinder self;
        final String placeholder;
        String error;

        Session(IBinder self, String placeholder) {
            this.self = self;
            this.placeholder = placeholder;
        }
    }

    private final String descriptor;
    private final Session session;

    private BroadcastRecorder(String descriptor, Session session) {
        this.descriptor = descriptor;
        this.session = session;
        attachInterface(null, descriptor);
    }

    @SuppressLint({"PrivateApi", "DiscouragedPrivateApi"})
    static void install(Session session) throws Exception {
        Object manager = Class.forName("android.app.ActivityManagerNative").getMethod("asInterface", IBinder.class)
                .invoke(null, new BroadcastRecorder("android.app.IActivityManager", session));
        Field singleton;
        try {
            singleton = android.app.ActivityManager.class.getDeclaredField("IActivityManagerSingleton");
        } catch (NoSuchFieldException e) {
            singleton = Class.forName("android.app.ActivityManagerNative").getDeclaredField("gDefault");
        }
        singleton.setAccessible(true);
        Field instance = Class.forName("android.util.Singleton").getDeclaredField("mInstance");
        instance.setAccessible(true);
        instance.set(singleton.get(null), manager);
    }

    @Override
    protected boolean onTransact(int code, Parcel data, Parcel reply, int flags) {
        Parcel sample = Parcel.obtain();
        sample.writeInterfaceToken(descriptor);
        int header = sample.dataSize();
        sample.writeStrongBinder(null);
        int[] nullBinder = words(sample, header);
        sample.setDataPosition(header);
        sample.setDataSize(header);
        if (session.placeholder != null)
            sample.writeString(session.placeholder);
        int[] tag = words(sample, header);
        sample.recycle();

        int[] words = words(data, header);
        boolean[] tagged = new boolean[words.length];
        for (int i = 0; tag.length > 0 && i + tag.length <= words.length; i++)
            tagged[i] = matches(words, i, tag);

        StringBuilder t = new StringBuilder();
        t.append(descriptor).append(' ').append(code).append(' ').append(flags);
        for (int i = 0; i < words.length && session.error == null; ) {
            IBinder binder = i + nullBinder.length <= words.length && (words[i] == BINDER_TYPE_BINDER || words[i] == 0)
                    ? binderAt(data, header + i * 4) : null;
            if (tagged[i]) {
                t.append(" <TAG>");
                i += tag.length;
            } else if (binder == session.self) {
                t.append(" B");
                i += nullBinder.length;
            } else if (binder != null && RECEIVER.equals(descriptorOf(binder))) {
                for (int word : nullBinder)
                    t.append(' ').append(Integer.toHexString(word));
                i += nullBinder.length;
            } else if (binder != null) {
                session.error = "unexpected binder " + descriptorOf(binder) + " in " + descriptor + " transaction " + code;
            } else if (holdsTag(words, i, tagged)) {
                t.append(" L").append(Integer.toHexString(words[i] - tag.length * 4));
                i++;
            } else
                t.append(' ').append(Integer.toHexString(words[i++]));
        }
        session.out.append(t).append(" .\n");

        if (reply != null) {
            reply.writeNoException();
            reply.writeStrongBinder(new BroadcastRecorder("android.content.IIntentSender", session));
        }
        return true;
    }

    private static int[] words(Parcel parcel, int from) {
        int[] words = new int[(parcel.dataSize() - from) / 4];
        parcel.setDataPosition(from);
        for (int i = 0; i < words.length; i++)
            words[i] = parcel.readInt();
        return words;
    }

    private static boolean matches(int[] words, int at, int[] sequence) {
        for (int i = 0; i < sequence.length; i++)
            if (words[at + i] != sequence[i])
                return false;
        return true;
    }

    // Whether words[at] is the length of a bundle that contains the tag placeholder.
    private static boolean holdsTag(int[] words, int at, boolean[] tagged) {
        if (at + 1 >= words.length || (words[at + 1] != BUNDLE_MAGIC && words[at + 1] != BUNDLE_MAGIC_NATIVE))
            return false;
        for (int i = at + 2; i < Math.min(words.length, at + 2 + words[at] / 4); i++)
            if (tagged[i])
                return true;
        return false;
    }

    // Reading the binder checks the Parcel's object table, so data that only looks like a binder object yields null.
    // Plain reads of a non-null binder object return zeroes on Android 13+, that is why zero words are candidates too.
    private static IBinder binderAt(Parcel data, int position) {
        data.setDataPosition(position);
        return data.readStrongBinder();
    }

    private static String descriptorOf(IBinder binder) {
        try {
            return binder.getInterfaceDescriptor();
        } catch (RemoteException e) {
            return null;
        }
    }
}
