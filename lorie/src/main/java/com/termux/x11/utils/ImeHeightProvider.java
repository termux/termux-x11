package com.termux.x11.utils;

import static android.os.Build.VERSION.SDK_INT;

import android.graphics.Rect;
import android.graphics.drawable.ColorDrawable;
import android.os.Build.VERSION_CODES;
import android.util.DisplayMetrics;
import android.view.Gravity;
import android.view.View;
import android.view.WindowManager;
import android.widget.FrameLayout;
import android.widget.PopupWindow;

import androidx.annotation.NonNull;
import androidx.core.view.ViewCompat;
import androidx.core.view.WindowInsetsAnimationCompat;
import androidx.core.view.WindowInsetsCompat;

import com.termux.x11.MainActivity;

import java.util.List;

public class ImeHeightProvider {
    // Reports the soft keyboard height so the activity window never has to resize for it.
    // WindowInsetsCompat.Type.ime() is only reliable since API 30; below that the height comes from
    // an invisible zero-width PopupWindow which declares ADJUST_RESIZE and is resized by the system
    // in the activity's stead. For the technique, see https://github.com/turnsk/keyboardheight

    public static void assistActivity(MainActivity activity) {
        FrameLayout content = activity.findViewById(android.R.id.content);

        if (SDK_INT >= VERSION_CODES.R) {
            ViewCompat.setOnApplyWindowInsetsListener(activity.getWindow().getDecorView(), (v, insets) -> {
                report(activity, content, insets.getInsets(WindowInsetsCompat.Type.ime()).bottom, insets);
                return ViewCompat.onApplyWindowInsets(v, insets);
            });
            ViewCompat.setWindowInsetsAnimationCallback(activity.getWindow().getDecorView(),
                    new WindowInsetsAnimationCompat.Callback(WindowInsetsAnimationCompat.Callback.DISPATCH_MODE_CONTINUE_ON_SUBTREE) {
                @Override public void onPrepare(@NonNull WindowInsetsAnimationCompat animation) {
                    if ((animation.getTypeMask() & WindowInsetsCompat.Type.ime()) != 0)
                        activity.startImeAnimation();
                }

                @NonNull @Override public WindowInsetsCompat onProgress(@NonNull WindowInsetsCompat insets,
                        @NonNull List<WindowInsetsAnimationCompat> animations) {
                    for (WindowInsetsAnimationCompat animation : animations)
                        if ((animation.getTypeMask() & WindowInsetsCompat.Type.ime()) != 0)
                            activity.animateIme(height(activity, content, insets.getInsets(WindowInsetsCompat.Type.ime()).bottom, insets),
                                    animation.getInterpolatedFraction());
                    return insets;
                }

                @Override public void onEnd(@NonNull WindowInsetsAnimationCompat animation) {
                    if ((animation.getTypeMask() & WindowInsetsCompat.Type.ime()) != 0)
                        activity.endImeAnimation();
                }
            });
            return;
        }

        View sensor = new View(activity);
        PopupWindow popup = new PopupWindow(sensor, 0, WindowManager.LayoutParams.MATCH_PARENT);
        popup.setBackgroundDrawable(new ColorDrawable(0));
        popup.setFocusable(false);
        popup.setTouchable(false);
        popup.setInputMethodMode(PopupWindow.INPUT_METHOD_NEEDED);
        popup.setSoftInputMode(WindowManager.LayoutParams.SOFT_INPUT_ADJUST_RESIZE);

        content.addOnAttachStateChangeListener(new View.OnAttachStateChangeListener() {
            @Override public void onViewAttachedToWindow(View v) {
                popup.showAtLocation(content, Gravity.NO_GRAVITY, 0, 0);
            }

            @Override public void onViewDetachedFromWindow(View v) {
                popup.dismiss();
            }
        });

        sensor.getViewTreeObserver().addOnGlobalLayoutListener(() -> {
            Rect visibleFrame = new Rect();
            sensor.getWindowVisibleDisplayFrame(visibleFrame);

            DisplayMetrics metrics = new DisplayMetrics();
            activity.getRealMetrics(metrics);

            report(activity, content, metrics.heightPixels - visibleFrame.bottom, ViewCompat.getRootWindowInsets(content));
        });
    }

    // Both sources measure from the bottom of the screen, so they include the navigation bar
    // whenever it is shown below the keyboard - that space is already handled by fitsSystemWindows.
    private static boolean ignoresIme(MainActivity activity) {
        return !activity.hasWindowFocus() || SamsungDexUtils.checkDeXEnabled(activity) || activity.isInPictureInPictureMode();
    }

    private static int height(MainActivity activity, FrameLayout content, int bottom, WindowInsetsCompat insets) {
        if (ignoresIme(activity))
            return 0;

        int navBottom = (insets != null && content.getChildAt(0).getFitsSystemWindows())
                ? insets.getInsets(WindowInsetsCompat.Type.navigationBars()).bottom : 0;
        return Math.max(0, bottom - navBottom);
    }

    private static void report(MainActivity activity, FrameLayout content, int bottom, WindowInsetsCompat insets) {
        int imeHeight = height(activity, content, bottom, insets);
        boolean imeShown = false;
        if (!ignoresIme(activity)) {
            // A floating window the keyboard does not overlap gets no height out of it, but the
            // visibility of the insets does not depend on how much of them reaches the window.
            imeShown = SDK_INT >= VERSION_CODES.R && insets != null
                    ? insets.isVisible(WindowInsetsCompat.Type.ime()) : imeHeight > 0;
        }
        activity.setIme(imeHeight, imeShown);
    }
}
