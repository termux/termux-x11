package com.termux.x11;

import static android.Manifest.permission.POST_NOTIFICATIONS;
import static android.Manifest.permission.WRITE_SECURE_SETTINGS;
import static android.content.pm.PackageManager.PERMISSION_DENIED;
import static android.content.pm.PackageManager.PERMISSION_GRANTED;
import static android.os.Build.VERSION.SDK_INT;
import static android.system.Os.getuid;

import android.annotation.SuppressLint;
import android.content.BroadcastReceiver;
import android.content.ClipData;
import android.content.ClipboardManager;
import android.content.Context;
import android.content.Intent;
import android.content.IntentFilter;
import android.content.SharedPreferences;
import android.content.res.Resources;
import android.content.res.TypedArray;
import android.database.ContentObserver;
import android.animation.Animator;
import android.animation.AnimatorListenerAdapter;
import android.animation.ObjectAnimator;
import android.animation.ValueAnimator;
import android.graphics.Color;
import android.graphics.Typeface;
import android.graphics.drawable.ColorDrawable;
import android.view.ContextThemeWrapper;
import androidx.preference.PreferenceGroup;
import androidx.recyclerview.widget.RecyclerView;
import com.termux.x11.utils.ExplainingSwitchPreference;
import android.net.Uri;
import android.os.Build;
import android.os.Bundle;

import androidx.annotation.Keep;
import androidx.annotation.NonNull;
import androidx.core.app.ActivityCompat;
import androidx.core.content.ContextCompat;
import androidx.core.graphics.ColorUtils;
import androidx.core.view.WindowInsetsControllerCompat;
import androidx.preference.EditTextPreference;
import androidx.preference.ListPreference;
import androidx.preference.Preference;

import android.os.Handler;
import android.os.IBinder;
import android.os.Looper;
import android.os.ParcelFileDescriptor;
import android.os.RemoteException;

import androidx.annotation.Nullable;
import androidx.appcompat.app.ActionBar;
import androidx.appcompat.app.AppCompatActivity;
import androidx.preference.PreferenceDataStore;
import androidx.preference.PreferenceFragmentCompat;

import androidx.preference.Preference.OnPreferenceChangeListener;
import androidx.preference.PreferenceScreen;
import androidx.preference.SeekBarPreference;
import androidx.preference.TwoStatePreference;

import android.provider.Settings;
import android.text.Spannable;
import android.text.SpannableString;
import android.text.TextUtils;
import android.text.method.LinkMovementMethod;
import android.text.style.ForegroundColorSpan;
import android.text.style.StyleSpan;
import android.util.Log;
import android.util.TypedValue;
import android.view.InputDevice;
import android.view.LayoutInflater;
import android.view.MenuItem;
import android.view.View;
import android.widget.SeekBar;
import android.widget.EditText;
import android.widget.FrameLayout;
import android.widget.TextView;
import android.widget.Toast;

import com.termux.x11.utils.KeyInterceptor;
import com.termux.x11.utils.SamsungDexUtils;
import com.termux.x11.utils.TermuxX11ExtraKeys;

import java.io.StringWriter;
import java.io.PrintWriter;
import java.lang.reflect.InvocationTargetException;
import java.lang.reflect.Method;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.List;
import java.util.Objects;
import java.util.Scanner;
import java.util.Set;
import java.util.function.Consumer;
import java.util.regex.PatternSyntaxException;

@SuppressWarnings("deprecation")
public class LoriePreferences extends AppCompatActivity implements PreferenceFragmentCompat.OnPreferenceStartFragmentCallback {
    static final String ACTION_PREFERENCES_CHANGED = "com.termux.x11.ACTION_PREFERENCES_CHANGED";
    private Prefs prefs;

    private final BroadcastReceiver receiver = new BroadcastReceiver() {
        @SuppressLint("UnspecifiedRegisterReceiverFlag")
        @Override
        public void onReceive(Context context, Intent intent) {
            if (ACTION_PREFERENCES_CHANGED.equals(intent.getAction()) &&
                    intent.getBooleanExtra("fromBroadcast", false))
                updatePreferencesLayout();
        }
    };

    private final ContentObserver accessibilityObserver = new ContentObserver(null) {
        private final Runnable updateLayout = () -> updatePreferencesLayout();

        @Override
        public void onChange(boolean selfChange) {
            handler.removeCallbacks(updateLayout);
            handler.postDelayed(updateLayout, 200);
        }

        @Override
        public boolean deliverSelfNotifications() {
            return true;
        }
    };

    @Override
    public void onWindowFocusChanged(boolean hasFocus) {
        super.onWindowFocusChanged(hasFocus);
        if (hasFocus)
            updatePreferencesLayout();
    }

    static final String RUN_COMMAND = "com.termux.permission.RUN_COMMAND";
    private static final int REQUEST_RUN_COMMAND = 102;

    static boolean mayRunTermuxCommands(Context context) {
        return context.checkSelfPermission(RUN_COMMAND) == PERMISSION_GRANTED;
    }

    @Override
    public void onRequestPermissionsResult(int requestCode, @NonNull String[] permissions, @NonNull int[] grantResults) {
        super.onRequestPermissionsResult(requestCode, permissions, grantResults);
        if (requestCode != REQUEST_RUN_COMMAND || grantResults.length == 0)
            return;

        if (grantResults[0] == PERMISSION_GRANTED) {
            prefs.boostTermux.put(true);
            sendBroadcast(new Intent(ACTION_PREFERENCES_CHANGED).putExtra("key", "boostTermux").setPackage(getPackageName()));
            updatePreferencesLayout();
        } else if (!ActivityCompat.shouldShowRequestPermissionRationale(this, RUN_COMMAND))
            // Android does not ask again, the permission can only be granted in the settings of the application
            startActivity(new Intent(Settings.ACTION_APPLICATION_DETAILS_SETTINGS, Uri.fromParts("package", getPackageName(), null)));
    }

