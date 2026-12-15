package com.termux.x11;

import static android.Manifest.permission.WRITE_SECURE_SETTINGS;
import static android.content.pm.PackageManager.PERMISSION_GRANTED;
import static android.os.Build.VERSION.SDK_INT;
import static android.view.KeyEvent.*;
import static android.view.WindowManager.LayoutParams.*;

import android.Manifest;
import android.annotation.SuppressLint;
import android.app.ActivityOptions;
import android.app.AppOpsManager;
import android.app.PictureInPictureParams;
import android.content.ClipData;
import android.content.Context;
import android.content.ContextWrapper;
import android.content.Intent;
import android.content.pm.ActivityInfo;
import android.content.res.Configuration;
import android.content.res.Resources;
import android.graphics.Canvas;
import android.graphics.Rect;
import android.graphics.RectF;
import android.hardware.display.DisplayManager;
import android.net.Uri;
import android.os.Build;
import android.os.Build.VERSION_CODES;
import android.os.Bundle;
import android.os.Handler;
import android.os.IBinder;
import android.os.Looper;
import android.os.ParcelFileDescriptor;
import android.os.RemoteException;
import android.os.SystemClock;
import android.provider.Settings;
import android.util.DisplayMetrics;
import android.util.Log;
import android.util.Rational;
import android.util.TypedValue;
import android.view.Display;
import android.view.DragEvent;
import android.view.Gravity;
import android.view.InputDevice;
import android.view.KeyEvent;
import android.view.MotionEvent;
import android.view.OrientationEventListener;
import android.view.PointerIcon;
import android.view.Surface;
import android.view.View;
import android.view.ViewConfiguration;
import android.view.ViewGroup;
import android.view.ViewTreeObserver;
import android.view.Window;
import android.view.WindowInsets;
import android.view.WindowInsetsController;
import android.view.WindowManager;
import android.window.OnBackInvokedCallback;
import android.window.OnBackInvokedDispatcher;
import android.widget.Button;
import android.widget.EditText;
import android.widget.FrameLayout;
import android.widget.ImageButton;
import android.widget.LinearLayout;
import android.widget.Toast;

import androidx.annotation.Keep;
import androidx.annotation.NonNull;
import androidx.annotation.RequiresApi;
import androidx.appcompat.app.AlertDialog;
import androidx.appcompat.app.AppCompatActivity;
import androidx.core.math.MathUtils;
import androidx.core.view.ViewCompat;
import androidx.viewpager.widget.ViewPager;

import com.termux.x11.extrakeys.ExtraKeysInfo;
import com.termux.x11.input.InputEventSender;
import com.termux.x11.input.InputStub;
import com.termux.x11.LatencyTracker;
import com.termux.x11.input.TouchInputHandler;
import com.termux.x11.utils.ImeHeightProvider;
import com.termux.x11.utils.KeyInterceptor;
import com.termux.x11.utils.TermuxX11ExtraKeys;
import com.termux.x11.utils.X11ToolbarViewPager;

import java.io.File;
import java.lang.ref.WeakReference;
import java.util.ArrayList;
import java.util.HashMap;
import java.util.LinkedHashSet;
import java.util.List;
import java.util.Map;
import java.util.Objects;
import java.util.Set;
import java.util.TreeSet;

@Keep @SuppressLint("ApplySharedPref")
@SuppressWarnings({"deprecation", "unused"})
public class MainActivity extends AppCompatActivity {
    public static final String ACTION_STOP = "com.termux.x11.ACTION_STOP";
    public static final String ACTION_CUSTOM = "com.termux.x11.ACTION_CUSTOM";

    public static Handler handler = new Handler(Looper.getMainLooper());
    private final Runnable connectRetry = this::tryConnect;
    // Bounded reconnect (from NativeDesk): the server may still be starting
    // when the activity opens. Retry with backoff a limited number of times,
    // then show a start button instead of spinning forever.
    private static final int MAX_CONNECT_FAILURES = 8;
    private int connectFailures = 0;
    private boolean connectStopped = false;
    private long connectBackoffMs = 250L;
    FrameLayout frm;
    TouchInputHandler mInputHandler;
    protected ICmdEntryInterface service = null;
    public TermuxX11ExtraKeys mExtraKeys;
    private DisplayManager displayManager;
    private boolean showIMEWhileExternalConnected = true;
    private boolean externalKeyboardConnected = false;
    private View.OnKeyListener mLorieKeyListener;
    private boolean filterOutWinKey = false;
    boolean useTermuxEKBarBehaviour = false;
    private boolean isInPictureInPictureMode = false;
    /** The display the system letterboxed us on instead of rotating, {@code null} until it does. */
    private Rect orientationDeniedAt = null;
    private String screenIdleTimeoutArmedMode = null; // numeric screenIdleTimeout mode the pending idle check reflects, or null if none pending
    private final Runnable screenIdleTimeoutCheck = this::checkScreenIdleTimeout;
    private static final long SERVER_WATCHDOG_INTERVAL_MS = 1000, SERVER_HEARTBEAT_TIMEOUT_MS = 3000;
    private final Runnable serverWatchdog = this::checkServerHeartbeat;
    @Keep private long lastServerHeartbeat;
    private boolean surfacePending;
    private long lastRenderedFrames = -1;
    private long lastNativeCursorNanos = -1;
    private OnBackInvokedCallback backCallback;
    private Process waylandProcess;
    private boolean waylandSessionLaunched;
    private long lastServerWatchdogRun;
    /** Aspect ratios outside of the range the device is configured with are rejected by the system. */
    private static final float MIN_PIP_ASPECT_RATIO = getSystemDimenFloat("config_pictureInPictureMinAspectRatio", 1.f / 2.39f);
    private static final float MAX_PIP_ASPECT_RATIO = getSystemDimenFloat("config_pictureInPictureMaxAspectRatio", 2.39f);

    public Prefs prefs;
    LorieApp app;

    private boolean oldFullscreen = false, oldHideCutout = false;
    private OrientationEventListener orientationListener;

    ViewTreeObserver.OnPreDrawListener mOnPredrawListener = new ViewTreeObserver.OnPreDrawListener() {
        @Override
        public boolean onPreDraw() {
            if (!getLorieView().connected())
                return false;

            finishStartupDraw();
            return true;
        }
    };

    private void finishStartupDraw() {
        View content = findViewById(android.R.id.content);
        content.getViewTreeObserver().removeOnPreDrawListener(mOnPredrawListener);
        content.invalidate();
    }

    // "-tag <tag>" windows register here, keyed by tag ("" for the default window). Weakly
    // held so a window that dies without deregistering isn't pinned in memory.
    private static final Map<String, WeakReference<MainActivity>> instances = new HashMap<>();
    private String tag = "";
    private boolean redirected;

    /** Redirects a tagged intent that landed on plain MainActivity to MainActivityTagged. Returns the parsed tag, or null if it relaunched. */
    private String relaunchAsTaggedIfNeeded(Intent intent, boolean finishSelf) {
        // Tag comes from the launch Intent's data: either the host of a "termux-x11-window://<tag>"
        // URI, or a bare schemeless value ("-d <tag>") used as the tag directly.
        Uri docData = intent.getData();
        String tag = docData != null && docData.getHost() != null ? docData.getHost()
                : docData != null && docData.getScheme() == null ? docData.toString() : "";

        if (tag.isEmpty() || this instanceof MainActivityTagged)
            return tag;

        if (finishSelf)
            finish();
        startTaggedActivity(new Intent(intent));
        return null;
    }

    public String getTag() {
        return tag;
    }

    /** The window registered under the given "-tag" argument, or the default window for "". */
    public static MainActivity getInstance(String tag) {
        WeakReference<MainActivity> ref = instances.get(tag == null ? "" : tag);
        return ref != null ? ref.get() : null;
    }

    /** Whichever window currently has input focus, or null if none does. */
    public static MainActivity getFocusedInstance() {
        for (WeakReference<MainActivity> ref : instances.values()) {
            MainActivity a = ref.get();
            if (a != null && a.hasWindowFocus())
                return a;
        }
        return null;
    }

    /** All windows that are currently alive. */
    public static List<MainActivity> getInstances() {
        List<MainActivity> result = new ArrayList<>();
        for (WeakReference<MainActivity> ref : instances.values()) {
            MainActivity a = ref.get();
            if (a != null)
                result.add(a);
        }
        return result;
    }

