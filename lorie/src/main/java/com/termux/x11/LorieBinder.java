package com.termux.x11;

import android.os.Binder;
import android.os.IBinder;
import android.os.Parcel;
import android.os.ParcelFileDescriptor;
import android.os.RemoteException;
import android.view.Surface;

import java.io.IOException;

// Local binder of a native transport running in its own Java VM; transactions go to the native handler.
class LorieBinder extends Binder {
    private static final long SELF_BINDER = -1;
    private final String descriptor;

    LorieBinder(String descriptor) {
        this.descriptor = descriptor;
        attachInterface(null, descriptor);
    }

    @Override
    protected boolean onTransact(int code, Parcel data, Parcel reply, int flags) throws RemoteException {
        if (code < FIRST_CALL_TRANSACTION || code > LAST_CALL_TRANSACTION)
            return super.onTransact(code, data, reply, flags);
        data.enforceInterface(descriptor);
        return transactNative(code, data, reply);
    }

    private static native boolean transactNative(int code, Parcel data, Parcel reply);

    static Surface readSurface(Parcel parcel) {
        return parcel.readInt() != 0 ? Surface.CREATOR.createFromParcel(parcel) : null;
    }

    static void writeFileDescriptor(Parcel parcel, int fd) throws IOException {
        if (fd == -1) {
            parcel.writeInt(0);
            return;
        }
        try (ParcelFileDescriptor descriptor = ParcelFileDescriptor.fromFd(fd)) {
            parcel.writeInt(1);
            descriptor.writeToParcel(parcel, 0);
        }
    }

    static IBinder transact(IBinder target, String descriptor, int code, int flags, long[] words, IBinder self) throws RemoteException {
        Parcel data = Parcel.obtain(), reply = Parcel.obtain();
        try {
            data.writeInterfaceToken(descriptor);
            for (long word : words)
                if (word == SELF_BINDER)
                    data.writeStrongBinder(self);
                else
                    data.writeInt((int) word);
            if (!target.transact(code, data, reply, flags))
                throw new RemoteException("transaction " + code + " was not handled");
            if ((flags & IBinder.FLAG_ONEWAY) != 0)
                return null;
            reply.readException();
            return reply.readStrongBinder();
        } finally {
            data.recycle();
            reply.recycle();
        }
    }

    static IBinder getService(String name) throws ReflectiveOperationException {
        return (IBinder) Class.forName("android.os.ServiceManager").getMethod("getService", String.class).invoke(null, name);
    }
}
