package com.termux.x11;

import java.util.Arrays;

/**
 * Small, dependency-free latency ring used by the display and the host
 * Diagnostics screen. All timestamps are CLOCK_MONOTONIC nanoseconds.
 */
public final class LatencyTracker {
    private static final int CAPACITY = 256;

    private static final long[] inputToFrame = new long[CAPACITY];
    private static final long[] inputToCursor = new long[CAPACITY];
    private static int frameCount;
    private static int cursorCount;
    private static int frameIndex;
    private static int cursorIndex;
    private static long lastInputNanos;
    private static boolean cursorOverlay;

    private LatencyTracker() {
    }

    public static synchronized void onInput(long nanos) {
        lastInputNanos = nanos;
    }

    public static synchronized void onNativeCursor(long nanos) {
        if (lastInputNanos > 0 && nanos >= lastInputNanos) {
            inputToCursor[cursorIndex] = nanos - lastInputNanos;
            cursorIndex = (cursorIndex + 1) % CAPACITY;
            if (cursorCount < CAPACITY) cursorCount++;
        }
    }

    public static synchronized void onFrameCommit(long nanos) {
        if (lastInputNanos > 0 && nanos >= lastInputNanos) {
            inputToFrame[frameIndex] = nanos - lastInputNanos;
            frameIndex = (frameIndex + 1) % CAPACITY;
            if (frameCount < CAPACITY) frameCount++;
            lastInputNanos = 0;
        }
    }

    public static synchronized void setCursorOverlay(boolean overlay) {
        cursorOverlay = overlay;
    }

    public static synchronized Snapshot snapshot() {
        return new Snapshot(
            percentile(inputToFrame, frameCount, 50),
            percentile(inputToFrame, frameCount, 95),
            percentile(inputToCursor, cursorCount, 50),
            percentile(inputToCursor, cursorCount, 95),
            frameCount,
            cursorCount,
            cursorOverlay
        );
    }

    private static double percentile(long[] values, int count, int percent) {
        if (count == 0) return 0d;
        long[] copy = Arrays.copyOf(values, count);
        Arrays.sort(copy);
        int index = (int) Math.ceil(percent / 100.0 * count) - 1;
        index = Math.max(0, Math.min(count - 1, index));
        return copy[index] / 1_000_000.0;
    }

    public static final class Snapshot {
        public final double inputToFrameP50Ms;
        public final double inputToFrameP95Ms;
        public final double inputToCursorP50Ms;
        public final double inputToCursorP95Ms;
        public final int frameSamples;
        public final int cursorSamples;
        public final boolean cursorOverlay;

        Snapshot(double inputToFrameP50Ms, double inputToFrameP95Ms,
                 double inputToCursorP50Ms, double inputToCursorP95Ms,
                 int frameSamples, int cursorSamples, boolean cursorOverlay) {
            this.inputToFrameP50Ms = inputToFrameP50Ms;
            this.inputToFrameP95Ms = inputToFrameP95Ms;
            this.inputToCursorP50Ms = inputToCursorP50Ms;
            this.inputToCursorP95Ms = inputToCursorP95Ms;
            this.frameSamples = frameSamples;
            this.cursorSamples = cursorSamples;
            this.cursorOverlay = cursorOverlay;
        }

        public String cursorPath() {
            return cursorOverlay ? "overlay" : "software";
        }
    }
}
