package com.termux.x11.input;

/**
 * macOS-like free/accelerated trackpad motion. Pure Java so the curve,
 * remainder and reset behaviour are unit-testable without a device.
 *
 * <p>Velocity is pixels per millisecond from MotionEvent timestamps. The
 * smoothed velocity drives a clamped gain; sub-pixel remainders are carried
 * between events so slow drags stay precise. Native X pointer acceleration
 * must stay disabled: this class emits relative integer deltas only.</p>
 */
public final class TrackpadMotion {
    private static final float MIN_GAIN = 0.4f;
    private static final float MAX_GAIN = 3.5f;
    private static final float VELOCITY_BASE = 0.4f;
    private static final float VELOCITY_GAIN = 1.1f;
    private static final long MIN_DT_MS = 1L;
    private static final long MAX_DT_MS = 50L;

    private float remainderX;
    private float remainderY;
    private float smoothedVelocity;
    private long lastEventTime = -1L;
    private int lastPointerCount = -1;

    /** Returns the integer relative delta to send to X. */
    public float[] apply(float dx, float dy, long eventTimeMs, int speedPercent) {
        long dt = lastEventTime < 0 ? 16L : eventTimeMs - lastEventTime;
        dt = Math.max(MIN_DT_MS, Math.min(MAX_DT_MS, dt));
        lastEventTime = eventTimeMs;

        float velocity = (float) (Math.hypot(dx, dy) / dt);
        smoothedVelocity = 0.5f * velocity + 0.5f * smoothedVelocity;
        float gain = gainFor(smoothedVelocity, speedPercent);

        float scaledX = dx * gain + remainderX;
        float scaledY = dy * gain + remainderY;
        int outX = (int) scaledX;
        int outY = (int) scaledY;
        remainderX = scaledX - outX;
        remainderY = scaledY - outY;
        return new float[]{outX, outY};
    }

    public static float gainFor(float velocity, int speedPercent) {
        float gain = VELOCITY_BASE + VELOCITY_GAIN * velocity;
        gain = Math.max(MIN_GAIN, Math.min(MAX_GAIN, gain));
        return gain * (Math.max(50, Math.min(300, speedPercent)) / 100f);
    }

    public void reset() {
        remainderX = 0f;
        remainderY = 0f;
        smoothedVelocity = 0f;
        lastEventTime = -1L;
        lastPointerCount = -1;
    }

    /** Resets on ACTION_DOWN/UP/CANCEL and whenever the pointer count changes. */
    public void onPointerCount(int pointerCount) {
        if (lastPointerCount != pointerCount) {
            reset();
            lastPointerCount = pointerCount;
        }
    }

    public float remainderX() {
        return remainderX;
    }

    public float remainderY() {
        return remainderY;
    }
}