    private void updatePreferencesLayout() {
        getSupportFragmentManager().getFragments().forEach(fragment -> {
            if (fragment instanceof LoriePreferenceFragment)
                ((LoriePreferenceFragment) fragment).updatePreferencesLayout();
        });
    }

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        prefs = ((LorieApp) getApplication()).getPrefs(this);
        super.onCreate(savedInstanceState);
        getSupportFragmentManager().beginTransaction().replace(android.R.id.content, new LoriePreferenceFragment(null)).commit();

        ActionBar actionBar = getSupportActionBar();
        if (actionBar != null) {
            actionBar.setDisplayHomeAsUpEnabled(true);
            actionBar.setHomeButtonEnabled(true);
        }

        TypedArray system = new ContextThemeWrapper(this, android.R.style.Theme_DeviceDefault_Settings)
                .obtainStyledAttributes(new int[]{android.R.attr.colorBackground});
        ColorDrawable background = new ColorDrawable(system.getColor(0, Color.BLACK));
        system.recycle();
        getWindow().setBackgroundDrawable(background);
        getWindow().setStatusBarColor(background.getColor());
        new WindowInsetsControllerCompat(getWindow(), getWindow().getDecorView())
                .setAppearanceLightStatusBars(ColorUtils.calculateLuminance(background.getColor()) > 0.5);
        if (actionBar != null) {
            actionBar.setBackgroundDrawable(new ColorDrawable(background.getColor()));
            actionBar.setElevation(0);
        }

        Uri ENABLED_ACCESSIBILITY_SERVICES = Settings.Secure.getUriFor(Settings.Secure.ENABLED_ACCESSIBILITY_SERVICES);
        Uri ACCESSIBILITY_ENABLED = Settings.Secure.getUriFor(Settings.Secure.ACCESSIBILITY_ENABLED);