    private void showDisplaysDialog() {
        Set<String> tagSet = new TreeSet<>();
        for (Map.Entry<String, WeakReference<MainActivity>> e : instances.entrySet()) {
            MainActivity a = e.getValue().get();
            if (a != null && a != this && !e.getKey().isEmpty())
                tagSet.add(e.getKey());
        }
        for (String pendingTag : app.pendingConnections.keySet())
            if (!pendingTag.isEmpty())
                tagSet.add(pendingTag);
        tagSet.remove(tag);
        if (tagSet.isEmpty()) {
            Toast.makeText(this, R.string.displays_dialog_empty, Toast.LENGTH_SHORT).show();
            return;
        }
        List<String> tags = new ArrayList<>(tagSet);
        new AlertDialog.Builder(this)
                .setTitle(R.string.displays_dialog_title)
                .setItems(tags.toArray(new CharSequence[0]), (dialog, which) -> startTaggedActivity(new Intent().setData(Uri.parse(tags.get(which)))))
                .setNegativeButton(android.R.string.cancel, null)
                .show();
    }

    /** Launches (or switches to) the MainActivityTagged window for the given intent's data. */
    private void startTaggedActivity(Intent intent) {
        intent.setClass(this, MainActivityTagged.class)
                .addFlags(Intent.FLAG_ACTIVITY_NEW_TASK);
        startActivity(intent, freeformActivityOptions());
    }

    /** ActivityOptions requesting freeform windowing mode. */
    private static Bundle freeformActivityOptions() {
        ActivityOptions opts = ActivityOptions.makeBasic();
        nativeSetLaunchWindowingModeFreeform(opts);
        return opts.toBundle();
    }

    /** The focused window, or any window that hasn't been garbage-collected yet, or null if none are alive. */
    public static MainActivity getFocusedOrAnyInstance() {
        MainActivity focused = getFocusedInstance();
        if (focused != null)
            return focused;
        for (WeakReference<MainActivity> ref : instances.values()) {
            MainActivity a = ref.get();
            if (a != null)
                return a;
        }
        return null;
    }

    private final Set<Integer> pressedKeys = new LinkedHashSet<>();

    public void markKeyPressed(int keyCode) {
        pressedKeys.add(keyCode);
    }

    public void markKeyReleased(int keyCode) {
        pressedKeys.remove(keyCode);
    }

    /** The window that considers the given key code held down, if any. */
    public static MainActivity getInstanceWithPressedKey(int keyCode) {
        for (WeakReference<MainActivity> ref : instances.values()) {
            MainActivity a = ref.get();
            if (a != null && a.pressedKeys.contains(keyCode))
                return a;
        }
        return null;
    }

    /** Whether any window still has a key held down. */
    public static boolean anyInstanceHasPressedKeys() {
        for (WeakReference<MainActivity> ref : instances.values()) {
            MainActivity a = ref.get();
            if (a != null && !a.pressedKeys.isEmpty())
                return true;
        }
        return false;
    }

    public static void clearAllPressedKeys() {
        for (WeakReference<MainActivity> ref : instances.values()) {
            MainActivity a = ref.get();
            if (a != null)
                a.pressedKeys.clear();
        }
    }

    /** Unwraps the {@link MainActivity} a view's {@link Context} was inflated with, if any. */
    public static MainActivity findActivity(Context context) {
        while (context instanceof ContextWrapper) {
            if (context instanceof MainActivity)
                return (MainActivity) context;
            context = ((ContextWrapper) context).getBaseContext();
        }
        return null;
    }

