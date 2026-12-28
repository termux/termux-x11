package com.termux.x11.utils;

import android.accessibilityservice.AccessibilityService;
import android.accessibilityservice.AccessibilityServiceInfo;
import android.app.AlertDialog;
import android.content.ClipData;
import android.content.ClipboardManager;
import android.content.Context;
import android.os.Build;
import android.os.Handler;
import android.os.Looper;
import android.provider.Settings;
import android.text.SpannableString;
import android.text.Spanned;
import android.text.method.LinkMovementMethod;
import android.text.style.ClickableSpan;
import android.view.KeyEvent;
import android.view.View;
import android.view.accessibility.AccessibilityEvent;
import android.widget.TextView;
import android.widget.Toast;

import androidx.annotation.NonNull;

import com.termux.x11.LorieApp;
import com.termux.x11.MainActivity;

public class KeyInterceptor extends AccessibilityService {
    private static final Handler handler = new Handler(Looper.getMainLooper());
    private static KeyInterceptor self;
    private static boolean launchedAutomatically = false;
    private boolean enabled = false;

    public KeyInterceptor() {
        self = this;
    }

    public static void launch(@NonNull MainActivity activity) {
        try {
            String service = activity.getPackageName() + "/" + KeyInterceptor.class.getName();
            String enabled = Settings.Secure.getString(activity.getContentResolver(), Settings.Secure.ENABLED_ACCESSIBILITY_SERVICES);

            if (enabled == null || enabled.isEmpty())
                enabled = service;
            else if (!enabled.contains(service))
                enabled += ":" + service;

            Settings.Secure.putString(activity.getContentResolver(), Settings.Secure.ENABLED_ACCESSIBILITY_SERVICES, enabled);
            Settings.Secure.putString(activity.getContentResolver(), Settings.Secure.ACCESSIBILITY_ENABLED, "1");
            launchedAutomatically = true;
        } catch (SecurityException e) {
            showPermissionDeniedDialog(activity);
            activity.prefs.enableAccessibilityServiceAutomatically.put(false);
        }
    }

    public static void showPermissionDeniedDialog(@NonNull Context context) {
        String command = "adb shell pm grant " + context.getPackageName() + " android.permission.WRITE_SECURE_SETTINGS";
        SpannableString message = new SpannableString("Android requires WRITE_SECURE_SETTINGS permission to start accessibility service automatically.\n" +
                "Please, launch this command using ADB (tap to copy):\n" + command);
        message.setSpan(new ClickableSpan() {
            @Override
            public void onClick(@NonNull View widget) {
                context.getSystemService(ClipboardManager.class).setPrimaryClip(ClipData.newPlainText(null, command));
                // Since Android 13 the system reports copying itself
                if (Build.VERSION.SDK_INT < Build.VERSION_CODES.TIRAMISU)
                    Toast.makeText(context, "Copied to clipboard", Toast.LENGTH_SHORT).show();
            }
        }, message.length() - command.length(), message.length(), Spanned.SPAN_EXCLUSIVE_EXCLUSIVE);

        AlertDialog dialog = LorieApp.systemDialog(context)
                .setTitle("Permission denied")
                .setMessage(message)
                .setNegativeButton("OK", null)
                .show();
        ((TextView) dialog.findViewById(android.R.id.message)).setMovementMethod(LinkMovementMethod.getInstance());
    }

    public static void shutdown(boolean onlyIfEnabledAutomatically) {
        if (onlyIfEnabledAutomatically && !launchedAutomatically)
            return;

        if (self != null) {
            self.disableSelf();
            MainActivity.clearAllPressedKeys();
            self = null;
        }
    }

    public static boolean isLaunched() {
        AccessibilityServiceInfo info = self == null ? null : self.getServiceInfo();
        return info != null && info.getId() != null;
    }

    private static final Runnable disableImmediatelyCallback = KeyInterceptor::disableImmediately;
    private static void disableImmediately() {
        if (self == null)
            return;

        android.util.Log.d("KeyInterceptor", "disabling interception service");
        self.setServiceInfo(new AccessibilityServiceInfo() {{ flags = DEFAULT; }});
        self.enabled = false;
    }

    public static void recheck() {
        MainActivity a = MainActivity.getFocusedInstance();
        boolean shouldBeEnabled = (a != null && self != null) && (a.hasWindowFocus() || MainActivity.anyInstanceHasPressedKeys());
        if (self == null)
            return;

        handler.removeCallbacks(disableImmediatelyCallback);

        if (shouldBeEnabled) {
            if (!self.enabled) {
                android.util.Log.d("KeyInterceptor", "enabling interception service");
                self.setServiceInfo(new AccessibilityServiceInfo() {{ flags = FLAG_REQUEST_FILTER_KEY_EVENTS; }});
                self.enabled = true;
            }
        } else if (self.enabled)
            // In the case if service info is changed Android current dragging processes
            // so it is impossible to pull notification bar or call recents screen by swiping activity up.
            handler.postDelayed(disableImmediatelyCallback, 120000);
    }

    @Override
    protected void onServiceConnected() {
        recheck();
    }

    @Override
    public boolean onKeyEvent(KeyEvent event) {
        boolean ret = false;
        MainActivity owner = event.getAction() == KeyEvent.ACTION_UP ? MainActivity.getInstanceWithPressedKey(event.getKeyCode()) : null;
        MainActivity instance = owner != null ? owner : MainActivity.getFocusedInstance();

        if (instance == null)
            return false;

        boolean intercept = instance.shouldInterceptKeys();

        if (intercept || (event.getAction() == KeyEvent.ACTION_UP && owner != null))
            ret = instance.handleKey(event);

        if (intercept && event.getAction() == KeyEvent.ACTION_DOWN)
            instance.markKeyPressed(event.getKeyCode());
        else
        // We should send key releases to activity for the case if user was pressing some keys when Activity lost focus.
        // I.e. if user switched window with Win+Tab or if he was pressing Ctrl while switching activity.
        if (event.getAction() == KeyEvent.ACTION_UP && owner != null)
            owner.markKeyReleased(event.getKeyCode());

        recheck();

        return ret;
    }

    @Override
    public void onAccessibilityEvent(AccessibilityEvent e) {}

    @Override
    public void onInterrupt() {}
}
