package com.termux.x11.input;

import java.util.ArrayDeque;
import java.util.Deque;

/**
 * macOS-style "shake the mouse pointer to locate it": rapid back-and-forth
 * pointer movement enlarges the cursor for a moment. Pure logic over fed
 * deltas (or absolute points) so the thresholds are unit-testable without a
 * device, mirroring TrackpadMotion's approach.
 *
 * <p>A shake is {@link #REVERSALS_REQUIRED} direction reversals, each after at
 * least {@link #MIN_LEG_PX} of travel in the previous direction, within a
 * sliding {@link #WINDOW_MS} window, subject to a {@link #COOLDOWN_MS} refractory
 * period. Slow precise drags (short legs) never trigger it.</p>
 */
public final class ShakeDetector {
    public interface Listener {
        void onShake();
    }

    private static final long WINDOW_MS = 700L;
    private static final int REVERSALS_REQUIRED = 4;
    private static final float MIN_LEG_PX = 20.f;
    private static final long COOLDOWN_MS = 800L;

    private static final class Leg {
        int dir;
        float dist;

        /** Accumulates one axis delta; true when this delta completes a counted reversal. */
        boolean add(float d) {
            if (d == 0.f)
                return false;
            int s = d > 0.f ? 1 : -1;
            if (dir != 0 && s != dir) {
                boolean reversal = dist >= MIN_LEG_PX;
                dir = s;
                dist = Math.abs(d);
                return reversal;
            }
            dir = s;
            dist += Math.abs(d);
            return false;
        }

        void reset() {
            dir = 0;
            dist = 0.f;
        }
    }

    private final Leg legX = new Leg();
    private final Leg legY = new Leg();
    private final Deque<Long> reversals = new ArrayDeque<>();
    private boolean hasLastAbs;
    private float lastAbsX;
    private float lastAbsY;
    private long lastTriggerMs = -1L;
    private Listener listener;

    public void setListener(Listener listener) {
        this.listener = listener;
    }

    public synchronized void reset() {
        legX.reset();
        legY.reset();
        reversals.clear();
        hasLastAbs = false;
    }

    /** Feeds one relative pointer delta. */
    public synchronized void feed(float dx, float dy, long nowNanos) {
        hasLastAbs = false;
        onDelta(dx, dy, nowNanos / 1_000_000L);
    }

    /** Feeds one absolute pointer position; deltas are derived from the previous point. */
    public synchronized void feedAbsolute(float x, float y, long nowNanos) {
        if (hasLastAbs)
            onDelta(x - lastAbsX, y - lastAbsY, nowNanos / 1_000_000L);
        hasLastAbs = true;
        lastAbsX = x;
        lastAbsY = y;
    }

    private void onDelta(float dx, float dy, long nowMs) {
        boolean reversal = legX.add(dx) | legY.add(dy);
        if (!reversal)
            return;

        while (!reversals.isEmpty() && nowMs - reversals.peekFirst() > WINDOW_MS)
            reversals.removeFirst();
        reversals.addLast(nowMs);

        if (reversals.size() >= REVERSALS_REQUIRED && nowMs - lastTriggerMs >= COOLDOWN_MS) {
            lastTriggerMs = nowMs;
            reversals.clear();
            Listener l = listener;
            if (l != null)
                l.onShake();
        }
    }
}