        getContentResolver().registerContentObserver(ENABLED_ACCESSIBILITY_SERVICES, true, accessibilityObserver);
        getContentResolver().registerContentObserver(ACCESSIBILITY_ENABLED, true, accessibilityObserver);
    }

    @SuppressLint("WrongConstant")
    @Override
    protected void onResume() {
        super.onResume();
        IntentFilter filter = new IntentFilter(ACTION_PREFERENCES_CHANGED);
        if (SDK_INT >= Build.VERSION_CODES.O)
            registerReceiver(receiver, filter, SDK_INT >= Build.VERSION_CODES.TIRAMISU ? RECEIVER_NOT_EXPORTED : 0);
        else
            registerReceiver(receiver, filter);
    }

    @Override
    protected void onPause() {
        super.onPause();
        unregisterReceiver(receiver);
    }

    @Override
    protected void onDestroy() {
        getContentResolver().unregisterContentObserver(accessibilityObserver);
        super.onDestroy();
    }

    @Override
    public boolean onOptionsItemSelected(MenuItem item) {
        int id = item.getItemId();

        if (id == android.R.id.home) {
            if (getSupportFragmentManager().getBackStackEntryCount() == 0)
                finish();
            else
                onBackPressed();

            return true;
        }

        return super.onOptionsItemSelected(item);
    }

    private void showFragment(PreferenceFragmentCompat fragment) {
        getSupportFragmentManager().beginTransaction()
                .setCustomAnimations(R.anim.slide_in_right, R.anim.slide_out_left, R.anim.slide_in_left, R.anim.slide_out_right)
                .replace(android.R.id.content, fragment)
                .addToBackStack(null)
                .commit();
    }

    @Override
    public boolean onPreferenceStartFragment(@NonNull PreferenceFragmentCompat caller, @NonNull Preference pref) {
        final LoriePreferenceFragment fragment = new LoriePreferenceFragment(pref.getFragment());
        fragment.setTargetFragment(caller, 0);
        showFragment(fragment);
        return true;
    }

    public static class LoriePreferenceFragment extends PreferenceFragmentCompat implements OnPreferenceChangeListener {
        private final Runnable updateLayout = this::updatePreferencesLayout;
        private Prefs prefs;
        private static final Method onSetInitialValue;
        static {
            try {
                onSetInitialValue = Preference.class.getDeclaredMethod("onSetInitialValue", boolean.class, Object.class);
                onSetInitialValue.setAccessible(true);
            } catch (NoSuchMethodException e) {
                throw new RuntimeException(e);
            }
        }

        void onSetInitialValue(Preference p) {
            try {
                onSetInitialValue.invoke(p, false, null);
            } catch (IllegalAccessException | InvocationTargetException e) {
                throw new RuntimeException(e);
            }
        }

        final String root;
        private String highlighted;
        private final List<Animator> blinking = new ArrayList<>();
        /** @noinspection unused*/ // Used by `androidx.fragment.app.Fragment.instantiate`...
        public LoriePreferenceFragment() {
            this(null);
        }

        public LoriePreferenceFragment(String root) {
            this.root = root;
        }

        private Prefs prefs() {
            return ((LoriePreferences) getActivity()).prefs;
        }

        @Override
        public void onAttach(@NonNull Context context) {
            super.onAttach(context);
            prefs = ((LoriePreferences) context).prefs;
        }

        @Override
        public void onResume() {
            super.onResume();
            //noinspection DataFlowIssue
            ((LoriePreferences) getActivity()).getSupportActionBar().setTitle(getPreferenceScreen().getTitle());
            if (highlighted != null) {
                String key = highlighted;
                highlighted = null;
                getListView().postDelayed(() -> {
                    if (isResumed())
                        highlight(key);
                }, 400);
            }
        }

        @Override
        public void onViewCreated(@NonNull View view, @Nullable Bundle savedInstanceState) {
            super.onViewCreated(view, savedInstanceState);
            getListView().addOnChildAttachStateChangeListener(new RecyclerView.OnChildAttachStateChangeListener() {
                @Override
                public void onChildViewAttachedToWindow(@NonNull View child) {
                    View seekBar = child.findViewById(androidx.preference.R.id.seekbar);
                    if (seekBar != null)
                        try {
                            // The thick slider of the Samsung settings, SEM_MODE_EXPAND
                            SeekBar.class.getMethod("semSetMode", int.class).invoke(seekBar, 5);
                        } catch (ReflectiveOperationException e) {
                            Log.d("LoriePreferences", "Not a Samsung slider", e);
                        }
                }

                @Override
                public void onChildViewDetachedFromWindow(@NonNull View child) {}
            });
        }

        /** @noinspection SameParameterValue*/
        private void with(CharSequence key, Consumer<Preference> action) {
            Preference p = findPreference(key);
            if (p != null)
                action.accept(p);
        }

        private void explain(String key, Runnable explanation) {
            ExplainingSwitchPreference p = findPreference(key);
            if (p != null)
                p.setExplanation(() -> {
                    new ArrayList<>(blinking).forEach(Animator::cancel);
                    explanation.run();
                });
        }

        // Same as highlight(key), for a preference which may be on another screen
        private void highlight(String screen, String key) {
            if (findPreference(key) != null) {
                highlight(key);
                return;
            }

            LoriePreferenceFragment fragment = new LoriePreferenceFragment(screen);
            fragment.highlighted = key;
            ((LoriePreferences) requireActivity()).showFragment(fragment);
        }

        // Blinks the row of the preference which has to be used first
        private void highlight(String key) {
            scrollToPreference(key);
            getListView().post(() -> {
                int position = ((PreferenceGroup.PreferencePositionCallback) getListView().getAdapter()).getPreferenceAdapterPosition(key);
                RecyclerView.ViewHolder holder = getListView().findViewHolderForAdapterPosition(position);
                if (holder == null)
                    return;

                TypedValue accent = new TypedValue();
                new ContextThemeWrapper(requireContext(), android.R.style.Theme_DeviceDefault_Settings)
                        .getTheme().resolveAttribute(android.R.attr.colorAccent, accent, true);
                ColorDrawable blink = new ColorDrawable(accent.data);
                ObjectAnimator animator = ObjectAnimator.ofInt(blink, "alpha", 0, 180).setDuration(250);
                animator.setRepeatMode(ValueAnimator.REVERSE);
                animator.setRepeatCount(5);
                holder.itemView.setForeground(blink);
                animator.addListener(new AnimatorListenerAdapter() {
                    @Override
                    public void onAnimationEnd(Animator animation) {
                        holder.itemView.setForeground(null);
                        blinking.remove(animation);
                    }
                });
                blinking.add(animator);
                animator.start();
            });
        }

        @SuppressLint("DiscouragedApi")
        int findId(String name) {
            //noinspection DataFlowIssue
            return getResources().getIdentifier("lorie_pref_" + name, "string", getContext().getPackageName());
        }

        /** @noinspection DataFlowIssue*/
        @Override @SuppressLint("ApplySharedPref")
        public void onCreatePreferences(@Nullable Bundle savedInstanceState, @Nullable String rootKey) {
            getPreferenceManager().setPreferenceDataStore(prefs());

            if ((Integer.parseInt(prefs().touchMode.get()) - 1) > 2)
                prefs().touchMode.put("1");

            setPreferencesFromResource(R.xml.preferences, root == null ? "main" : root);

            int id;
            PreferenceScreen screen = getPreferenceScreen();
            if ((id = findId(screen.getKey())) != 0)
                getPreferenceScreen().setTitle(getResources().getString(id));
            for (int i=0; i<getPreferenceScreen().getPreferenceCount(); i++) {
                Preference p = screen.getPreference(i);
                p.setOnPreferenceChangeListener(this);
                p.setPreferenceDataStore(prefs());

                if ((id = findId(p.getKey())) != 0)
                    p.setTitle(getResources().getString(id));

                if ((id = findId(p.getKey() + "_summary")) != 0)
                    p.setSummary(getResources().getString(id));

                if (p instanceof ListPreference) {
                    ListPreference list = (ListPreference) p;
                    list.setEntries(prefs().keys.get(p.getKey()).asList().getEntries());
                    list.setEntryValues(prefs().keys.get(p.getKey()).asList().getValues());
                    list.setSummaryProvider(ListPreference.SimpleSummaryProvider.getInstance());
                }
            }

            with("showAdditionalKbd", p -> p.setLayoutResource(R.layout.preference));
            with("version", p -> p.setSummary(BuildConfig.VERSION_NAME));

            setSummary("displayStretch", R.string.lorie_pref_summary_requiresExactOrCustom);
            setSummary("adjustResolution", R.string.lorie_pref_summary_requiresExactOrCustom);
            setSummary("pauseKeyInterceptingWithEsc", R.string.lorie_pref_summary_requiresIntercepting);
            setSummary("scaleTouchpad", R.string.lorie_pref_summary_requiresTrackpadAndNative);
            setSummary("adjustHeightForEK", R.string.lorie_pref_summary_followsReseed);

            if (!SamsungDexUtils.available())
                setVisible("dexMetaKeyCapture", false);

            explain("enableAccessibilityServiceAutomatically", () -> {
                if (requireContext().checkSelfPermission(WRITE_SECURE_SETTINGS) != PERMISSION_GRANTED)
                    KeyInterceptor.showPermissionDeniedDialog(requireContext());
                else
                    highlight("dexMetaKeyCapture");
            });
            explain("dexMetaKeyCapture", () -> highlight("enableAccessibilityServiceAutomatically"));
            explain("pauseKeyInterceptingWithEsc", () -> {
                highlight("enableAccessibilityService");
                if (SamsungDexUtils.available())
                    highlight("dexMetaKeyCapture");
            });
            explain("filterOutWinkey", () -> highlight("enableAccessibilityService"));
            explain("adjustResolution", () -> highlight("output", "displayResolutionMode"));
            explain("displayStretch", () -> highlight("output", "displayResolutionMode"));
            explain("scaleTouchpad", () -> {
                if (!"1".equals(prefs().touchMode.get()))
                    highlight("touchMode");
                else
                    highlight("output", "displayResolutionMode");
            });
            explain("showMouseHelper", () -> highlight("touchMode"));
            explain("adjustHeightForEK", () -> highlight("hideEKBarWithoutIme"));

            if (Build.VERSION.SDK_INT < Build.VERSION_CODES.P)
                setVisible("hideCutout", false);

            if (Build.VERSION.SDK_INT < Build.VERSION_CODES.O) {
                setVisible("pointerCapture", false);
                setVisible("transformCapturedPointer", false);
                setVisible("capturedPointerSpeedFactor", false);
            }

            // Below R there is no way to tell the soft keyboard is shown but does not overlap us.
            if (Build.VERSION.SDK_INT < Build.VERSION_CODES.R)
                setVisible("hideEKBarWithoutIme", false);

            boolean stylusAvailable = Arrays.stream(InputDevice.getDeviceIds())
                    .mapToObj(InputDevice::getDevice)
                    .filter(Objects::nonNull)
                    .anyMatch(d -> d.supportsSource(InputDevice.SOURCE_STYLUS));

            setVisible("showStylusClickOverride", stylusAvailable);
            setVisible("stylusIsMouse", stylusAvailable);
            setVisible("stylusButtonContactModifierMode", stylusAvailable);

            setNoActionOptionText(findPreference("volumeDownAction"), "android volume control");
            setNoActionOptionText(findPreference("volumeUpAction"), "android volume control");
            setNoActionOptionText(findPreference("mediaKeysAction"), "android media control");
        }

        private void setSummary(CharSequence key, int disabled) {
            Preference pref = findPreference(key);
            if (pref != null)
                pref.setSummaryProvider(new Preference.SummaryProvider<>() {
                    @Nullable @Override public CharSequence provideSummary(@NonNull Preference p) {
                        return p.isEnabled() ? null : getResources().getString(disabled);
                    }
                });
        }

        private void setVisible(CharSequence key, boolean value) {
            Preference p = findPreference(key);
            if (p != null)
                p.setVisible(value);
        }

        private void setEnabled(CharSequence key, boolean value) {
            Preference p = findPreference(key);
            if (p != null)
                p.setEnabled(value);
        }

        // A locked switch shows what is in effect, without overwriting what the user has chosen.
        private void lockSwitch(String key, boolean locked, boolean shownWhileLocked) {
            TwoStatePreference p = findPreference(key);
            if (p == null)
                return;

            p.setEnabled(!locked);
            p.setPersistent(!locked);
            p.setChecked(locked ? shownWhileLocked : prefs().keys.get(key).asBoolean().get());
        }

        @SuppressWarnings("ConstantConditions")
        void updatePreferencesLayout() {
            if (getContext() == null)
                return;

            for (String key : prefs().keys.keySet()) {
                Preference p = findPreference(key);
                if (p != null)
                    onSetInitialValue(p);
            }

            String displayResMode = prefs().displayResolutionMode.get();
            setVisible("displayScale", displayResMode.contentEquals("scaled"));
            setVisible("displayResolutionExact", displayResMode.contentEquals("exact"));
            setVisible("displayResolutionCustom", displayResMode.contentEquals("custom"));

            setEnabled("dexMetaKeyCapture", !prefs().enableAccessibilityServiceAutomatically.get());
            lockSwitch("pauseKeyInterceptingWithEsc", !(prefs().dexMetaKeyCapture.get() ||
                    prefs().enableAccessibilityServiceAutomatically.get() ||
                    KeyInterceptor.isLaunched()), false);
            setEnabled("enableAccessibilityServiceAutomatically", prefs().enableAccessibilityServiceAutomatically.get() ||
                    (requireContext().checkSelfPermission(WRITE_SECURE_SETTINGS) == PERMISSION_GRANTED && !prefs().dexMetaKeyCapture.get()));
            setEnabled("filterOutWinkey", prefs().enableAccessibilityServiceAutomatically.get() || KeyInterceptor.isLaunched());

            boolean displayStretchEnabled = "exact".contentEquals(prefs().displayResolutionMode.get()) || "custom".contentEquals(prefs().displayResolutionMode.get());
            lockSwitch("displayStretch", !displayStretchEnabled, false);
            lockSwitch("adjustResolution", !displayStretchEnabled, false);

            lockSwitch("adjustHeightForEK", prefs().hideEKBarWithoutIme.get(), true);

            lockSwitch("scaleTouchpad", !"1".equals(prefs().touchMode.get()) || "native".equals(prefs().displayResolutionMode.get()), false);
            lockSwitch("showMouseHelper", !"1".equals(prefs().touchMode.get()), false);

            boolean requestNotificationPermissionVisible =
                    Build.VERSION.SDK_INT >= Build.VERSION_CODES.TIRAMISU
                    && ContextCompat.checkSelfPermission(requireContext(), POST_NOTIFICATIONS) == PERMISSION_DENIED;
            setVisible("requestNotificationPermission", requestNotificationPermissionVisible);

            updateScreenIdleTimeoutSummary();
        }

        private static String formatTimeout(long timeoutMs) {
            return timeoutMs < 60_000 ? (timeoutMs / 1_000) + " sec" : (timeoutMs / 60_000) + " min";
        }

        /** Replaces the "System" entry text with the actual system screen-off timeout it defers to. */
        private void setSystemOptionText(Preference preference, CharSequence text) {
            if (preference == null)
                return;
            ListPreference p = (ListPreference) preference;
            CharSequence[] options = p.getEntries();
            for (int i=0; i<options.length; i++) {
                if ("System".contentEquals(options[i]))
                    options[i] = getString(R.string.lorie_pref_screenIdleTimeoutSystem, text);
            }
        }

        /** Warns when the system's own screen-off timeout outlasts the chosen idle timeout, since it takes over once our own keep-awake window ends. */
        private void updateScreenIdleTimeoutSummary() {
            ListPreference p = findPreference("screenIdleTimeout");
            if (p == null || getContext() == null)
                return;

            p.setSummaryProvider(null); // overrides the generic SimpleSummaryProvider set above

            long systemTimeoutMs = Settings.System.getInt(getContext().getContentResolver(), Settings.System.SCREEN_OFF_TIMEOUT, 0);
            setSystemOptionText(p, formatTimeout(systemTimeoutMs));

            String mode = prefs().screenIdleTimeout.get();
            if ("never".equals(mode) || "system".equals(mode)) {
                p.setSummary(p.getEntry());
                return;
            }

            if (systemTimeoutMs <= Long.parseLong(mode) * 60_000L) {
                p.setSummary(p.getEntry());
                return;
            }

            String warningText = getString(R.string.lorie_pref_summary_screenIdleTimeoutConflict, formatTimeout(systemTimeoutMs));
            SpannableString warning = new SpannableString(warningText);
            warning.setSpan(new ForegroundColorSpan(0xFFFFA000), 0, warningText.length(), Spannable.SPAN_EXCLUSIVE_EXCLUSIVE);
            warning.setSpan(new StyleSpan(Typeface.BOLD), 0, warningText.length(), Spannable.SPAN_EXCLUSIVE_EXCLUSIVE);
            p.setSummary(TextUtils.concat(p.getEntry(), "\n", warning));
        }

        /** @noinspection SameParameterValue*/
        private void setNoActionOptionText(Preference preference, CharSequence text) {
            if (preference == null)
                return;
            ListPreference p = (ListPreference) preference;
            CharSequence[] options = p.getEntries();
            for (int i=0; i<options.length; i++) {
                if ("no action".contentEquals(options[i]))
                    options[i] = "no action (" + text + ")";
            }
        }

        @Override
        public void onCreate(final Bundle savedInstanceState) {
            super.onCreate(savedInstanceState);

            updatePreferencesLayout();
        }

        @Override
        public boolean onPreferenceTreeClick(@NonNull Preference p) {
            if (p.getKey() == null)
                return super.onPreferenceTreeClick(p);

            if ("version".contentEquals(p.getKey())) {
                Context ctx = getContext();
                if (ctx != null) {
                    ((ClipboardManager) ctx.getSystemService(Context.CLIPBOARD_SERVICE))
                            .setPrimaryClip(ClipData.newPlainText(p.getSummary(), p.getSummary()));
                    Toast.makeText(ctx, "Copied to clipboard", Toast.LENGTH_SHORT).show();
                }
            }

            if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.TIRAMISU && "requestNotificationPermission".contentEquals(p.getKey())) {
                ActivityCompat.requestPermissions(requireActivity(), new String[]{POST_NOTIFICATIONS}, 101);
                return true;
            }

            updatePreferencesLayout();
            return super.onPreferenceTreeClick(p);
        }

        @SuppressLint("ApplySharedPref")
        @Override
        public boolean onPreferenceChange(Preference preference, Object newValue) {
            String key = preference.getKey();
            Log.e("Preferences", "changed preference: " + key);
            handler.removeCallbacks(updateLayout);
            handler.postDelayed(updateLayout, 50);

            if ("displayScale".contentEquals(key)) {
                int scale = (Integer) newValue;
                if (scale % 10 != 0) {
                    scale = Math.round( ( (float) scale ) / 10 ) * 10;
                    ((SeekBarPreference) preference).setValue(scale);
                    return false;
                }
            }

            if ("displayResolutionCustom".contentEquals(key)) {
                String value = (String) newValue;
                try {
                    String[] resolution = value.split("x");
                    int width = Integer.parseInt(resolution[0]);
                    int height = Integer.parseInt(resolution[1]);
                    if (width <= 0 || height <= 0)
                        throw new NumberFormatException();
                } catch (NumberFormatException | PatternSyntaxException ignored) {
                    Toast.makeText(getActivity(), "Wrong resolution format", Toast.LENGTH_SHORT).show();
                    return false;
                }
            }

            if ("showAdditionalKbd".contentEquals(key) && (Boolean) newValue)
                prefs().additionalKbdVisible.put(true);

            if ("boostTermux".contentEquals(key) && (Boolean) newValue && !mayRunTermuxCommands(requireContext())) {
                ActivityCompat.requestPermissions(requireActivity(), new String[]{RUN_COMMAND}, REQUEST_RUN_COMMAND);
                return false;
            }

            if ("enableAccessibilityServiceAutomatically".contentEquals(key)) {
                if (!((Boolean) newValue))
                    KeyInterceptor.shutdown(false);
                if (requireContext().checkSelfPermission(WRITE_SECURE_SETTINGS) != PERMISSION_GRANTED) {
                    KeyInterceptor.showPermissionDeniedDialog(requireContext());
                    return false;
                }
            }

            requireContext().sendBroadcast(new Intent(ACTION_PREFERENCES_CHANGED) {{
                putExtra("key", key);
                putExtra("fromBroadcast", true);
                setPackage(requireContext().getPackageName());
            }});

            return true;
        }

        @Override
        public void onDisplayPreferenceDialog(@NonNull Preference preference) {
            if ("extra_keys_config".contentEquals(preference.getKey())) {
                android.app.AlertDialog.Builder builder = LorieApp.systemDialog(requireContext());
                @SuppressLint("InflateParams")
                View view = LayoutInflater.from(builder.getContext()).inflate(R.layout.extra_keys_config, null, false);
                EditText config = view.findViewById(R.id.extra_keys_config);
                config.setTypeface(Typeface.MONOSPACE);
                config.setText(prefs().extra_keys_config.get());
                TextView desc = view.findViewById(R.id.extra_keys_config_description);
                desc.setLinksClickable(true);
                desc.setText(R.string.extra_keys_config_desc);
                desc.setMovementMethod(LinkMovementMethod.getInstance());
                builder.setView(view)
                        .setTitle("Extra keys config")
                        .setPositiveButton("OK",
                                (dialog, whichButton) -> {
                                    String text = config.getText().toString();
                                    prefs().extra_keys_config.put(!text.isEmpty() ? text : TermuxX11ExtraKeys.DEFAULT_IVALUE_EXTRA_KEYS);
                                }
                        )
                        .setNeutralButton("Reset",
                                (dialog, whichButton) -> prefs().extra_keys_config.put(TermuxX11ExtraKeys.DEFAULT_IVALUE_EXTRA_KEYS))
                        .setNegativeButton("Cancel", (dialog, whichButton) -> dialog.dismiss())
                        .create()
                        .show();
            } else if (preference instanceof ListPreference) {
                ListPreference list = (ListPreference) preference;
                LorieApp.systemDialog(requireContext())
                        .setTitle(list.getTitle())
                        .setSingleChoiceItems(list.getEntries(), list.findIndexOfValue(list.getValue()), (dialog, which) -> {
                            String value = list.getEntryValues()[which].toString();
                            if (list.callChangeListener(value))
                                list.setValue(value);
                            dialog.dismiss();
                        })
                        .setNegativeButton(android.R.string.cancel, null)
                        .show();
            } else if (preference instanceof EditTextPreference) {
                EditTextPreference edit = (EditTextPreference) preference;
                android.app.AlertDialog.Builder builder = LorieApp.systemDialog(requireContext());
                EditText text = new EditText(builder.getContext());
                text.setSingleLine();
                text.setText(edit.getText());
                FrameLayout frame = new FrameLayout(builder.getContext());
                int padding = (int) (20 * getResources().getDisplayMetrics().density);
                frame.setPadding(padding, 0, padding, 0);
                frame.addView(text);
                builder.setTitle(edit.getTitle())
                        .setView(frame)
                        .setPositiveButton(android.R.string.ok, (dialog, which) -> {
                            String value = text.getText().toString();
                            if (edit.callChangeListener(value))
                                edit.setText(value);
                        })
                        .setNegativeButton(android.R.string.cancel, null)
                        .show();
            } else super.onDisplayPreferenceDialog(preference);
        }
    }

    public static class Receiver extends BroadcastReceiver {
        static final String ACTION_CHANGE_PREFERENCE = "com.termux.x11.CHANGE_PREFERENCE";
        // termux-x11-preference arguments, a "--" line and its input, as one string the native loader substitutes.
        static final String EXTRA_REQUEST = "com.termux.x11.PREFERENCE_REQUEST";
        private static final String USAGE = "termux-x11-preference [list] {key:value} [{key2:value2}]...";

        public Receiver() {
            super();
        }

        @Override
        public IBinder peekService(Context myContext, Intent service) {
            return super.peekService(myContext, service);
        }

        /** @noinspection StringConcatenationInLoop*/
        @SuppressLint("ApplySharedPref")
        @Override
        public void onReceive(Context context, Intent intent) {
            Bundle bundle = intent != null ? intent.getBundleExtra(null) : null;
            IBinder ibinder = bundle != null ? bundle.getBinder(null) : null;
            IRemoteCmdImterface remote = ibinder != null ? IRemoteCmdImterface.Stub.asInterface(ibinder) : null;

            String request = intent != null ? intent.getStringExtra(EXTRA_REQUEST) : null;
            if (request != null) {
                intent.removeExtra(EXTRA_REQUEST);
                List<String> lines = Arrays.asList(request.split("\n"));
                int separator = lines.indexOf("--");
                if (separator == -1 || !putRequest(intent, lines.subList(0, separator), lines.subList(separator + 1, lines.size()))) {
                    sendResponse(remote, 1, 1, USAGE);
                    return;
                }
            }

            try {
                if (intent != null && intent.getExtras() != null) {
                    MainActivity activity = MainActivity.getFocusedOrAnyInstance();
                    Prefs p = ((LorieApp) context.getApplicationContext()).getPrefs(activity != null ? activity : context);
                    if (intent.getStringExtra("list") != null) {
                        String result = "";
                        for (PrefsProto.Preference pref : p.keys.values()) {
                            if (pref.type == String.class)
                                result += "\"" + pref.key + "\"=\"" + pref.asString().get() + "\"\n";
                            else if (pref.type == int.class)
                                result += "\"" + pref.key + "\"=\"" + pref.asInt().get() + "\"\n";
                            else if (pref.type == boolean.class)
                                result += "\"" + pref.key + "\"=\"" + pref.asBoolean().get() + "\"\n";
                            else if (pref.type == String[].class) {
                                String[] entries = context.getResources().getStringArray(pref.asList().entries);
                                String[] values = context.getResources().getStringArray(pref.asList().values);
                                String value = pref.asList().get();
                                int index = Arrays.asList(values).indexOf(value);
                                if (index != -1)
                                    value = entries[index];
                                result += "\"" + pref.key + "\"=\"" + value + "\"\n";
                            }
                        }

                        sendResponse(remote, 0, 2, result.substring(0, result.length() - 1));
                        return;
                    }

                    SharedPreferences.Editor edit = p.get().edit();
                    for (String key : intent.getExtras().keySet()) {
                        if (key == null)
                            continue;
                        String newValue = intent.getStringExtra(key);
                        if (newValue == null)
                            continue;

                        switch (key) {
                            case "displayResolutionCustom": {
                                try {
                                    String[] resolution = newValue.split("x");
                                    int width = Integer.parseInt(resolution[0]);
                                    int height = Integer.parseInt(resolution[1]);
                                    if (width <= 0 || height <= 0)
                                        throw new NumberFormatException();
                                } catch (NumberFormatException | PatternSyntaxException ignored) {
                                    sendResponse(remote, 1, 1, "displayResolutionCustom: Wrong resolution format.");
                                    return;
                                }

                                edit.putString("displayResolutionCustom", newValue);
                                break;
                            }
                            case "enableAccessibilityServiceAutomatically": {
                                if (!"true".equals(newValue))
                                    KeyInterceptor.shutdown(false);
                                else if (context.checkSelfPermission(WRITE_SECURE_SETTINGS) != PERMISSION_GRANTED) {
                                    sendResponse(remote, 1, 1, "Permission denied.\n" +
                                            "Android requires WRITE_SECURE_SETTINGS permission to change `enableAccessibilityServiceAutomatically` setting.\n" +
                                            "Please, launch this command using ADB:\n" +
                                            "adb shell pm grant com.termux.x11 android.permission.WRITE_SECURE_SETTINGS");
                                    return;
                                }

                                edit.putBoolean("enableAccessibilityServiceAutomatically", "true".contentEquals(newValue));
                                break;
                            }
                            case "extra_keys_config": {
                                edit.putString(key, newValue);
                                break;
                            }
                            case "storeSecondaryDisplayPreferencesSeparately": {
                                // Always canonical, regardless of which display targetCtx resolved to.
                                ((LorieApp) context.getApplicationContext()).builtInPrefs.preferences.edit()
                                        .putBoolean(key, "true".contentEquals(newValue)).commit();
                                break;
                            }
                            default: {
                                PrefsProto.Preference pref = p.keys.get(key);
                                if (pref != null && pref.type == boolean.class) {
                                    edit.putBoolean(key, "true".contentEquals(newValue));
                                    if ("showAdditionalKbd".contentEquals(key) && "true".contentEquals(newValue))
                                        edit.putBoolean("additionalKbdVisible", true);
                                } else if (pref != null && pref.type == int.class) {
                                    try {
                                        edit.putInt(key, Integer.parseInt(newValue));
                                    } catch (NumberFormatException | PatternSyntaxException exception) {
                                        sendResponse(remote, 1, 4, key + ": failed to parse integer: " + exception);
                                        return;
                                    }
                                } else if (pref != null && pref.type == String[].class) {
                                    PrefsProto.ListPreference _p = (PrefsProto.ListPreference) pref;
                                    String[] entries = _p.getEntries();
                                    String[] values = _p.getValues();
                                    int index = Arrays.asList(entries).indexOf(newValue);

                                    if (index == -1 && _p.entries != _p.values)
                                        index = Arrays.asList(values).indexOf(newValue);

                                    if (index != -1) {
                                        edit.putString(key, values[index]);
                                        break;
                                    }

                                    sendResponse(remote, 1, 1, key + ": can not be set to \"" + newValue + "\", possible options are " + Arrays.toString(entries) + (_p.entries != _p.values ? " or " + Arrays.toString(values) : ""));
                                    return;
                                } else {
                                    sendResponse(remote, 1, 4, key + ": unrecognised option");
                                    return;
                                }
                            }
                        }

                        Intent intent0 = new Intent(ACTION_PREFERENCES_CHANGED);
                        intent0.putExtra("key", key);
                        intent0.putExtra("fromBroadcast", true);
                        intent0.setPackage(context.getPackageName());
                        context.sendBroadcast(intent0);
                    }
                    edit.commit();
                }

                sendResponse(remote, 0, 2, "Done");
            } catch (Exception e) {
                sendResponse(remote, 1, 4, e.toString());
            }
        }

        void sendResponse(IRemoteCmdImterface remote, int status, int oldStatus, String text) {
            if (remote != null) {
                try {
                    remote.exit(status, text);
                } catch (RemoteException ex) {
                    Log.e("LoriePreferences", "Failed to send response to commandline proxy", ex);
                }
            } else if (isOrderedBroadcast()) {
                setResultCode(oldStatus);
                setResultData(text);
            }
        }

        // For changing preferences from commandline
        private static final IBinder iface = new IRemoteCmdImterface.Stub() {
            @Override
            public void exit(int code, String output) {
                System.out.println(output);
                CmdEntryPoint.handler.post(() -> System.exit(code));
            }
        };

        private static void help() {
            System.err.print(USAGE);
            System.exit(0);
        }

        // The broadcast termux-x11-preference sends, the binder gets the answer through IRemoteCmdImterface.
        @SuppressLint("WrongConstant")
        static Intent createIntent(IBinder binder) {
            Intent i = new Intent(ACTION_CHANGE_PREFERENCE);
            Bundle bundle = new Bundle();
            bundle.putBinder(null, binder);
            i.setPackage(BuildConfig.APPLICATION_ID);
            i.putExtra(null, bundle);
            if (getuid() == 0 || getuid() == 2000)
                i.setFlags(0x00400000 /* FLAG_RECEIVER_FROM_SHELL */);
            return i;
        }

        // Puts the termux-x11-preference input ("key"="value" lines) and arguments (list, key:value) into the intent; false if malformed.
        private static boolean putRequest(Intent i, List<String> args, List<String> input) {
            for (String line : input) {
                if (line.isEmpty())
                    continue;
                if (!line.contains("="))
                    return false;

                String[] v = line.split("=", 2);
                if (v[0].startsWith("\"") && v[0].endsWith("\""))
                    v[0] = v[0].substring(1, v[0].length() - 1);
                if (v[1].startsWith("\"") && v[1].endsWith("\""))
                    v[1] = v[1].substring(1, v[1].length() - 1);
                i.putExtra(v[0], v[1]);
            }

            for (String a : args) {
                if ("list".equals(a)) {
                    i.putExtra("list", "");
                } else if (a != null && a.contains(":")) {
                    String[] v = a.split(":", 2);
                    i.putExtra(v[0], v[1]);
                } else
                    return false;
            }
            return true;
        }

        @Keep
        public static void main(String[] args) {
            android.util.Log.i("LoriePreferences$Receiver", "commit " + BuildConfig.COMMIT);
            //noinspection resource
            ParcelFileDescriptor in = ParcelFileDescriptor.adoptFd(0);
            boolean inputIsFile = !android.system.Os.isatty(in.getFileDescriptor());
            in.detachFd();

            List<String> input = new ArrayList<>();
            if (inputIsFile && System.in != null) {
                Scanner scanner = new Scanner(System.in);
                while (scanner.hasNextLine())
                    input.add(scanner.nextLine());
            }

            Intent i = createIntent(iface);
            if (!putRequest(i, Arrays.asList(args), input))
                help();

            CmdEntryPoint.handler.post(() -> CmdEntryPoint.sendBroadcast(i));
            CmdEntryPoint.handler.postDelayed(() -> {
                System.err.println("Failed to obtain response from app.");
                System.exit(1);
            }, 5000);
            Looper.loop();
        }
    }

    static Handler handler = Looper.getMainLooper() != null ? new Handler(Looper.getMainLooper()) : null;

    public void onClick(View view) {
        showFragment(new LoriePreferenceFragment("ekbar"));
    }

    /** @noinspection unused*/
    @SuppressLint("ApplySharedPref")
    public static class PrefsProto extends PreferenceDataStore {
        public static class Preference {
            protected final String key;
            protected final Class<?> type;
            protected final Object defValue;
            protected Preference(String key, Class<?> class_, Object default_) {
                this.key = key;
                this.type = class_;
                this.defValue = default_;
            }

            public ListPreference asList() {
                return (ListPreference) this;
            }

            public StringPreference asString() {
                return (StringPreference) this;
            }

            public IntPreference asInt() {
                return (IntPreference) this;
            }

            public BooleanPreference asBoolean() {
                return (BooleanPreference) this;
            }
        }

        public class BooleanPreference extends Preference {
            public BooleanPreference(String key, boolean defValue) {
                super(key, boolean.class, defValue);
            }

            public boolean get() {
                checkAttached();
                if (isSharedAcrossDisplays(key))
                    return ((LorieApp) ctx.getApplicationContext()).builtInPrefs.preferences.getBoolean(key, (boolean) defValue);
                return preferences.getBoolean(key, (boolean) defValue);
            }

            public void put(boolean v) {
                checkAttached();
                if (isSharedAcrossDisplays(key))
                    ((LorieApp) ctx.getApplicationContext()).builtInPrefs.preferences.edit().putBoolean(key, v).commit();
                preferences.edit().putBoolean(key, v).commit();
            }
        }

        public class IntPreference extends Preference {
            public IntPreference(String key, int defValue) {
                super(key, int.class, defValue);
            }

            public int get() {
                checkAttached();
                return preferences.getInt(key, (int) defValue);
            }

            public int defValue() {
                checkAttached();
                return preferences.getInt(key, (int) defValue);
            }
        }

        public class StringPreference extends Preference {
            public StringPreference(String key, String defValue) {
                super(key, String.class, defValue);
            }

            public String get() {
                checkAttached();
                return preferences.getString(key, (String) defValue);
            }

            public void put(String v) {
                checkAttached();
                preferences.edit().putString(key, v).commit();
            }
        }

        public class ListPreference extends Preference {
            private final int entries, values;

            public ListPreference(String key, String defValue, int entries, int values) {
                super(key, String[].class, defValue);
                this.entries = entries;
                this.values = values;
            }

            public String get() {
                checkAttached();
                return preferences.getString(key, (String) defValue);
            }

            public void put(String v) {
                checkAttached();
                preferences.edit().putString(key, v).commit();
            }

            public String[] getEntries() {
                checkAttached();
                return getArrayItems(entries, ctx.getResources());
            }

            public String[] getValues() {
                checkAttached();
                return getArrayItems(values, ctx.getResources());
            }

            private String[] getArrayItems(int resourceId, Resources resources) {
                ArrayList<String> itemList = new ArrayList<>();
                try(TypedArray typedArray = resources.obtainTypedArray(resourceId)) {
                    for (int i = 0; i < typedArray.length(); i++) {
                        int type = typedArray.getType(i);
                        if (type == TypedValue.TYPE_STRING) {
                            itemList.add(typedArray.getString(i));
                        } else if (type == TypedValue.TYPE_REFERENCE) {
                            int resIdOfArray = typedArray.getResourceId(i, 0);
                            itemList.addAll(Arrays.asList(resources.getStringArray(resIdOfArray)));
                        }
                    }
                }

                Object[] objectArray = itemList.toArray();
                return Arrays.copyOf(objectArray, objectArray.length, String[].class);
            }

        }

        protected Context ctx;
        protected SharedPreferences preferences;

        protected PrefsProto() {}

        private void checkAttached() {
            if (preferences == null)
                throw new NullPointerException("Prefs used before attach() was called");
        }

        /** Settings that must have a single value app-wide, regardless of which store is otherwise current. */
        private static boolean isSharedAcrossDisplays(String key) {
            return "storeSecondaryDisplayPreferencesSeparately".contentEquals(key)
                    || "enableAccessibilityServiceAutomatically".contentEquals(key);
        }

        protected void attach(Context ctx, SharedPreferences preferences) {
            this.ctx = ctx;
            this.preferences = preferences;
        }

        @Override public void putBoolean(String k, boolean v) {
            checkAttached();
            if (isSharedAcrossDisplays(k))
                ((LorieApp) ctx.getApplicationContext()).builtInPrefs.preferences.edit().putBoolean(k, v).commit();
            else
                preferences.edit().putBoolean(k, v).commit();
        }
        @Override public boolean getBoolean(String k, boolean d) {
            checkAttached();
            if (isSharedAcrossDisplays(k))
                return ((LorieApp) ctx.getApplicationContext()).builtInPrefs.preferences.getBoolean(k, d);
            return preferences.getBoolean(k, d);
        }
        @Override public void putString(String k, @Nullable String v) { get().edit().putString(k, v).commit(); }
        @Override public void putStringSet(String k, @Nullable Set<String> v) { get().edit().putStringSet(k, v).commit(); }
        @Override public void putInt(String k, int v) { get().edit().putInt(k, v).commit(); }
        @Override public void putLong(String k, long v) { get().edit().putLong(k, v).commit(); }
        @Override public void putFloat(String k, float v) { get().edit().putFloat(k, v).commit(); }
        @Nullable @Override public String getString(String k, @Nullable String d) { return get().getString(k, d); }
        @Nullable @Override public Set<String> getStringSet(String k, @Nullable Set<String> ds) { return get().getStringSet(k, ds); }
        @Override public int getInt(String k, int d) { return get().getInt(k, d); }
        @Override public long getLong(String k, long d) { return get().getLong(k, d); }
        @Override public float getFloat(String k, float d) { return get().getFloat(k, d); }

        public SharedPreferences get() {
            checkAttached();
            return preferences;
        }
    }
}
