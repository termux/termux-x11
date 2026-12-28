package com.termux.x11;

// This interface is used by utility on termux side.
interface ICmdEntryInterface {
    ParcelFileDescriptor getXConnection();
    ParcelFileDescriptor getLogcatOutput();
    void reportFatalError(String message);
    oneway void windowChanged(in Surface surface);
    oneway void cursorWindowChanged(in Surface surface);
    boolean isProbing();
    void probeDrawn(int pixel);
}