    @Override
    @SuppressLint({"AppCompatMethod", "ObsoleteSdkInt", "ClickableViewAccessibility", "WrongConstant", "UnspecifiedRegisterReceiverFlag"})
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);

        app = (LorieApp) getApplication();

        String parsedTag = relaunchAsTaggedIfNeeded(getIntent(), true);
        if (parsedTag == null) {
            redirected = true;
            return;
        }
        tag = parsedTag;

        instances.put(tag, new WeakReference<>(this));

        prefs = app.getPrefs(this);
        int modeValue = Integer.parseInt(prefs.touchMode.get()) - 1;
        if (modeValue > 2)
            prefs.touchMode.put("1");

        oldFullscreen = prefs.fullscreen.get();
        oldHideCutout = prefs.hideCutout.get();

        // Must be set before LorieView is inflated, because the view decides
        // whether to create the separate cursor SurfaceView.
        CmdEntryPoint.setCursorOverlayEnabled(prefs.cursorOverlay.get());

        requestWindowFeature(Window.FEATURE_NO_TITLE);
        setContentView(R.layout.main_activity);
        applyWindowSettings();

        frm = findViewById(R.id.frame);
        findViewById(R.id.preferences_button).setOnClickListener((l) -> startActivity(new Intent(this, LoriePreferences.class) {{ setAction(Intent.ACTION_MAIN); }}));
        findViewById(R.id.help_button).setOnClickListener((l) -> startActivity(new Intent(Intent.ACTION_VIEW, Uri.parse("https://github.com/termux/termux-x11/blob/master/README.md#running-graphical-applications"))));
        findViewById(R.id.exit_button).setOnClickListener((l) -> finish());
        findViewById(R.id.displays_button).setOnClickListener((l) -> showDisplaysDialog());

        LorieView lorieView = findViewById(R.id.lorieView);
        View lorieParent = (View) lorieView.getParent();

        mInputHandler = new TouchInputHandler(this, new InputEventSender(this, lorieView));
        mLorieKeyListener = (v, k, e) -> {
            InputDevice dev = e.getDevice();
            boolean result = mInputHandler.sendKeyEvent(e);

            // Do not steal dedicated buttons from a full external keyboard.
            if (useTermuxEKBarBehaviour && mExtraKeys != null && (dev == null || dev.isVirtual()))
                mExtraKeys.unsetSpecialKeys();
            return result;
        };

        lorieParent.setOnTouchListener((v, e) -> {
            // Avoid batched MotionEvent objects and reduce potential latency.
            // For reference: https://developer.android.com/develop/ui/views/touch-and-input/stylus-input/advanced-stylus-features#rendering.
            if (e.getActionMasked() == MotionEvent.ACTION_DOWN) {
                lorieParent.requestUnbufferedDispatch(e);
                LatencyTracker.onInput(System.nanoTime());
            } else if (e.getActionMasked() == MotionEvent.ACTION_MOVE) {
                LatencyTracker.onInput(System.nanoTime());
            }

            return mInputHandler.handleTouchEvent(lorieParent, lorieView, e);
        });
        lorieParent.setOnHoverListener((v, e) -> mInputHandler.handleTouchEvent(lorieParent, lorieView, e));
        lorieParent.setOnGenericMotionListener((v, e) -> mInputHandler.handleTouchEvent(lorieParent, lorieView, e));
        if (SDK_INT >= VERSION_CODES.O) {
            lorieView.setOnCapturedPointerListener((v, e) -> mInputHandler.handleTouchEvent(lorieView, lorieView, e));
            lorieParent.setOnCapturedPointerListener((v, e) -> mInputHandler.handleTouchEvent(lorieView, lorieView, e));
        }
        lorieView.setOnKeyListener(mLorieKeyListener);

        lorieView.setCallback((screenWidth, screenHeight, inputTransform) ->
                mInputHandler.handleInputTransformChanged(screenWidth, screenHeight, inputTransform));

        displayManager = (DisplayManager) getSystemService(Context.DISPLAY_SERVICE);
        orientationListener = new OrientationEventListener(this) {
            @Override public void onOrientationChanged(int orientation) {
                setTerminalToolbarViewLayout();
            }
        };
        frm.getViewTreeObserver().addOnGlobalLayoutListener(new ViewTreeObserver.OnGlobalLayoutListener() {
            String savedPos;
            int savedRotation;

            @Override
            public void onGlobalLayout() {
                Display d = frm.getDisplay();
                String pos = prefs.ekbarPosition.get();
                if ((d != null && savedRotation != d.getRotation()) || !Objects.equals(savedPos, pos)) {
                    savedRotation = d == null ? 0 : d.getRotation();
                    savedPos = pos;
                    setTerminalToolbarViewLayout();
                }
            }
        });

        ImeHeightProvider.assistActivity(this);
        registerBackCallback();

        IBinder pendingConnection = app.pendingConnections.remove(tag);
        if (pendingConnection != null)
            connectToService(pendingConnection);

        if (tryConnect()) {
            final View content = findViewById(android.R.id.content);
            content.getViewTreeObserver().addOnPreDrawListener(mOnPredrawListener);
            handler.postDelayed(this::finishStartupDraw, 500);
        }
        onPreferencesChanged("");

        toggleExtraKeys(false, false);

        initStylusAuxButtons();
        initMouseAuxButtons();

        if (SDK_INT >= VERSION_CODES.TIRAMISU
                && checkSelfPermission(Manifest.permission.POST_NOTIFICATIONS) != PERMISSION_GRANTED
                && !shouldShowRequestPermissionRationale(Manifest.permission.POST_NOTIFICATIONS)) {
            requestPermissions(new String[] { Manifest.permission.POST_NOTIFICATIONS }, 0);
        }

        findViewById(android.R.id.content).addOnLayoutChangeListener((v, left, top, right, bottom, oldLeft, oldTop, oldRight, oldBottom) -> makeSureHelpersAreVisibleAndInScreenBounds());
    }

    @Override
    protected void onNewIntent(Intent intent) {
        super.onNewIntent(intent);
        setIntent(intent);
        relaunchAsTaggedIfNeeded(intent, false);
    }

    @Override
    protected void onDestroy() {
        stopWaylandSession();
        if (SDK_INT >= VERSION_CODES.TIRAMISU && backCallback != null) {
            getOnBackInvokedDispatcher().unregisterOnBackInvokedCallback(backCallback);
            backCallback = null;
        }
        handler.removeCallbacks(connectRetry);
        handler.removeCallbacks(screenIdleTimeoutCheck);
        handler.removeCallbacks(serverWatchdog);
        if (mInputHandler != null)
            mInputHandler.onDestroy();
        instances.values().removeIf(ref -> ref.get() == this);
        super.onDestroy();
    }

    //Register the needed events to handle stylus as left, middle and right click
    @SuppressLint("ClickableViewAccessibility")
    private void initStylusAuxButtons() {
        final ViewPager pager = getTerminalToolbarViewPager();
        boolean stylusMenuEnabled = prefs.showStylusClickOverride.get() && getLorieView().connected();
        final float menuUnselectedTrasparency = 0.66f;
        final float menuSelectedTrasparency = 1.0f;
        Button left = findViewById(R.id.button_left_click);
        Button right = findViewById(R.id.button_right_click);
        Button middle = findViewById(R.id.button_middle_click);
        Button visibility = findViewById(R.id.button_visibility);
        LinearLayout overlay = findViewById(R.id.mouse_helper_visibility);
        LinearLayout buttons = findViewById(R.id.mouse_helper_secondary_layer);
        overlay.setOnTouchListener((v, e) -> true);
        overlay.setOnHoverListener((v, e) -> true);
        overlay.setOnGenericMotionListener((v, e) -> true);
        if (SDK_INT >= VERSION_CODES.O)
            overlay.setOnCapturedPointerListener((v, e) -> true);
        overlay.setVisibility(stylusMenuEnabled ? View.VISIBLE : View.GONE);
        View.OnClickListener listener = view -> {
            mInputHandler.mStylusInputHelperMode = (view.equals(left) ? 1 : (view.equals(middle) ? 2 : (view.equals(right) ? 4 : 0)));
            left.setAlpha((mInputHandler.mStylusInputHelperMode == 1) ? menuSelectedTrasparency : menuUnselectedTrasparency);
            middle.setAlpha((mInputHandler.mStylusInputHelperMode == 2) ? menuSelectedTrasparency : menuUnselectedTrasparency);
            right.setAlpha((mInputHandler.mStylusInputHelperMode == 4) ? menuSelectedTrasparency : menuUnselectedTrasparency);
            visibility.setAlpha(menuUnselectedTrasparency);
        };

        left.setOnClickListener(listener);
        middle.setOnClickListener(listener);
        right.setOnClickListener(listener);

        visibility.setOnClickListener(view -> {
            if (buttons.getVisibility() == View.VISIBLE) {
                buttons.setVisibility(View.GONE);
                visibility.setAlpha(menuUnselectedTrasparency);
                int m = mInputHandler.mStylusInputHelperMode;
                visibility.setText(m == 1 ? "L" : (m == 2 ? "M" : (m == 3 ? "R" : "U")));
            } else {
                RectF frmRect = getVisibleFrmRect();
                buttons.setVisibility(View.VISIBLE);
                visibility.setAlpha(menuUnselectedTrasparency);
                visibility.setText("X");

                //Calculate screen border making sure btn is fully inside the view
                float maxX = frmRect.right - 4 * left.getWidth();
                float maxY = frmRect.bottom - 4 * left.getHeight();

                //Make sure the Stylus menu is fully inside the screen
                overlay.setX(MathUtils.clamp(overlay.getX(), frmRect.left, maxX));
                overlay.setY(MathUtils.clamp(overlay.getY(), frmRect.top, maxY));

                int m = mInputHandler.mStylusInputHelperMode;
                listener.onClick(m == 1 ? left : (m == 2 ? middle : (m == 3 ? right : left)));
            }
        });
        //Simulated mouse click 1 = left , 2 = middle , 3 = right
        mInputHandler.mStylusInputHelperMode = 1;
        listener.onClick(left);

        visibility.setOnLongClickListener(v -> {
            v.startDragAndDrop(ClipData.newPlainText("", ""), new View.DragShadowBuilder(visibility) {
                public void onDrawShadow(@NonNull Canvas canvas) {}
            }, null, View.DRAG_FLAG_GLOBAL);

            frm.setOnDragListener((v2, event) -> {
                RectF frmRect = getVisibleFrmRect();

                //Calculate screen border making sure btn is fully inside the view
                float minX = frmRect.left, minY = frmRect.top;
                float maxX = frmRect.right;
                float maxY = frmRect.bottom;

                switch (event.getAction()) {
                    case DragEvent.ACTION_DRAG_LOCATION:
                        //Center touch location with btn icon
                        float dX = event.getX() - visibility.getWidth() / 2.0f;
                        float dY = event.getY() + visibility.getHeight() / 2.0f;

                        //Make sure the dragged btn is inside the view with clamp
                        overlay.setX(MathUtils.clamp(dX, frmRect.left, frmRect.right));
                        overlay.setY(MathUtils.clamp(dY, frmRect.top, frmRect.bottom));
                        break;
                    case DragEvent.ACTION_DRAG_ENDED:
                        overlay.setX(MathUtils.clamp(overlay.getX(), frmRect.left, frmRect.right));
                        overlay.setY(MathUtils.clamp(overlay.getY(), frmRect.top, frmRect.bottom));
                        break;
                }
                return true;
            });

            return true;
        });
    }

    private void showStylusAuxButtons(boolean show) {
        LinearLayout buttons = findViewById(R.id.mouse_helper_visibility);
        if (getLorieView().connected() && show) {
            buttons.setVisibility(View.VISIBLE);
            buttons.setAlpha(isInPictureInPictureMode ? 0.f : 1.f);
        } else {
            //Reset default input back to normal
            mInputHandler.mStylusInputHelperMode = 1;
            final float menuUnselectedTrasparency = 0.66f;
            final float menuSelectedTrasparency = 1.0f;
            findViewById(R.id.button_left_click).setAlpha(menuSelectedTrasparency);
            findViewById(R.id.button_right_click).setAlpha(menuUnselectedTrasparency);
            findViewById(R.id.button_middle_click).setAlpha(menuUnselectedTrasparency);
            findViewById(R.id.button_visibility).setAlpha(menuUnselectedTrasparency);
            buttons.setVisibility(View.GONE);
        }
    }

    private RectF getVisibleFrmRect() {
        final ViewPager pager = getTerminalToolbarViewPager();
        final LorieView lorieView = getLorieView();
        final View sharedParent = (View) frm.getParent(); // also mouse/stylus aux buttons' parent

        // lorieView's available rect already excludes insets/caption/IME, just offset it to sharedParent's coordinates.
        RectF result = new RectF(lorieView.getAvailableRect());
        result.offset(frm.getLeft() + lorieView.getLeft(), frm.getTop() + lorieView.getTop());

        // availableRect only excludes the IME when Reseed is on, so clamp against it unconditionally too.
        result.bottom = Math.min(result.bottom, sharedParent.getHeight() - imeHeight);

        // With adjustHeightForEK on, availableRect already excludes the bar's own space.
        if (pager.getVisibility() == View.VISIBLE && !prefs.adjustHeightForEK.get()) {
            // getLayoutParams() is up to date immediately; getWidth()/getHeight() lag until the next layout pass.
            int barThickness = ((FrameLayout.LayoutParams) pager.getLayoutParams()).height;
            switch (getPagerPosition()) {
                case PAGER_POSITION_TOP:    result.top    = Math.max(result.top, barThickness); break;
                case PAGER_POSITION_BOTTOM: result.bottom = Math.min(result.bottom, sharedParent.getHeight() - imeHeight - barThickness); break;
                case PAGER_POSITION_LEFT:   result.left   = Math.max(result.left, barThickness); break;
                case PAGER_POSITION_RIGHT:  result.right  = Math.min(result.right, sharedParent.getWidth() - barThickness); break;
            }
        }
        return result;
    }

    private void positionNoServerSignal() {
        final View parent = (View) frm.getParent();
        final RectF rect = getVisibleFrmRect();
        final View overlay = findViewById(R.id.no_server_signal);
        overlay.setTranslationX(rect.centerX() - parent.getWidth() / 2f);
        overlay.setTranslationY(rect.bottom - parent.getHeight() - 12 * getResources().getDisplayMetrics().density);
    }

    private void makeSureHelpersAreVisibleAndInScreenBounds() {
        final ViewPager pager = getTerminalToolbarViewPager();
        final RectF frmRect = getVisibleFrmRect();
        positionNoServerSignal();
        View mouseAuxButtons = findViewById(R.id.mouse_buttons);
        View stylusAuxButtons = findViewById(R.id.mouse_helper_visibility);

        mouseAuxButtons.setX(MathUtils.clamp(mouseAuxButtons.getX(), frmRect.left, frmRect.right - mouseAuxButtons.getWidth()));
        mouseAuxButtons.setY(MathUtils.clamp(mouseAuxButtons.getY(), frmRect.top, frmRect.bottom - mouseAuxButtons.getHeight()));
        stylusAuxButtons.setX(MathUtils.clamp(stylusAuxButtons.getX(), frmRect.left, frmRect.right - stylusAuxButtons.getWidth()));
        stylusAuxButtons.setY(MathUtils.clamp(stylusAuxButtons.getY(), frmRect.top, frmRect.bottom - stylusAuxButtons.getHeight()));
    }

    public void toggleStylusAuxButtons() {
        showStylusAuxButtons(findViewById(R.id.mouse_helper_visibility).getVisibility() != View.VISIBLE);
        makeSureHelpersAreVisibleAndInScreenBounds();
    }

    private void showMouseAuxButtons(boolean show) {
        View v = findViewById(R.id.mouse_buttons);
        v.setVisibility((getLorieView().connected() && show && "1".equals(prefs.touchMode.get())) ? View.VISIBLE : View.GONE);
        v.setAlpha(isInPictureInPictureMode ? 0.f : 0.7f);
        makeSureHelpersAreVisibleAndInScreenBounds();
    }

    public void toggleMouseAuxButtons() {
        showMouseAuxButtons(findViewById(R.id.mouse_buttons).getVisibility() != View.VISIBLE);
    }

    void setSize(View v, int width, int height) {
        ViewGroup.LayoutParams p = v.getLayoutParams();
        p.width = (int) (width * getResources().getDisplayMetrics().density);
        p.height = (int) (height * getResources().getDisplayMetrics().density);
        v.setLayoutParams(p);
        v.setMinimumWidth((int) (width * getResources().getDisplayMetrics().density));
        v.setMinimumHeight((int) (height * getResources().getDisplayMetrics().density));
    }

    @SuppressLint("ClickableViewAccessibility")
    void initMouseAuxButtons() {
        final ViewPager pager = getTerminalToolbarViewPager();
        Button left = findViewById(R.id.mouse_button_left_click);
        Button right = findViewById(R.id.mouse_button_right_click);
        Button middle = findViewById(R.id.mouse_button_middle_click);
        ImageButton pos = findViewById(R.id.mouse_buttons_position);
        LinearLayout primaryLayer = findViewById(R.id.mouse_buttons);
        LinearLayout secondaryLayer = findViewById(R.id.mouse_buttons_secondary_layer);

        primaryLayer.setOnHoverListener((v, e) -> true);
        primaryLayer.setOnGenericMotionListener((v, e) -> true);
        if (SDK_INT >= VERSION_CODES.O)
            primaryLayer.setOnCapturedPointerListener((v, e) -> true);

        boolean mouseHelperEnabled = prefs.showMouseHelper.get() && "1".equals(prefs.touchMode.get());
        primaryLayer.setVisibility(mouseHelperEnabled ? View.VISIBLE : View.GONE);

        pos.setOnClickListener((v) -> {
            if (secondaryLayer.getOrientation() == LinearLayout.HORIZONTAL) {
                setSize(left, 48, 96);
                setSize(right, 48, 96);
                secondaryLayer.setOrientation(LinearLayout.VERTICAL);
            } else {
                setSize(left, 96, 48);
                setSize(right, 96, 48);
                secondaryLayer.setOrientation(LinearLayout.HORIZONTAL);
            }
            handler.postDelayed(() -> {
                final RectF frmRect = getVisibleFrmRect();
                primaryLayer.setX(MathUtils.clamp(primaryLayer.getX(), frmRect.left, frmRect.right - primaryLayer.getWidth()));
                primaryLayer.setY(MathUtils.clamp(primaryLayer.getY(), frmRect.top, frmRect.bottom - primaryLayer.getHeight()));
            }, 10);
        });

        Map.of(left, InputStub.BUTTON_LEFT, middle, InputStub.BUTTON_MIDDLE, right, InputStub.BUTTON_RIGHT)
                .forEach((v, b) -> v.setOnTouchListener((__, e) -> {
            switch(e.getAction()) {
                case MotionEvent.ACTION_DOWN:
                case MotionEvent.ACTION_POINTER_DOWN:
                    getLorieView().sendMouseEvent(0, 0, b, true, true);
                    v.setPressed(true);
                    break;
                case MotionEvent.ACTION_UP:
                case MotionEvent.ACTION_POINTER_UP:
                case MotionEvent.ACTION_CANCEL:
                    getLorieView().sendMouseEvent(0, 0, b, false, true);
                    v.setPressed(false);
                    break;
            }
            return true;
        }));

        pos.setOnTouchListener(new View.OnTouchListener() {
            final int touchSlop = (int) Math.pow(ViewConfiguration.get(MainActivity.this).getScaledTouchSlop(), 2);
            final int tapTimeout = ViewConfiguration.getTapTimeout();
            final float[] startRaw = new float[2];
            final float[] startLayerPos = new float[2];
            long startTime;
            @Override
            public boolean onTouch(View v, MotionEvent e) {
                switch(e.getAction()) {
                    case MotionEvent.ACTION_DOWN:
                        startRaw[0] = e.getRawX();
                        startRaw[1] = e.getRawY();
                        startLayerPos[0] = primaryLayer.getX();
                        startLayerPos[1] = primaryLayer.getY();
                        startTime = SystemClock.uptimeMillis();
                        pos.setPressed(true);
                        break;
                    case MotionEvent.ACTION_MOVE: {
                        final RectF frmRect = getVisibleFrmRect();
                        float newX = startLayerPos[0] + (e.getRawX() - startRaw[0]);
                        float newY = startLayerPos[1] + (e.getRawY() - startRaw[1]);
                        primaryLayer.setX(MathUtils.clamp(newX, frmRect.left, frmRect.right - primaryLayer.getWidth()));
                        primaryLayer.setY(MathUtils.clamp(newY, frmRect.top, frmRect.bottom - primaryLayer.getHeight()));
                        break;
                    }
                    case MotionEvent.ACTION_UP: {
                        pos.setPressed(false);
                        float deltaX = e.getRawX() - startRaw[0];
                        float deltaY = e.getRawY() - startRaw[1];

                        if (deltaX * deltaX + deltaY * deltaY < touchSlop && SystemClock.uptimeMillis() - startTime <= tapTimeout) {
                            v.performClick();
                            return true;
                        }
                        break;
                    }
                    case MotionEvent.ACTION_CANCEL:
                        pos.setPressed(false);
                        break;
                }
                return true;
            }
        });
    }

    void connectToService(IBinder ibinder) {
        service = ICmdEntryInterface.Stub.asInterface(ibinder);
        try {
            if (service != null && service.asBinder().isBinderAlive()) {
                Log.v("MainActivity", "Extracting logcat fd.");
                ParcelFileDescriptor logcatOutput = service.getLogcatOutput();
                if (logcatOutput != null)
                    getLorieView().startLogcat(logcatOutput.detachFd());

                tryConnect();
            }
        } catch (Exception e) {
            Log.e("MainActivity", "Something went wrong while we were establishing connection", e);
        }
    }

    /** The X server draws into the surface itself. */
    void windowChanged(Surface surface) {
        // The call waits for the server to take the surface, which a stalled one never does.
        surfacePending = serverStalled();
        if (service == null || surfacePending)
            return;

        try {
            service.windowChanged(surface);
        } catch (RemoteException e) {
            Log.e("MainActivity", "Failed to hand the surface over to the X server", e);
        }
    }

    void cursorWindowChanged(Surface surface) {
        if (service == null || serverStalled())
            return;

        try {
            service.cursorWindowChanged(surface);
        } catch (RemoteException e) {
            Log.e("MainActivity", "Failed to hand the cursor surface over to the X server", e);
        }
    }

    void disconnectService() {
        service = null;

        Log.v("Lorie", "Disconnected");
        runOnUiThread(() -> { getLorieView().connect(-1); clientConnectedStateChanged(); });
    }

    boolean tryConnect() {
        if (getLorieView().connected()) {
            resetConnectRetry();
            return false;
        }
        if (connectStopped) return false;

        if (service == null) {
            boolean requested;
            try {
                requested = getLorieView().requestConnection();
            } catch (Throwable throwable) {
                Log.e("MainActivity", "Could not request the X11 connection", throwable);
                requested = false;
            }
            if (!requested) {
                connectFailed();
                return false;
            }
            scheduleConnect();
            return true;
        }

        try {
            ParcelFileDescriptor fd = service.getXConnection();
            if (fd != null) {
                Log.v("MainActivity", "Extracting X connection socket.");
                getLorieView().connect(fd.detachFd());
                resetConnectRetry();
                clientConnectedStateChanged();
                getLorieView().sendSurface();
                finishStartupDraw();
                getLorieView().triggerCallback();
                getLorieView().reloadPreferences(prefs);
            } else {
                connectFailed();
            }
        } catch (Exception e) {
            Log.e("MainActivity", "Something went wrong while we were establishing connection", e);
            service = null;
            connectFailed();
        }
        return false;
    }

    private void connectFailed() {
        connectFailures++;
        if (connectFailures >= MAX_CONNECT_FAILURES) {
            connectStopped = true;
            handler.removeCallbacks(connectRetry);
            runOnUiThread(this::showStartDesktop);
            return;
        }
        scheduleConnect();
    }

    private void resetConnectRetry() {
        connectFailures = 0;
        connectStopped = false;
        connectBackoffMs = 250L;
        handler.removeCallbacks(connectRetry);
        runOnUiThread(() -> {
            View button = findViewById(R.id.start_desktop_button);
            if (button != null) button.setVisibility(View.GONE);
        });
    }

    private void showStartDesktop() {
        View text = findViewById(R.id.textView);
        if (text instanceof android.widget.TextView)
            ((android.widget.TextView) text).setText(R.string.desktop_not_running);
        View button = findViewById(R.id.start_desktop_button);
        if (button != null) {
            button.setVisibility(View.VISIBLE);
            button.setOnClickListener(v -> requestDesktopStart());
        }
    }

    /** Explicit user action: retry connecting to the X server. */
    private void requestDesktopStart() {
        connectFailures = 0;
        connectStopped = false;
        connectBackoffMs = 250L;
        View button = findViewById(R.id.start_desktop_button);
        if (button != null) button.setVisibility(View.GONE);
        View text = findViewById(R.id.textView);
        if (text instanceof android.widget.TextView)
            ((android.widget.TextView) text).setText(R.string.not_connected);
        scheduleConnect();
    }

    void scheduleConnect() {
        if (connectStopped) return;
        handler.removeCallbacks(connectRetry);
        handler.postDelayed(connectRetry, connectBackoffMs);
        connectBackoffMs = Math.min(connectBackoffMs * 2, 2_000L);
    }

    void onPreferencesChanged(String key) {
        if ("additionalKbdVisible".equals(key))
            return;

        handler.removeCallbacks(this::onPreferencesChangedCallback);
        handler.postDelayed(this::onPreferencesChangedCallback, 100);
    }

    @SuppressLint("UnsafeIntentLaunch")
    void onPreferencesChangedCallback() {
        prefs = app.getPrefs(this);

        // There is no way back to the normal size from picture-in-picture, so the window is closed.
        if (isInPictureInPictureMode && !prefs.PIP.get()) {
            finish();
            return;
        }

        applyWindowSettings();
        LorieView lorieView = getLorieView();

        mInputHandler.reloadPreferences(prefs);
        lorieView.reloadPreferences(prefs);
        CmdEntryPoint.setCursorOverlayEnabled(prefs.cursorOverlay.get());
        reconcileWaylandSession();

        if (mExtraKeys != null)
            mExtraKeys.reload();
        setTerminalToolbarView();

        lorieView.triggerCallback();

        filterOutWinKey = prefs.filterOutWinkey.get();
        if (prefs.enableAccessibilityServiceAutomatically.get())
            KeyInterceptor.launch(this);
        else if (checkSelfPermission(WRITE_SECURE_SETTINGS) == PERMISSION_GRANTED)
            KeyInterceptor.shutdown(true);

        useTermuxEKBarBehaviour = prefs.useTermuxEKBarBehaviour.get();
        showIMEWhileExternalConnected = prefs.showIMEWhileExternalConnected.get();

        findViewById(R.id.mouse_buttons).setVisibility(prefs.showMouseHelper.get() && "1".equals(prefs.touchMode.get()) && getLorieView().connected() ? View.VISIBLE : View.GONE);
        showMouseAuxButtons(prefs.showMouseHelper.get());
        showStylusAuxButtons(prefs.showStylusClickOverride.get());

        getTerminalToolbarViewPager().setAlpha(isInPictureInPictureMode ? 0.f : prefs.adjustHeightForEK.get() ? 1.f : ((float) prefs.opacityEKBar.get())/100);

        lorieView.requestLayout();
        lorieView.invalidate();

        app.refreshNotificationIfShown();
    }

    @Override
    public void onResume() {
        super.onResume();
        if (redirected)
            return;

        app.onActivityResumed(this);

        orientationListener.enable();
        setTerminalToolbarView();
        getLorieView().requestFocus();

        lastServerHeartbeat = lastServerWatchdogRun = SystemClock.uptimeMillis();
        handler.postDelayed(serverWatchdog, SERVER_WATCHDOG_INTERVAL_MS);
        if (!getLorieView().connected()) {
            connectFailures = 0;
            connectStopped = false;
            connectBackoffMs = 250L;
            tryConnect();
        }
    }

    private boolean serverStalled() {
        return getLorieView().connected() && SystemClock.uptimeMillis() - lastServerHeartbeat > SERVER_HEARTBEAT_TIMEOUT_MS;
    }

    private void checkServerHeartbeat() {
        long[] latency = new long[4];
        if (getLorieView().getLatencyStats(latency)) {
            if (latency[0] != lastRenderedFrames) {
                lastRenderedFrames = latency[0];
                LatencyTracker.onFrameCommit(latency[1]);
            }
            if (latency[2] != lastNativeCursorNanos) {
                lastNativeCursorNanos = latency[2];
                LatencyTracker.onNativeCursor(latency[2]);
            }
            LatencyTracker.setCursorOverlay(latency[3] != 0);
        }
        long now = SystemClock.uptimeMillis();
        // A late run means this thread was stalled, so queued heartbeats have not been read yet.
        if (now - lastServerWatchdogRun > SERVER_HEARTBEAT_TIMEOUT_MS / 2)
            lastServerHeartbeat = now;
        lastServerWatchdogRun = now;

        boolean stalled = serverStalled();
        if (surfacePending && !stalled)
            getLorieView().sendSurface();
        positionNoServerSignal();
        findViewById(R.id.no_server_signal).setVisibility(stalled ? View.VISIBLE : View.GONE);
        handler.postDelayed(serverWatchdog, SERVER_WATCHDOG_INTERVAL_MS);
    }

    @Override
    public void onPause() {
        if (redirected) {
            super.onPause();
            return;
        }

        getLorieView().setKeyboardVisible(false);

        handler.removeCallbacks(connectRetry);
        handler.removeCallbacks(serverWatchdog);
        findViewById(R.id.no_server_signal).setVisibility(View.GONE);
        orientationListener.disable();
        super.onPause();

        app.onActivityPaused();
    }

    public LorieView getLorieView() {
        return findViewById(R.id.lorieView);
    }

    public ViewPager getTerminalToolbarViewPager() {
        return findViewById(R.id.terminal_toolbar_view_pager);
    }

    // We can not define function-static variables in Java, so we are defining them outside a function
    private final X11ToolbarViewPager.PageAdapter mPageAdapter =
            new X11ToolbarViewPager.PageAdapter(this, (v, k, e) -> mInputHandler.sendKeyEvent(e));
    private final X11ToolbarViewPager.OnPageChangeListener mOnPageListener = new X11ToolbarViewPager.OnPageChangeListener(this);
    private void setTerminalToolbarView() {
        final ViewPager pager = getTerminalToolbarViewPager();
        ViewGroup parent = (ViewGroup) pager.getParent();

        boolean showNow = !isInPictureInPictureMode && getLorieView().connected() && prefs.showAdditionalKbd.get() && prefs.additionalKbdVisible.get();

        pager.setVisibility(showNow ? View.VISIBLE : View.INVISIBLE);

        if (showNow) {
            if (pager.getAdapter() != mPageAdapter)
                pager.setAdapter(mPageAdapter);
            pager.clearOnPageChangeListeners();
            pager.addOnPageChangeListener(mOnPageListener);
            pager.bringToFront();
        } else {
            parent.removeView(pager);
            parent.addView(pager, 0);
            if (mExtraKeys != null)
                mExtraKeys.unsetSpecialKeys();
        }

        setTerminalToolbarViewLayout();
        getLorieView().requestFocus();
    }

    // Keep in sync with Surface.ROTATION_*
    public static final int PAGER_POSITION_TOP = 0, PAGER_POSITION_LEFT = 1, PAGER_POSITION_BOTTOM = 2, PAGER_POSITION_RIGHT = 3;
    public int getPagerPosition() {
        String _pos = prefs.ekbarPosition.get();
        int pos = "top".equals(_pos) ? PAGER_POSITION_TOP : "left".equals(_pos) ? PAGER_POSITION_LEFT : "bottom".equals(_pos) ? PAGER_POSITION_BOTTOM : "right".equals(_pos) ? PAGER_POSITION_RIGHT : 0;
        if (prefs.ekbarPositionIgnoreOrientation.get()) {
            Display dpy = displayManager.getDisplay(Display.DEFAULT_DISPLAY);
            if (dpy != null)
                pos = (pos + dpy.getRotation()) % 4;
        }
        return pos;
    }

    @SuppressLint("RtlHardcoded")
    private void setTerminalToolbarViewLayout() {
        handler.post(() -> {
            final ViewPager pager = getTerminalToolbarViewPager();
            boolean showNow = pager.getVisibility() == View.VISIBLE;
            ExtraKeysInfo extraKeysInfo = mExtraKeys == null ? null : mExtraKeys.getExtraKeysInfo();
            FrameLayout.LayoutParams layoutParams = (FrameLayout.LayoutParams) pager.getLayoutParams();
            int pos = getPagerPosition();

            // The window is not resized for the keyboard, so a bar along a side has to end above it.
            layoutParams.width = (pos == PAGER_POSITION_LEFT || pos == PAGER_POSITION_RIGHT) ? frm.getHeight() - imeHeight : frm.getWidth();
            layoutParams.height = Math.round(37.5f * getResources().getDisplayMetrics().density *
                    (extraKeysInfo == null ? 0 : extraKeysInfo.getMatrix().length));

            switch (pos) {
                case PAGER_POSITION_TOP:
                case PAGER_POSITION_BOTTOM:
                    layoutParams.gravity = (pos == PAGER_POSITION_TOP ? Gravity.TOP : Gravity.BOTTOM) | Gravity.LEFT;
                    // reset everything we set for "left" and "right"
                    pager.setPivotX(layoutParams.width / 2f);
                    pager.setPivotY(layoutParams.width / 2f);
                    pager.setRotation(0f);
                    pager.setTranslationX(0);
                    break;
                case PAGER_POSITION_LEFT:
                case PAGER_POSITION_RIGHT:
                    layoutParams.gravity = (pos == PAGER_POSITION_LEFT ? Gravity.LEFT : Gravity.RIGHT) | Gravity.TOP;
                    pager.setPivotX(pos == PAGER_POSITION_LEFT ? 0 : layoutParams.width);
                    pager.setPivotY(0f);
                    pager.setRotation(90f * (pos == PAGER_POSITION_LEFT ? 1 : -1));
                    pager.setTranslationX(layoutParams.height * (pos == PAGER_POSITION_LEFT ? 1 : -1));
                    break;
            }
            pager.setLayoutParams(layoutParams);

            ekbarContentInset = prefs.adjustHeightForEK.get() && showNow ? layoutParams.height : 0;
            applyContentInsets();
            makeSureHelpersAreVisibleAndInScreenBounds();
        });
    }

    private int ekbarContentInset = 0;
    private int imeHeight = 0;

    private void applyContentInsets() {
        int pos = getPagerPosition();
        // Only a bar at the bottom has to step aside for the keyboard.
        int bottomMargin = pos == PAGER_POSITION_BOTTOM ? imeHeight : 0;

        // A bottom bar reserving its own space always sits right above the keyboard via bottomMargin,
        // so content must stop there too, regardless of Reseed.
        boolean barReservesKeyboardSpace = pos == PAGER_POSITION_BOTTOM && ekbarContentInset > 0;
        int imeContentInset = barReservesKeyboardSpace ? bottomMargin : (prefs.Reseed.get() ? imeHeight : 0);

        getLorieView().setContentInsets(pos == PAGER_POSITION_LEFT ? ekbarContentInset : 0,
                pos == PAGER_POSITION_TOP ? ekbarContentInset : 0,
                pos == PAGER_POSITION_RIGHT ? ekbarContentInset : 0,
                imeContentInset + (pos == PAGER_POSITION_BOTTOM ? ekbarContentInset : 0));
        getLorieView().setObscuredBottom(imeHeight - imeContentInset);

        ViewPager pager = getTerminalToolbarViewPager();
        ViewGroup.MarginLayoutParams pagerParams = (ViewGroup.MarginLayoutParams) pager.getLayoutParams();
        if (pagerParams.bottomMargin != bottomMargin) {
            pagerParams.bottomMargin = bottomMargin;
            pager.setLayoutParams(pagerParams);
        }
    }

    public void setImeHeight(int height) {
        // Reported on every insets dispatch, but relaying out the bar for it must not become a loop.
        if (imeHeight == height)
            return;

        imeHeight = height;
        setTerminalToolbarViewLayout();
    }

    public void toggleExtraKeys(boolean visible, boolean saveState) {
        boolean enabled = prefs.showAdditionalKbd.get();

        if (enabled && getLorieView().connected() && saveState)
            prefs.additionalKbdVisible.put(visible);

        setTerminalToolbarView();
    }

    public void toggleExtraKeys() {
        toggleExtraKeys(getTerminalToolbarViewPager().getVisibility() != View.VISIBLE, true);
    }

    public boolean handleKey(KeyEvent e) {
        if (filterOutWinKey && (e.getKeyCode() == KEYCODE_META_LEFT || e.getKeyCode() == KEYCODE_META_RIGHT || e.isMetaPressed()))
            return false;
        return mLorieKeyListener.onKey(getLorieView(), e.getKeyCode(), e);
    }

    int orientation, densityDpi;

    @Override
    public void onConfigurationChanged(@NonNull Configuration newConfig) {
        super.onConfigurationChanged(newConfig);
        if (redirected)
            return;

        if (newConfig.densityDpi != densityDpi)
            orientationDeniedAt = null;

        orientation = newConfig.orientation;
        densityDpi = newConfig.densityDpi;
        applyWindowSettings();
        setTerminalToolbarView();
    }

    @SuppressLint("WrongConstant")
    @Override
    public void onWindowFocusChanged(boolean hasFocus) {
        super.onWindowFocusChanged(hasFocus);
        KeyInterceptor.recheck();

        // The system bars come back when the window loses focus.
        if (hasFocus && !redirected) {
            applyImmersiveMode();
            LorieView.markUserActivity();
            handler.removeCallbacks(screenIdleTimeoutCheck);
            checkScreenIdleTimeout();
        }
    }

    @Override
    public void onUserInteraction() {
        super.onUserInteraction();
        if (redirected)
            return;

        LorieView.markUserActivity();
        handler.removeCallbacks(screenIdleTimeoutCheck);
        checkScreenIdleTimeout();
    }

    private void applyImmersiveMode() {
        boolean isFullscreen = prefs.fullscreen.get();

        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
            getWindow().setDecorFitsSystemWindows(!isFullscreen);
            WindowInsetsController controller = getWindow().getInsetsController();
            if (controller != null) {
                if (!isFullscreen)
                    controller.show(WindowInsets.Type.systemBars());
                else {
                    controller.hide(WindowInsets.Type.systemBars());
                    controller.setSystemBarsBehavior(WindowInsetsController.BEHAVIOR_SHOW_TRANSIENT_BARS_BY_SWIPE);
                }
            }
        } else
            getWindow().getDecorView().setSystemUiVisibility(!isFullscreen ? 0 :
                View.SYSTEM_UI_FLAG_LAYOUT_STABLE
                        | View.SYSTEM_UI_FLAG_LAYOUT_HIDE_NAVIGATION
                        | View.SYSTEM_UI_FLAG_LAYOUT_FULLSCREEN
                        | View.SYSTEM_UI_FLAG_HIDE_NAVIGATION
                        | View.SYSTEM_UI_FLAG_FULLSCREEN
                        | View.SYSTEM_UI_FLAG_IMMERSIVE_STICKY);
    }

    private void setWindowFlag(int flag, boolean enabled) {
        if (((getWindow().getAttributes().flags & flag) != 0) == enabled)
            return;

        if (enabled)
            getWindow().addFlags(flag);
        else
            getWindow().clearFlags(flag);
    }

    /** Keeps or drops the screen-on flag based on elapsed idle time, rescheduling itself for the remaining time. */
    private void checkScreenIdleTimeout() {
        String mode = prefs.screenIdleTimeout.get();
        if (!getLorieView().connected() || "never".equals(mode) || "system".equals(mode)) {
            screenIdleTimeoutArmedMode = null;
            return;
        }

        long systemTimeoutMs = Settings.System.getInt(getContentResolver(), Settings.System.SCREEN_OFF_TIMEOUT, 0);
        long timeoutMs = Math.max(Long.parseLong(mode) * 60_000L - systemTimeoutMs, 0);
        long elapsed = (System.nanoTime() / 1_000_000L) - LorieView.getLastInputTimestamp();
        if (elapsed >= timeoutMs) {
            screenIdleTimeoutArmedMode = null;
            setWindowFlag(FLAG_KEEP_SCREEN_ON, false);
        } else {
            screenIdleTimeoutArmedMode = mode;
            setWindowFlag(FLAG_KEEP_SCREEN_ON, true);
            handler.postDelayed(screenIdleTimeoutCheck, timeoutMs - elapsed);
        }
    }

    /** Syncs screenIdleTimeout state/timer to the current preference without extending an already-scheduled check. */
    private void applyScreenIdleTimeout() {
        String mode = prefs.screenIdleTimeout.get();
        boolean connected = getLorieView().connected();
        if (!connected || "never".equals(mode) || "system".equals(mode)) {
            handler.removeCallbacks(screenIdleTimeoutCheck);
            screenIdleTimeoutArmedMode = null;
            setWindowFlag(FLAG_KEEP_SCREEN_ON, connected && "never".equals(mode));
        } else if (!mode.equals(screenIdleTimeoutArmedMode)) {
            handler.removeCallbacks(screenIdleTimeoutCheck);
            checkScreenIdleTimeout();
        }
    }

    void applyWindowSettings() {
        Window window = getWindow();
        boolean fullscreen = prefs.fullscreen.get();
        boolean hideCutout = prefs.hideCutout.get();

        // Recreating would take the window out of picture-in-picture, so it waits for the normal size.
        if (!isInPictureInPictureMode && (oldHideCutout != hideCutout || oldFullscreen != fullscreen)) {
            oldHideCutout = hideCutout;
            oldFullscreen = fullscreen;
            // For some reason cutout or fullscreen change makes layout calculations wrong and invalid.
            // I did not find simple and reliable way to fix it so it is better to start from the beginning.
            recreate();
            return;
        }

        int requestedOrientation;
        switch (isInMultiWindowMode() ? "auto" : prefs.forceOrientation.get()) {
            case "portrait": requestedOrientation = ActivityInfo.SCREEN_ORIENTATION_PORTRAIT; break;
            case "landscape": requestedOrientation = ActivityInfo.SCREEN_ORIENTATION_LANDSCAPE; break;
            case "reverse portrait": requestedOrientation = ActivityInfo.SCREEN_ORIENTATION_REVERSE_PORTRAIT; break;
            case "reverse landscape": requestedOrientation = ActivityInfo.SCREEN_ORIENTATION_REVERSE_LANDSCAPE; break;
            default: requestedOrientation = ActivityInfo.SCREEN_ORIENTATION_UNSPECIFIED;
        }

        // A display ignoring orientation requests letterboxes the window into the requested
        // proportions instead of rotating, leaving the rest of the screen unusable. The request is
        // retried once the display changes, the next one may well honour it.
        if (SDK_INT >= VERSION_CODES.R) {
            WindowManager wm = getWindowManager();
            Rect display = wm.getMaximumWindowMetrics().getBounds();
            if (requestedOrientation != ActivityInfo.SCREEN_ORIENTATION_UNSPECIFIED && !wm.getCurrentWindowMetrics().getBounds().equals(display))
                orientationDeniedAt = display;
            if (display.equals(orientationDeniedAt))
                requestedOrientation = ActivityInfo.SCREEN_ORIENTATION_UNSPECIFIED;
        }

        if (getRequestedOrientation() != requestedOrientation)
            setRequestedOrientation(requestedOrientation);

        if (SDK_INT >= VERSION_CODES.P) {
            WindowManager.LayoutParams attributes = window.getAttributes();
            int cutoutMode = !hideCutout ? LAYOUT_IN_DISPLAY_CUTOUT_MODE_NEVER :
                    (SDK_INT >= VERSION_CODES.R ? LAYOUT_IN_DISPLAY_CUTOUT_MODE_ALWAYS : LAYOUT_IN_DISPLAY_CUTOUT_MODE_SHORT_EDGES);
            if (attributes.layoutInDisplayCutoutMode != cutoutMode) {
                attributes.layoutInDisplayCutoutMode = cutoutMode;
                window.setAttributes(attributes);
            }
        }

        setWindowFlag(FLAG_FULLSCREEN, fullscreen);
        applyScreenIdleTimeout();
        applyImmersiveMode();

        View contentChild = ((FrameLayout) findViewById(android.R.id.content)).getChildAt(0);
        if (contentChild.getFitsSystemWindows() == fullscreen) {
            contentChild.setFitsSystemWindows(!fullscreen);
            ViewCompat.requestApplyInsets(contentChild);
        }
    }

    private void registerBackCallback() {
        if (SDK_INT < VERSION_CODES.TIRAMISU)
            return;
        backCallback = () -> handleBackAction();
        getOnBackInvokedDispatcher().registerOnBackInvokedCallback(
                OnBackInvokedDispatcher.PRIORITY_DEFAULT, backCallback);
    }

    private boolean handleBackAction() {
        return mInputHandler != null && mInputHandler.handleBackButton();
    }

    @Override
    public void onBackPressed() {
        handleBackAction();
    }

    private static float getSystemDimenFloat(String name, float fallback) {
        Resources resources = Resources.getSystem();
        TypedValue value = new TypedValue();
        int id = resources.getIdentifier(name, "dimen", "android");
        if (id != 0)
            resources.getValue(id, value, true);
        return value.type == TypedValue.TYPE_FLOAT ? value.getFloat() : fallback;
    }

    public static boolean hasPipPermission(@NonNull Context context) {
        AppOpsManager appOpsManager = (AppOpsManager) context.getSystemService(Context.APP_OPS_SERVICE);
        if (appOpsManager == null)
            return false;
        else if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.Q)
            return appOpsManager.unsafeCheckOpNoThrow(AppOpsManager.OPSTR_PICTURE_IN_PICTURE, android.os.Process.myUid(), context.getPackageName()) == AppOpsManager.MODE_ALLOWED;
        else
            return appOpsManager.checkOpNoThrow(AppOpsManager.OPSTR_PICTURE_IN_PICTURE, android.os.Process.myUid(), context.getPackageName()) == AppOpsManager.MODE_ALLOWED;
    }

    @RequiresApi(api = VERSION_CODES.O)
    @Override
    public void onUserLeaveHint() {
        if (redirected || !prefs.PIP.get() || !hasPipPermission(this) || !getLorieView().connected())
            return;

        PictureInPictureParams.Builder params = new PictureInPictureParams.Builder();
        Rational aspectRatio = getLorieView().getScreenAspectRatio();
        if (aspectRatio != null) {
            float clamped = MathUtils.clamp(aspectRatio.floatValue(), MIN_PIP_ASPECT_RATIO, MAX_PIP_ASPECT_RATIO);
            if (clamped != aspectRatio.floatValue())
                // Truncating instead of rounding keeps the ratio from landing back outside of the range.
                aspectRatio = clamped > 1 ? new Rational((int) (clamped * 1000), 1000) : new Rational(1000, (int) (1000 / clamped));
            params.setAspectRatio(aspectRatio);
        }

        getLorieView().freezeDimensions(true);
        if (!enterPictureInPictureMode(params.build()))
            getLorieView().freezeDimensions(false);
    }

    @Override
    public void onPictureInPictureModeChanged(boolean isInPictureInPictureMode, @NonNull Configuration newConfig) {
        this.isInPictureInPictureMode = isInPictureInPictureMode;
        getLorieView().onPictureInPictureModeChanged(isInPictureInPictureMode);
        final ViewPager pager = getTerminalToolbarViewPager();
        pager.setAlpha(isInPictureInPictureMode ? 0.f : prefs.adjustHeightForEK.get() ? 1.f : ((float) prefs.opacityEKBar.get())/100);
        findViewById(R.id.mouse_buttons).setAlpha(isInPictureInPictureMode ? 0.f : 0.7f);
        findViewById(R.id.mouse_helper_visibility).setAlpha(isInPictureInPictureMode ? 0.f : 1.f);
        setTerminalToolbarView();
        if (!isInPictureInPictureMode)
            applyWindowSettings();

        super.onPictureInPictureModeChanged(isInPictureInPictureMode, newConfig);
    }

    /**
     * Manually toggle soft keyboard visibility
     */
    public void toggleKeyboardVisibility() {
        Log.d("MainActivity", "Toggling keyboard visibility");
        LorieView view = getLorieView();
        if (!externalKeyboardConnected || showIMEWhileExternalConnected)
            view.toggleKeyboardVisible();
        else
            view.setKeyboardVisible(false);
    }

    @SuppressWarnings("SameParameterValue")

    // --- Wayland (nested compositor) session -----------------------------------
    // Display-server preference: "x11" (direct Xlorie, default) or "wayland".
    // Wayland mode starts a wlroots compositor (labwc preferred) as a client
    // of this X server (WLR_BACKENDS=x11) and hands Wayland clients its socket
    // via ~/.lx11-wayland.env. Rendering still goes through libXlorie, so this
    // is a nested compositor, not a native Wayland display server (Termux
    // Launcher's embedded display is X11-only for the same reason).
    private String termuxPrefix() {
        String prefix = System.getenv("PREFIX");
        if (prefix != null && !prefix.isEmpty())
            return prefix;
        // /data/data/com.termux.x11/files -> /data/data/com.termux/files/usr
        return new File(getFilesDir().getParentFile().getParentFile(), "com.termux/files/usr").getAbsolutePath();
    }

    private void reconcileWaylandSession() {
        if (prefs == null || getLorieView() == null)
            return;
        boolean want = "wayland".equals(prefs.displayServer.get()) && getLorieView().connected();
        if (want && !waylandSessionLaunched)
            startWaylandSession();
        else if (!want && waylandSessionLaunched)
            stopWaylandSession();
    }

    private void startWaylandSession() {
        waylandSessionLaunched = true;
        String prefix = termuxPrefix();
        File bin = new File(prefix, "bin");
        boolean hasCompositor = new File(bin, "labwc").exists()
                || new File(bin, "weston").exists()
                || new File(bin, "phoc").exists();
        if (!hasCompositor) {
            Toast.makeText(this, R.string.wayland_compositor_missing, Toast.LENGTH_LONG).show();
            Log.e("LX11", "Wayland mode: no compositor found (labwc/weston/phoc), run: pkg install labwc");
            waylandSessionLaunched = false;
            return;
        }
        String runtime = System.getenv("XDG_RUNTIME_DIR");
        if (runtime == null || runtime.isEmpty())
            runtime = prefix + "/tmp";
        String home = prefix.endsWith("/files/usr")
                ? prefix.substring(0, prefix.length() - "/files/usr".length()) + "/files/home"
                : System.getenv("HOME");
        String script =
                "export DISPLAY=:0\n"
                + "export XDG_RUNTIME_DIR=" + runtime + "\n"
                + "mkdir -p \"$XDG_RUNTIME_DIR\" && chmod 700 \"$XDG_RUNTIME_DIR\" 2>/dev/null\n"
                + "[ -f \"$HOME/.config/termux-launcher/x11-gpu.env\" ] && . \"$HOME/.config/termux-launcher/x11-gpu.env\" 2>/dev/null\n"
                + "if [ -n \"$GALLIUM_DRIVER\" ] && [ ! -e \"$PREFIX/tmp/.virgl_test\" ] && command -v virgl_test_server_android >/dev/null 2>&1; then setsid virgl_test_server_android >/dev/null 2>&1 & fi\n"
                + "export WLR_BACKENDS=x11 WAYLAND_DISPLAY=wayland-0\n"
                + "mkdir -p \"$HOME/.local/state\"\n"
                + "printf 'export WAYLAND_DISPLAY=%s\\nexport XDG_RUNTIME_DIR=%s\\n' \"$WAYLAND_DISPLAY\" \"$XDG_RUNTIME_DIR\" > \"$HOME/.lx11-wayland.env\"\n"
                + "LOG=\"$HOME/.local/state/lx11-wayland.log\"\n"
                + "if command -v labwc >/dev/null 2>&1; then echo starting labwc >>\"$LOG\"; exec labwc\n"
                + "elif command -v weston >/dev/null 2>&1; then echo starting weston >>\"$LOG\"; exec weston --backend=x11\n"
                + "elif command -v phoc >/dev/null 2>&1; then echo starting phoc >>\"$LOG\"; exec phoc\n"
                + "else echo no Wayland compositor found >>\"$LOG\"; exit 127; fi\n";
        try {
            ProcessBuilder pb = new ProcessBuilder("/system/bin/sh", "-c", script);
            pb.environment().put("DISPLAY", ":0");
            pb.environment().put("PREFIX", prefix);
            if (home != null)
                pb.environment().put("HOME", home);
            pb.environment().put("XDG_RUNTIME_DIR", runtime);
            pb.redirectErrorStream(true);
            pb.redirectOutput(new File(getFilesDir(), "lx11-wayland.log"));
            waylandProcess = pb.start();
            Log.i("LX11", "Wayland session starter launched");
        } catch (Exception e) {
            Log.e("LX11", "Could not start Wayland session", e);
            waylandSessionLaunched = false;
            waylandProcess = null;
        }
    }

    private void stopWaylandSession() {
        waylandSessionLaunched = false;
        if (waylandProcess != null) {
            waylandProcess.destroy();
            waylandProcess = null;
        }
    }

    void clientConnectedStateChanged() {
        runOnUiThread(()-> {
            boolean connected = getLorieView().connected();
            lastServerHeartbeat = SystemClock.uptimeMillis();
            if (!connected)
                setCapturingEnabled(false);
            else if (mExtraKeys != null)
                mExtraKeys.unsetSpecialKeys();

            // A picture-in-picture window has nothing to show without a client, and there is no way
            // back to the normal size from it, so the window is closed.
            if (!connected && isInPictureInPictureMode) {
                finish();
                return;
            }

            setTerminalToolbarView();
            findViewById(R.id.mouse_buttons).setVisibility(prefs.showMouseHelper.get() && "1".equals(prefs.touchMode.get()) && connected ? View.VISIBLE : View.GONE);
            findViewById(R.id.stub).setVisibility(connected?View.INVISIBLE:View.VISIBLE);
            findViewById(R.id.no_server_signal).setVisibility(View.GONE);
            getLorieView().setVisibility(connected?View.VISIBLE:View.INVISIBLE);

            // We should recover connection in the case if file descriptor for some reason was broken...
            if (!connected)
                tryConnect();
            else
                getLorieView().setPointerIcon(PointerIcon.getSystemIcon(this, PointerIcon.TYPE_NULL));

            applyWindowSettings();
            reconcileWaylandSession();
        });
    }

    public void getRealMetrics(DisplayMetrics m) {
        if (getLorieView() != null && getLorieView().getDisplay() != null)
            getLorieView().getDisplay().getRealMetrics(m);
    }

    public void setCapturingEnabled(boolean enabled) {
        if (mInputHandler != null)
            mInputHandler.setCapturingEnabled(enabled);
    }

    public boolean shouldInterceptKeys() {
        View textInput = findViewById(R.id.terminal_toolbar_text_input);
        if (mInputHandler == null || !hasWindowFocus() || (textInput != null && textInput.isFocused()))
            return false;

        return mInputHandler.shouldInterceptKeys();
    }

    public void setExternalKeyboardConnected(boolean connected) {
        externalKeyboardConnected = connected;
        EditText textInput = findViewById(R.id.terminal_toolbar_text_input);
        if (textInput != null)
            textInput.setShowSoftInputOnFocus(!connected || showIMEWhileExternalConnected);
        if (connected && !showIMEWhileExternalConnected)
            getLorieView().setKeyboardVisible(false);
        getLorieView().requestFocus();
    }

    private static native void nativeSetLaunchWindowingModeFreeform(Object activityOptions);

    static {
        System.loadLibrary("Xlorie");
    }

    public static class MainActivityTagged extends MainActivity {
    }
}
