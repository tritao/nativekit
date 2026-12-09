package io.nativekit;

import static io.nativekit.NativeKitInputValues.*;
import static io.nativekit.NativeKitAccessibilityValues.*;

import android.annotation.SuppressLint;
import android.app.Activity;
import android.content.ClipData;
import android.content.ClipboardManager;
import android.content.Context;
import android.content.Intent;
import android.content.UriPermission;
import android.content.ContextWrapper;
import android.hardware.input.InputManager;
import android.hardware.Sensor;
import android.hardware.SensorEvent;
import android.hardware.SensorEventListener;
import android.hardware.SensorManager;
import android.content.res.Configuration;
import android.database.Cursor;
import android.graphics.Color;
import android.graphics.Matrix;
import android.graphics.Rect;
import android.graphics.RectF;
import android.graphics.PixelFormat;
import android.graphics.PointF;
import android.net.Uri;
import android.os.Build;
import android.os.Bundle;
import android.os.Environment;
import android.os.ParcelFileDescriptor;
import android.os.Handler;
import android.os.Looper;
import android.os.VibrationEffect;
import android.os.Vibrator;
import android.provider.OpenableColumns;
import android.provider.Settings;
import android.view.Choreographer;
import android.view.Display;
import android.view.View;
import android.view.ViewGroup;
import android.view.ViewParent;
import android.view.WindowManager;
import android.view.accessibility.AccessibilityEvent;
import android.view.accessibility.AccessibilityManager;
import android.view.accessibility.AccessibilityNodeInfo;
import android.view.accessibility.AccessibilityNodeProvider;
import android.view.Surface;
import android.view.SurfaceHolder;
import android.view.SurfaceView;
import android.view.InputDevice;
import android.view.KeyEvent;
import android.view.MotionEvent;
import android.view.OrientationEventListener;
import android.view.inputmethod.BaseInputConnection;
import android.view.inputmethod.CursorAnchorInfo;
import android.view.inputmethod.EditorInfo;
import android.view.inputmethod.InputConnection;
import android.view.inputmethod.InputMethodManager;
import android.text.Editable;
import android.text.InputType;
import android.text.Selection;
import android.text.SpannableStringBuilder;
import android.view.DragAndDropPermissions;
import android.view.DragEvent;
import android.webkit.RenderProcessGoneDetail;
import android.webkit.WebResourceError;
import android.webkit.WebResourceRequest;
import android.webkit.WebView;
import android.webkit.WebViewClient;
import androidx.annotation.Nullable;
import androidx.core.graphics.Insets;
import androidx.core.view.ViewCompat;
import androidx.core.view.WindowInsetsCompat;
import androidx.webkit.WebViewCompat;
import androidx.webkit.WebViewFeature;
import java.util.ArrayList;
import java.util.Collections;
import java.util.HashMap;
import java.util.Map;
import java.util.HashSet;
import java.util.Set;
import java.util.Locale;

/** Package-private JNI implementation. Public consumers use NativeKitHost. */
final class NativeKitBridge {
    // Stable NativeKit categories from nativekit_webview.h. Android error codes are translated
    // here so platform-specific WebViewClient.ERROR_* values never cross the JNI boundary.
    private static final int NK_NAVIGATION_ERROR_OTHER = 0;
    private static final int NK_NAVIGATION_ERROR_REQUEST = 1;
    private static final int NK_NAVIGATION_ERROR_AUTH = 2;
    private static final int NK_NAVIGATION_ERROR_SECURITY = 3;
    private static final int NK_NAVIGATION_ERROR_NOT_FOUND = 4;
    private static final int NK_NAVIGATION_ERROR_CONNECTION = 5;

    // Values mirror the stable NativeKit C enums without exposing platform-specific raw
    // integers at each call site.
    private static final int NK_DIRECTORY_HOME = 1;
    private static final int NK_DIRECTORY_DESKTOP = 2;
    private static final int NK_DIRECTORY_DOCUMENTS = 3;
    private static final int NK_DIRECTORY_DOWNLOADS = 4;
    private static final int NK_DIRECTORY_CACHE = 5;
    private static final int NK_DIRECTORY_CONFIG = 6;
    private static final int NK_DIRECTORY_DATA = 7;
    private static final int NK_DIRECTORY_TEMP = 8;
    private static final int NK_DIRECTORY_APPLICATION = 9;
    private static final int NK_DIRECTORY_APPLICATION_STORAGE = 10;
    private static final int NK_DIRECTORY_FONTS = 11;
    private static final int NK_MOBILE_LIFECYCLE_ACTIVE = 1;
    private static final int NK_MOBILE_LIFECYCLE_BACKGROUND = 3;
    private static final int NK_SYSTEM_STRING_PLATFORM_VERSION = 2;
    private static final int NK_SYSTEM_STRING_DEVICE_VENDOR = 4;
    private static final int NK_SYSTEM_STRING_DEVICE_MODEL = 5;
    private static final int NK_ORIENTATION_UNKNOWN = 0;
    private static final int NK_ORIENTATION_PORTRAIT = 1;
    private static final int NK_ORIENTATION_PORTRAIT_UPSIDE_DOWN = 2;
    private static final int NK_ORIENTATION_LANDSCAPE_LEFT = 3;
    private static final int NK_ORIENTATION_LANDSCAPE_RIGHT = 4;
    private static final int NK_ORIENTATION_ANGLE_QUARTER = 45;
    private static final int NK_ORIENTATION_ANGLE_HALF = 135;
    private static final int NK_ORIENTATION_ANGLE_THREE_QUARTERS = 225;
    private static final int NK_ORIENTATION_ANGLE_FULL = 315;

    private static final Map<Long, ViewGroup> observedHosts = new HashMap<>();
    private static final Map<Long, OrientationEventListener> orientationListeners =
        new HashMap<>();
    private static final Map<Long, ArrayList<DragAndDropPermissions>> dropPermissions =
        new HashMap<>();
    private static final Set<Long> cancelledDialogs = new HashSet<>();
    private static InputManager inputManager;
    private static InputManager.InputDeviceListener inputDeviceListener;
    private static SensorManager sensorManager;
    private static Context sensorContext;
    private static final Map<Integer, Long> sensorHandles = new HashMap<>();
    private static final Map<Integer, Sensor> activeSensors = new HashMap<>();
    // Keep Android-only handler creation lazy.  NativeKitBridge also contains pure JVM helpers
    // that are exercised without an Android Looper during unit tests.
    private static Handler mainHandler;
    private static Runnable vibrationStop;
    private static final SensorEventListener sensorListener = new SensorEventListener() {
        @Override
        public void onSensorChanged(SensorEvent event) {
            Long handle = sensorHandles.get(event.sensor.getType());
            if (handle == null || event.values == null)
                return;
            float x = event.values.length > 0 ? event.values[0] : 0;
            float y = event.values.length > 1 ? event.values[1] : 0;
            float z = event.values.length > 2 ? event.values[2] : 0;
            float w = event.values.length > 3 ? event.values[3] : 0;
            nativeOnSensor(handle, event.sensor.getType(), x, y, z, w, event.accuracy);
        }

        @Override
        public void onAccuracyChanged(Sensor sensor, int accuracy) {}
    };

    private NativeKitBridge() {}

    private static synchronized Handler mainHandler() {
        if (mainHandler == null) {
            Looper looper = Looper.getMainLooper();
            if (looper == null)
                return null;
            mainHandler = new Handler(looper);
        }
        return mainHandler;
    }

    private static void ensureSensors(Context context) {
        if (sensorManager == null && context != null) {
            sensorContext = context.getApplicationContext();
            sensorManager = (SensorManager)sensorContext.getSystemService(Context.SENSOR_SERVICE);
        }
    }

    static boolean sensorAvailable(int type) {
        ensureSensors(sensorContext);
        return sensorManager != null && sensorManager.getDefaultSensor(type) != null;
    }

    static boolean startSensor(long handle, int type, long intervalNanos, long latencyNanos) {
        ensureSensors(sensorContext);
        if (sensorManager == null)
            return false;
        Sensor sensor = sensorManager.getDefaultSensor(type);
        if (sensor == null)
            return false;
        Handler handler = mainHandler();
        if (handler == null)
            return false;
        int periodUs = intervalNanos <= 0 ? 20000
                                          : (int)Math.max(1, Math.min(Integer.MAX_VALUE,
                                              intervalNanos / 1000L));
        int latencyUs = latencyNanos <= 0 ? 0
                                          : (int)Math.min(Integer.MAX_VALUE, latencyNanos / 1000L);
        sensorHandles.put(type, handle);
        activeSensors.put(type, sensor);
        final boolean registered = sensorManager.registerListener(sensorListener, sensor, periodUs,
                                                                   latencyUs, handler);
        if (!registered) {
            sensorHandles.remove(type);
            activeSensors.remove(type);
        }
        return registered;
    }

    static boolean stopSensor(long handle) {
        if (sensorManager == null)
            return false;
        Integer foundType = null;
        for (Map.Entry<Integer, Long> entry : sensorHandles.entrySet()) {
            if (entry.getValue() == handle) {
                foundType = entry.getKey();
                break;
            }
        }
        if (foundType == null)
            return false;
        Sensor sensor = activeSensors.remove(foundType);
        sensorHandles.remove(foundType);
        if (sensor != null)
            sensorManager.unregisterListener(sensorListener, sensor);
        return true;
    }

    static void stopAllSensors() {
        if (sensorManager != null)
            sensorManager.unregisterListener(sensorListener);
        activeSensors.clear();
        sensorHandles.clear();
    }

    static boolean vibrate(int periodMs, int durationMs, float intensity) {
        if (sensorContext == null)
            return false;
        Vibrator vibrator = (Vibrator)sensorContext.getSystemService(Context.VIBRATOR_SERVICE);
        if (vibrator == null || !vibrator.hasVibrator())
            return false;
        Handler handler = mainHandler();
        if (handler == null)
            return false;
        int amplitude = Math.max(1, Math.min(255, Math.round(intensity * 255f)));
        if (Build.VERSION.SDK_INT >= 26) {
            VibrationEffect effect;
            if (periodMs > 0 && periodMs < durationMs) {
                long on = Math.max(1, periodMs / 2L);
                long off = Math.max(1, periodMs - on);
                effect = VibrationEffect.createWaveform(new long[] {0, on, off},
                    new int[] {0, amplitude, 0}, 1);
            } else {
                effect = VibrationEffect.createOneShot(durationMs, amplitude);
            }
            vibrator.vibrate(effect);
        } else {
            vibrator.vibrate(durationMs);
        }
        if (vibrationStop != null)
            handler.removeCallbacks(vibrationStop);
        vibrationStop = vibrator::cancel;
        handler.postDelayed(vibrationStop, durationMs);
        return true;
    }

    static boolean stopVibration() {
        if (sensorContext == null)
            return false;
        Vibrator vibrator = (Vibrator)sensorContext.getSystemService(Context.VIBRATOR_SERVICE);
        if (vibrator == null)
            return false;
        Handler handler = mainHandler();
        if (handler == null)
            return false;
        if (vibrationStop != null)
            handler.removeCallbacks(vibrationStop);
        vibrator.cancel();
        return true;
    }

    static boolean rumbleGamepad(int deviceId, float low, float high, int durationMs) {
        InputDevice device = InputDevice.getDevice(deviceId);
        if (device == null)
            return false;
        Vibrator vibrator = device.getVibrator();
        if (vibrator == null || !vibrator.hasVibrator())
            return false;
        int amplitude = Math.max(1, Math.min(255, Math.round(Math.max(low, high) * 255f)));
        if (Build.VERSION.SDK_INT >= 26)
            vibrator.vibrate(VibrationEffect.createOneShot(durationMs, amplitude));
        else
            vibrator.vibrate(durationMs);
        return true;
    }

    static boolean stopGamepadRumble(int deviceId) {
        InputDevice device = InputDevice.getDevice(deviceId);
        if (device == null)
            return false;
        Vibrator vibrator = device.getVibrator();
        if (vibrator == null)
            return false;
        vibrator.cancel();
        return true;
    }

    private static final class NativeSurfaceView extends SurfaceView {
        private final long nativeHandle;
        private boolean frameCallbackEnabled;
        private final Choreographer.FrameCallback frameCallback = new Choreographer.FrameCallback() {
            @Override
            public void doFrame(long frameTimeNanos) {
                if (!frameCallbackEnabled)
                    return;
                nativeOnSurfaceFrame(nativeHandle);
                if (frameCallbackEnabled)
                    Choreographer.getInstance().postFrameCallback(this);
            }
        };
        private final SpannableStringBuilder editable = new SpannableStringBuilder();
        @Nullable private BaseInputConnection editorConnection;
        private boolean structuredTextInput;
        private boolean textInputActive;
        private boolean synchronizingTextInput;
        private int pendingCompositionStart = -1;
        private int pendingCompositionEnd = -1;
        private int textStart;
        private int documentLength;
        @TextInputType private int textInputType = TEXT_INPUT_TEXT;
        @TextInputFlags private int textInputFlags;
        @TextInputAction private int textInputAction = TEXT_INPUT_ACTION_DEFAULT;
        private float cursorX;
        private float cursorY;
        private float cursorWidth;
        private float cursorHeight;
        // Packed as x, y, width, height in surface-local logical pixels.
        @Nullable private float[] selectionRects;
        @Nullable private float[] compositionRects;
        private final Map<Integer, SemanticNode> semanticNodes = new HashMap<>();
        // Each parent's children (0 for the top level) in childIndex order, kept as nodes are set and removed, so
        // finding children or removing a subtree costs what it touches, not the size of the tree.
        private final Map<Integer, ArrayList<Integer>> semanticChildren = new HashMap<>();
        private final SemanticProvider semanticProvider = new SemanticProvider();
        private int accessibilityFocus;
        private int hoveredSemanticNode;
        private boolean batchingSemanticUpdate;

        private static final class SemanticNode {
            int id;
            int parent;
            int childIndex;
            int role;
            int states;
            int actions;
            int flags;
            float x;
            float y;
            float width;
            float height;
            String label;
            String value;
            double numericValue;
            double numericMinimum;
            double numericMaximum;
            int textStart;
            int documentLength;
            int selectionStart;
            int selectionEnd;
            int[] textRangePositions = new int[0];
            float[] textRangeBounds = new float[0];
        }

        NativeSurfaceView(Context context, long handle) {
            super(context);
            nativeHandle = handle;
            frameCallbackEnabled = false;
            setFocusable(true);
            setFocusableInTouchMode(true);
            setImportantForAccessibility(View.IMPORTANT_FOR_ACCESSIBILITY_YES);
        }

        void setFrameCallbackEnabled(boolean enabled) {
            if (frameCallbackEnabled == enabled)
                return;
            frameCallbackEnabled = enabled;
            Choreographer choreographer = Choreographer.getInstance();
            if (enabled)
                choreographer.postFrameCallback(frameCallback);
            else
                choreographer.removeFrameCallback(frameCallback);
        }

        @Override
        public AccessibilityNodeProvider getAccessibilityNodeProvider() {
            return semanticNodes.isEmpty() ? null : semanticProvider;
        }

        @Override
        public boolean dispatchHoverEvent(MotionEvent event) {
            AccessibilityManager manager = (AccessibilityManager)getContext().getSystemService(
                Context.ACCESSIBILITY_SERVICE);
            if (manager == null || !manager.isTouchExplorationEnabled())
                return super.dispatchHoverEvent(event);
            int action = event.getActionMasked();
            int target = action == MotionEvent.ACTION_HOVER_EXIT
                ? 0 : semanticNodeAt(logical(event.getX()), logical(event.getY()));
            if (target != hoveredSemanticNode) {
                if (hoveredSemanticNode != 0)
                    sendVirtualEvent(hoveredSemanticNode,
                                     AccessibilityEvent.TYPE_VIEW_HOVER_EXIT);
                hoveredSemanticNode = target;
                if (target != 0)
                    sendVirtualEvent(target, AccessibilityEvent.TYPE_VIEW_HOVER_ENTER);
            }
            return target != 0 || action == MotionEvent.ACTION_HOVER_EXIT;
        }

        private int semanticNodeAt(float x, float y) {
            SemanticNode result = null;
            RectF resultBounds = null;
            for (SemanticNode node : semanticNodes.values()) {
                RectF bounds = semanticBounds(node);
                if (x < bounds.left || y < bounds.top || x >= bounds.right || y >= bounds.bottom)
                    continue;
                if (result == null || semanticDepth(node) > semanticDepth(result) ||
                    (semanticDepth(node) == semanticDepth(result) &&
                     bounds.width() * bounds.height() <
                         resultBounds.width() * resultBounds.height())) {
                    result = node;
                    resultBounds = bounds;
                }
            }
            return result == null ? 0 : result.id;
        }

        /* The surface-local origin of the space a node's x, y and text ranges are given in: the
           surface's, or with relative bounds its parent's top-left corner, found the same way. */
        private PointF semanticSpace(SemanticNode node) {
            PointF origin = new PointF();
            for (int depth = 0; (node.flags & ACCESSIBILITY_NODE_RELATIVE_BOUNDS) != 0 &&
                                depth <= semanticNodes.size(); ++depth) {
                SemanticNode parent = semanticNodes.get(node.parent);
                if (parent == null)
                    break;
                node = parent;
                origin.offset(node.x, node.y);
            }
            return origin;
        }

        /* Where a node is on the surface, in logical pixels: placed in its space and clipped by
           the edges its ancestors clip, through those its bounds are relative to, as
           core/accessibility_tree.hpp resolves it. */
        private RectF semanticBounds(SemanticNode node) {
            PointF space = semanticSpace(node);
            float left = Float.NEGATIVE_INFINITY, top = Float.NEGATIVE_INFINITY;
            float right = Float.POSITIVE_INFINITY, bottom = Float.POSITIVE_INFINITY;
            SemanticNode at = node;
            for (int depth = 0; (at.flags & ACCESSIBILITY_NODE_RELATIVE_BOUNDS) != 0 &&
                                depth <= semanticNodes.size(); ++depth) {
                SemanticNode parent = semanticNodes.get(at.parent);
                if (parent == null)
                    break;
                at = parent;
                PointF origin = semanticSpace(at);
                if ((at.flags & ACCESSIBILITY_NODE_CLIPS_CHILDREN_HORIZONTALLY) != 0) {
                    left = Math.max(left, origin.x + at.x);
                    right = Math.min(right, origin.x + at.x + at.width);
                }
                if ((at.flags & ACCESSIBILITY_NODE_CLIPS_CHILDREN_VERTICALLY) != 0) {
                    top = Math.max(top, origin.y + at.y);
                    bottom = Math.min(bottom, origin.y + at.y + at.height);
                }
            }
            float x = Math.max(space.x + node.x, left), y = Math.max(space.y + node.y, top);
            float width = Math.max(0, Math.min(space.x + node.x + node.width, right) - x);
            float height = Math.max(0, Math.min(space.y + node.y + node.height, bottom) - y);
            return new RectF(x, y, x + width, y + height);
        }

        private int semanticDepth(SemanticNode node) {
            int depth = 0;
            for (int parent = node.parent; parent != 0 && depth <= semanticNodes.size(); ++depth) {
                SemanticNode value = semanticNodes.get(parent);
                if (value == null)
                    break;
                parent = value.parent;
            }
            return depth;
        }

        private void addSemanticChildren(AccessibilityNodeInfo info, int parentId) {
            ArrayList<Integer> children = semanticChildren.get(parentId);
            if (children != null)
                for (int child : children)
                    info.addChild(NativeSurfaceView.this, child);
        }

        private static boolean semanticPrecedes(SemanticNode left, SemanticNode right) {
            return left.childIndex != right.childIndex ? left.childIndex < right.childIndex
                                                       : left.id < right.id;
        }

        private void attachSemanticChild(int parent, int id) {
            ArrayList<Integer> children = semanticChildren.get(parent);
            if (children == null) {
                children = new ArrayList<>();
                semanticChildren.put(parent, children);
            }
            SemanticNode node = semanticNodes.get(id);
            int low = 0;
            int high = children.size();
            while (low < high) {
                int middle = (low + high) >>> 1;
                if (semanticPrecedes(semanticNodes.get(children.get(middle)), node))
                    low = middle + 1;
                else
                    high = middle;
            }
            children.add(low, id);
        }

        private void detachSemanticChild(int parent, int id) {
            ArrayList<Integer> children = semanticChildren.get(parent);
            if (children == null)
                return;
            children.remove(Integer.valueOf(id));
            if (children.isEmpty())
                semanticChildren.remove(parent);
        }

        private final class SemanticProvider extends AccessibilityNodeProvider {
            @Override
            public AccessibilityNodeInfo createAccessibilityNodeInfo(int virtualId) {
                if (virtualId == View.NO_ID) {
                    AccessibilityNodeInfo info = AccessibilityNodeInfo.obtain(NativeSurfaceView.this);
                    onInitializeAccessibilityNodeInfo(info);
                    addSemanticChildren(info, 0);
                    return info;
                }
                SemanticNode node = semanticNodes.get(virtualId);
                if (node == null)
                    return null;
                AccessibilityNodeInfo info = AccessibilityNodeInfo.obtain();
                info.setPackageName(getContext().getPackageName());
                info.setSource(NativeSurfaceView.this, node.id);
                if (node.parent == 0)
                    info.setParent(NativeSurfaceView.this);
                else
                    info.setParent(NativeSurfaceView.this, node.parent);
                addSemanticChildren(info, node.id);
                populateNodeInfo(info, node);
                return info;
            }

            @Override
            public boolean performAction(int virtualId, int action, Bundle arguments) {
                SemanticNode node = semanticNodes.get(virtualId);
                if (node == null)
                    return false;
                int nativeAction;
                String value = "";
                int selectionStart = -1;
                int selectionEnd = -1;
                int granularity = 0;
                switch (action) {
                case AccessibilityNodeInfo.ACTION_CLICK:
                    if ((node.actions & ACCESSIBILITY_CAN_ACTIVATE) == 0)
                        return false;
                    nativeAction = ACCESSIBILITY_ACTION_ACTIVATE;
                    break;
                case AccessibilityNodeInfo.ACTION_ACCESSIBILITY_FOCUS:
                    if ((node.actions & ACCESSIBILITY_CAN_FOCUS) == 0)
                        return false;
                    accessibilityFocus = virtualId;
                    sendVirtualEvent(virtualId, AccessibilityEvent.TYPE_VIEW_ACCESSIBILITY_FOCUSED);
                    nativeAction = ACCESSIBILITY_ACTION_FOCUS;
                    break;
                case AccessibilityNodeInfo.ACTION_CLEAR_ACCESSIBILITY_FOCUS:
                    if ((node.actions & ACCESSIBILITY_CAN_FOCUS) == 0)
                        return false;
                    if (accessibilityFocus == virtualId)
                        accessibilityFocus = 0;
                    sendVirtualEvent(virtualId,
                                     AccessibilityEvent.TYPE_VIEW_ACCESSIBILITY_FOCUS_CLEARED);
                    nativeAction = ACCESSIBILITY_ACTION_CLEAR_FOCUS;
                    break;
                case AccessibilityNodeInfo.ACTION_SET_TEXT:
                    if ((node.actions & ACCESSIBILITY_CAN_SET_VALUE) == 0 || arguments == null)
                        return false;
                    CharSequence replacement = arguments.getCharSequence(
                        AccessibilityNodeInfo.ACTION_ARGUMENT_SET_TEXT_CHARSEQUENCE);
                    value = replacement == null ? "" : replacement.toString();
                    nativeAction = ACCESSIBILITY_ACTION_SET_VALUE;
                    break;
                case AccessibilityNodeInfo.ACTION_SET_SELECTION:
                    if ((node.actions & ACCESSIBILITY_CAN_SET_SELECTION) == 0 || arguments == null)
                        return false;
                    selectionStart = arguments.getInt(
                        AccessibilityNodeInfo.ACTION_ARGUMENT_SELECTION_START_INT, -1);
                    selectionEnd = arguments.getInt(
                        AccessibilityNodeInfo.ACTION_ARGUMENT_SELECTION_END_INT, -1);
                    if (selectionStart >= 0)
                        selectionStart = Character.codePointCount(node.value, 0,
                            Math.min(selectionStart, node.value.length()));
                    if (selectionEnd >= 0)
                        selectionEnd = Character.codePointCount(node.value, 0,
                            Math.min(selectionEnd, node.value.length()));
                    nativeAction = ACCESSIBILITY_ACTION_SET_SELECTION;
                    break;
                case AccessibilityNodeInfo.ACTION_SCROLL_FORWARD:
                    if ((node.actions & (ACCESSIBILITY_CAN_INCREMENT |
                                         ACCESSIBILITY_CAN_SCROLL_FORWARD)) == 0)
                        return false;
                    nativeAction = (node.role == ACCESSIBILITY_SLIDER)
                        ? ACCESSIBILITY_ACTION_INCREMENT
                        : ACCESSIBILITY_ACTION_SCROLL_FORWARD;
                    break;
                case AccessibilityNodeInfo.ACTION_SCROLL_BACKWARD:
                    if ((node.actions & (ACCESSIBILITY_CAN_DECREMENT |
                                         ACCESSIBILITY_CAN_SCROLL_BACKWARD)) == 0)
                        return false;
                    nativeAction = (node.role == ACCESSIBILITY_SLIDER)
                        ? ACCESSIBILITY_ACTION_DECREMENT
                        : ACCESSIBILITY_ACTION_SCROLL_BACKWARD;
                    break;
                case AccessibilityNodeInfo.ACTION_NEXT_AT_MOVEMENT_GRANULARITY:
                case AccessibilityNodeInfo.ACTION_PREVIOUS_AT_MOVEMENT_GRANULARITY:
                    if ((node.actions & (action ==
                            AccessibilityNodeInfo.ACTION_NEXT_AT_MOVEMENT_GRANULARITY
                                ? ACCESSIBILITY_CAN_MOVE_NEXT
                                : ACCESSIBILITY_CAN_MOVE_PREVIOUS)) == 0 || arguments == null)
                        return false;
                    granularity = nativeTextGranularity(arguments.getInt(
                        AccessibilityNodeInfo.ACTION_ARGUMENT_MOVEMENT_GRANULARITY_INT));
                    if (granularity == 0)
                        return false;
                    nativeAction = action ==
                            AccessibilityNodeInfo.ACTION_NEXT_AT_MOVEMENT_GRANULARITY
                        ? ACCESSIBILITY_ACTION_MOVE_NEXT
                        : ACCESSIBILITY_ACTION_MOVE_PREVIOUS;
                    break;
                default:
                    return false;
                }
                nativeOnAccessibilityAction(nativeHandle, virtualId, nativeAction, value,
                                            selectionStart, selectionEnd, granularity);
                return true;
            }

            @Override
            public AccessibilityNodeInfo findFocus(int focus) {
                return accessibilityFocus == 0 ? null
                                               : createAccessibilityNodeInfo(accessibilityFocus);
            }

            @Override
            public void addExtraDataToAccessibilityNodeInfo(int virtualId,
                                                             AccessibilityNodeInfo info,
                                                             String key, Bundle arguments) {
                SemanticNode node = semanticNodes.get(virtualId);
                if (node == null ||
                    !AccessibilityNodeInfo.EXTRA_DATA_TEXT_CHARACTER_LOCATION_KEY.equals(key) ||
                    arguments == null)
                    return;
                int start = arguments.getInt(
                    AccessibilityNodeInfo.EXTRA_DATA_TEXT_CHARACTER_LOCATION_ARG_START_INDEX, 0);
                int length = arguments.getInt(
                    AccessibilityNodeInfo.EXTRA_DATA_TEXT_CHARACTER_LOCATION_ARG_LENGTH, 0);
                ArrayList<RectF> locations = new ArrayList<>();
                int[] screen = new int[2];
                getLocationOnScreen(screen);
                float density = getResources().getDisplayMetrics().density;
                for (int index = 0; index < length; ++index) {
                    int utf16 = Math.max(0, Math.min(start + index, node.value.length()));
                    if (utf16 > 0 && utf16 < node.value.length() &&
                        Character.isLowSurrogate(node.value.charAt(utf16)) &&
                        Character.isHighSurrogate(node.value.charAt(utf16 - 1)))
                        --utf16;
                    int absolute = node.textStart +
                        Character.codePointCount(node.value, 0, utf16);
                    RectF location = null;
                    for (int range = 0; range < node.textRangePositions.length / 2; ++range) {
                        if (absolute < node.textRangePositions[range * 2] ||
                            absolute >= node.textRangePositions[range * 2 + 1])
                            continue;
                        int rectangle = range * 4;
                        PointF space = semanticSpace(node);
                        float left = (space.x + node.textRangeBounds[rectangle]) * density +
                                     screen[0];
                        float top = (space.y + node.textRangeBounds[rectangle + 1]) * density +
                                    screen[1];
                        location = new RectF(left, top,
                            left + node.textRangeBounds[rectangle + 2] * density,
                            top + node.textRangeBounds[rectangle + 3] * density);
                        break;
                    }
                    locations.add(location);
                }
                info.getExtras().putParcelableArrayList(key, locations);
            }
        }

        private void populateNodeInfo(AccessibilityNodeInfo info, SemanticNode node) {
            info.setClassName(accessibilityClassName(node.role));
            info.setContentDescription(node.label.isEmpty() ? null : node.label);
            info.setText(node.value.isEmpty() ? null : node.value);
            info.setEnabled((node.states & ACCESSIBILITY_DISABLED) == 0);
            info.setFocusable((node.states & ACCESSIBILITY_FOCUSABLE) != 0);
            info.setFocused((node.states & ACCESSIBILITY_FOCUSED) != 0);
            info.setSelected((node.states & ACCESSIBILITY_SELECTED) != 0);
            info.setCheckable(node.role == ACCESSIBILITY_CHECKBOX ||
                              node.role == ACCESSIBILITY_RADIO ||
                              node.role == ACCESSIBILITY_SWITCH);
            info.setChecked((node.states & ACCESSIBILITY_CHECKED) != 0);
            info.setPassword((node.states & ACCESSIBILITY_PASSWORD) != 0);
            info.setMultiLine((node.states & ACCESSIBILITY_MULTILINE) != 0);
            info.setEditable(node.role == ACCESSIBILITY_TEXT_FIELD &&
                             (node.states & ACCESSIBILITY_READ_ONLY) == 0);
            if (node.selectionStart >= node.textStart && node.selectionEnd >= node.selectionStart) {
                int localStart = codeUnitIndex(node.value, node.selectionStart - node.textStart);
                int localEnd = codeUnitIndex(node.value, node.selectionEnd - node.textStart);
                info.setTextSelection(localStart, localEnd);
            }
            info.setAccessibilityFocused(accessibilityFocus == node.id);
            if (node.role == ACCESSIBILITY_HEADING && Build.VERSION.SDK_INT >= 28)
                info.setHeading(true);
            if (Build.VERSION.SDK_INT >= 26 && node.textRangePositions.length != 0)
                info.setAvailableExtraData(Collections.singletonList(
                    AccessibilityNodeInfo.EXTRA_DATA_TEXT_CHARACTER_LOCATION_KEY));
            if (node.role == ACCESSIBILITY_SLIDER)
                info.setRangeInfo(AccessibilityNodeInfo.RangeInfo.obtain(
                    AccessibilityNodeInfo.RangeInfo.RANGE_TYPE_FLOAT, (float)node.numericMinimum,
                    (float)node.numericMaximum, (float)node.numericValue));
            addAccessibilityActions(info, node.actions);
            float density = getResources().getDisplayMetrics().density;
            RectF placed = semanticBounds(node);
            Rect parent = new Rect(Math.round(placed.left * density),
                Math.round(placed.top * density), Math.round(placed.right * density),
                Math.round(placed.bottom * density));
            info.setBoundsInParent(parent);
            int[] location = new int[2];
            getLocationOnScreen(location);
            Rect screen = new Rect(parent);
            screen.offset(location[0], location[1]);
            info.setBoundsInScreen(screen);
            info.setVisibleToUser(getVisibility() == View.VISIBLE && placed.width() > 0 &&
                                  placed.height() > 0);
        }

        private void addAccessibilityActions(AccessibilityNodeInfo info, int actions) {
            if ((actions & ACCESSIBILITY_CAN_ACTIVATE) != 0)
                info.addAction(AccessibilityNodeInfo.ACTION_CLICK);
            if ((actions & ACCESSIBILITY_CAN_FOCUS) != 0) {
                info.addAction(AccessibilityNodeInfo.ACTION_ACCESSIBILITY_FOCUS);
                info.addAction(AccessibilityNodeInfo.ACTION_CLEAR_ACCESSIBILITY_FOCUS);
            }
            if ((actions & ACCESSIBILITY_CAN_SET_VALUE) != 0)
                info.addAction(AccessibilityNodeInfo.ACTION_SET_TEXT);
            if ((actions & ACCESSIBILITY_CAN_SET_SELECTION) != 0)
                info.addAction(AccessibilityNodeInfo.ACTION_SET_SELECTION);
            if ((actions & (ACCESSIBILITY_CAN_INCREMENT | ACCESSIBILITY_CAN_SCROLL_FORWARD)) != 0)
                info.addAction(AccessibilityNodeInfo.ACTION_SCROLL_FORWARD);
            if ((actions & (ACCESSIBILITY_CAN_DECREMENT |
                            ACCESSIBILITY_CAN_SCROLL_BACKWARD)) != 0)
                info.addAction(AccessibilityNodeInfo.ACTION_SCROLL_BACKWARD);
            int granularities = 0;
            if ((actions & (ACCESSIBILITY_CAN_MOVE_NEXT | ACCESSIBILITY_CAN_MOVE_PREVIOUS)) != 0)
                granularities = AccessibilityNodeInfo.MOVEMENT_GRANULARITY_CHARACTER |
                    AccessibilityNodeInfo.MOVEMENT_GRANULARITY_WORD |
                    AccessibilityNodeInfo.MOVEMENT_GRANULARITY_LINE |
                    AccessibilityNodeInfo.MOVEMENT_GRANULARITY_PARAGRAPH |
                    AccessibilityNodeInfo.MOVEMENT_GRANULARITY_PAGE;
            info.setMovementGranularities(granularities);
            if ((actions & ACCESSIBILITY_CAN_MOVE_NEXT) != 0)
                info.addAction(AccessibilityNodeInfo.ACTION_NEXT_AT_MOVEMENT_GRANULARITY);
            if ((actions & ACCESSIBILITY_CAN_MOVE_PREVIOUS) != 0)
                info.addAction(AccessibilityNodeInfo.ACTION_PREVIOUS_AT_MOVEMENT_GRANULARITY);
        }

        private int codeUnitIndex(String text, int codePointIndex) {
            int count = text.codePointCount(0, text.length());
            return text.offsetByCodePoints(0, Math.max(0, Math.min(codePointIndex, count)));
        }

        private int nativeTextGranularity(int value) {
            switch (value) {
            case AccessibilityNodeInfo.MOVEMENT_GRANULARITY_CHARACTER:
                return ACCESSIBILITY_GRANULARITY_CHARACTER;
            case AccessibilityNodeInfo.MOVEMENT_GRANULARITY_WORD:
                return ACCESSIBILITY_GRANULARITY_WORD;
            case AccessibilityNodeInfo.MOVEMENT_GRANULARITY_LINE:
                return ACCESSIBILITY_GRANULARITY_LINE;
            case AccessibilityNodeInfo.MOVEMENT_GRANULARITY_PARAGRAPH:
                return ACCESSIBILITY_GRANULARITY_PARAGRAPH;
            case AccessibilityNodeInfo.MOVEMENT_GRANULARITY_PAGE:
                return ACCESSIBILITY_GRANULARITY_PAGE;
            default: return 0;
            }
        }

        private String accessibilityClassName(int role) {
            switch (role) {
            case ACCESSIBILITY_BUTTON: return "android.widget.Button";
            case ACCESSIBILITY_CHECKBOX: return "android.widget.CheckBox";
            case ACCESSIBILITY_RADIO: return "android.widget.RadioButton";
            case ACCESSIBILITY_TEXT:
            case ACCESSIBILITY_HEADING: return "android.widget.TextView";
            case ACCESSIBILITY_TEXT_FIELD: return "android.widget.EditText";
            case ACCESSIBILITY_IMAGE: return "android.widget.ImageView";
            case ACCESSIBILITY_LIST: return "android.widget.ListView";
            case ACCESSIBILITY_SLIDER: return "android.widget.SeekBar";
            case ACCESSIBILITY_SCROLL_AREA: return "android.widget.ScrollView";
            case ACCESSIBILITY_SWITCH: return "android.widget.Switch";
            case ACCESSIBILITY_PROGRESS_BAR: return "android.widget.ProgressBar";
            case ACCESSIBILITY_COMBO_BOX: return "android.widget.Spinner";
            case ACCESSIBILITY_GRID: return "android.widget.GridView";
            default: return "android.view.View";
            }
        }

        private void sendVirtualEvent(int id, int kind) {
            if (batchingSemanticUpdate)
                return;
            AccessibilityManager manager = (AccessibilityManager)getContext().getSystemService(
                Context.ACCESSIBILITY_SERVICE);
            if (manager == null || !manager.isEnabled())
                return;
            AccessibilityEvent event = AccessibilityEvent.obtain(kind);
            event.setPackageName(getContext().getPackageName());
            event.setSource(this, id);
            ViewParent parent = getParent();
            if (parent != null)
                parent.requestSendAccessibilityEvent(this, event);
        }

        void setSemanticNode(int id, int parent, int childIndex, int role, int states,
                             int actions, int flags, float x, float y, float width, float height,
                             String label, String value, double numericValue,
                             double numericMinimum, double numericMaximum, int textStart,
                             int documentLength, int selectionStart, int selectionEnd) {
            SemanticNode node = new SemanticNode();
            node.id = id;
            node.parent = parent;
            node.childIndex = childIndex;
            node.role = role;
            node.states = states;
            node.actions = actions;
            node.flags = flags;
            node.x = x;
            node.y = y;
            node.width = width;
            node.height = height;
            node.label = label;
            node.value = value;
            node.numericValue = numericValue;
            node.numericMinimum = numericMinimum;
            node.numericMaximum = numericMaximum;
            node.textStart = textStart;
            node.documentLength = documentLength;
            node.selectionStart = selectionStart;
            node.selectionEnd = selectionEnd;
            SemanticNode previous = semanticNodes.put(id, node);
            if (previous == null || previous.parent != parent || previous.childIndex != childIndex) {
                if (previous != null)
                    detachSemanticChild(previous.parent, id);
                attachSemanticChild(parent, id);
            }
            sendVirtualEvent(id, AccessibilityEvent.TYPE_WINDOW_CONTENT_CHANGED);
        }

        void removeSemanticNode(int id) {
            SemanticNode root = semanticNodes.get(id);
            if (root != null) {
                detachSemanticChild(root.parent, id);
                ArrayList<Integer> pending = new ArrayList<>();
                pending.add(id);
                for (int index = 0; index < pending.size(); ++index) {
                    int next = pending.get(index);
                    semanticNodes.remove(next);
                    ArrayList<Integer> children = semanticChildren.remove(next);
                    if (children != null)
                        pending.addAll(children);
                }
            }
            if (!semanticNodes.containsKey(accessibilityFocus))
                accessibilityFocus = 0;
            sendSemanticHostEvent(AccessibilityEvent.TYPE_WINDOW_CONTENT_CHANGED);
        }

        void clearSemanticNodes() {
            semanticNodes.clear();
            semanticChildren.clear();
            accessibilityFocus = 0;
            sendSemanticHostEvent(AccessibilityEvent.TYPE_WINDOW_CONTENT_CHANGED);
        }

        void setSemanticTextRanges(int id, int[] positions, float[] bounds) {
            SemanticNode node = semanticNodes.get(id);
            if (node == null)
                return;
            node.textRangePositions = positions;
            node.textRangeBounds = bounds;
            sendVirtualEvent(id, AccessibilityEvent.TYPE_WINDOW_CONTENT_CHANGED);
        }

        void setSemanticFocus(int id) {
            accessibilityFocus = id;
            if (id == 0)
                sendSemanticHostEvent(AccessibilityEvent.TYPE_VIEW_ACCESSIBILITY_FOCUS_CLEARED);
            else
                sendVirtualEvent(id, AccessibilityEvent.TYPE_VIEW_ACCESSIBILITY_FOCUSED);
        }

        private void sendSemanticHostEvent(int kind) {
            if (batchingSemanticUpdate)
                return;
            AccessibilityManager manager = (AccessibilityManager)getContext().getSystemService(
                Context.ACCESSIBILITY_SERVICE);
            if (manager != null && manager.isEnabled())
                sendAccessibilityEvent(kind);
        }

        @Override
        public boolean onTouchEvent(MotionEvent event) {
            int masked = event.getActionMasked();
            if (masked == MotionEvent.ACTION_DOWN && !hasFocus())
                requestFocus();
            int changed = event.getActionIndex();
            if (masked == MotionEvent.ACTION_MOVE || masked == MotionEvent.ACTION_CANCEL) {
                for (int index = 0; index < event.getPointerCount(); ++index)
                    emitTouch(event, index, masked);
            } else {
                emitTouch(event, changed, masked);
            }
            return true;
        }

        private void emitTouch(MotionEvent event, int index, int action) {
            int tool = event.getToolType(index);
            if (tool == MotionEvent.TOOL_TYPE_MOUSE) {
                nativeOnPointerMove(nativeHandle, logical(event.getX(index)),
                                    logical(event.getY(index)));
                return;
            }
            @TouchAction int nativeAction = action == MotionEvent.ACTION_DOWN ||
                                       action == MotionEvent.ACTION_POINTER_DOWN
                                   ? TOUCH_BEGIN
                                   : action == MotionEvent.ACTION_MOVE ? TOUCH_MOVE
                                   : action == MotionEvent.ACTION_UP ||
                                             action == MotionEvent.ACTION_POINTER_UP ? TOUCH_END
                                                                                     : TOUCH_CANCEL;
            @TouchTool int nativeTool = tool == MotionEvent.TOOL_TYPE_STYLUS
                                            ? TOUCH_TOOL_STYLUS
                                            : tool == MotionEvent.TOOL_TYPE_ERASER
                                                  ? TOUCH_TOOL_ERASER
                                                  : TOUCH_TOOL_FINGER;
            float orientation = event.getOrientation(index);
            float tilt = event.getAxisValue(MotionEvent.AXIS_TILT, index);
            nativeOnTouch(nativeHandle, event.getPointerId(index), nativeAction, nativeTool,
                          logical(event.getX(index)), logical(event.getY(index)),
                          event.getPressure(index),
                          (float)(Math.sin(orientation) * tilt),
                          (float)(Math.cos(orientation) * tilt), modifiers(event.getMetaState()));
        }

        @Override
        public boolean onGenericMotionEvent(MotionEvent event) {
            int source = event.getSource();
            if ((source & InputDevice.SOURCE_JOYSTICK) == InputDevice.SOURCE_JOYSTICK) {
                registerGamepad(event.getDevice(), event.getDeviceId());
                int[] axes = {MotionEvent.AXIS_X, MotionEvent.AXIS_Y, MotionEvent.AXIS_Z,
                              MotionEvent.AXIS_RZ, MotionEvent.AXIS_LTRIGGER,
                              MotionEvent.AXIS_RTRIGGER};
                for (int index = 0; index < axes.length; ++index)
                    nativeOnGamepadAxis(nativeHandle, event.getDeviceId(), index,
                                        event.getAxisValue(axes[index]));
                return true;
            }
            if ((source & InputDevice.SOURCE_CLASS_POINTER) != 0) {
                if (event.getActionMasked() == MotionEvent.ACTION_HOVER_ENTER ||
                    event.getActionMasked() == MotionEvent.ACTION_HOVER_EXIT)
                    nativeOnPointerEnter(nativeHandle,
                        event.getActionMasked() == MotionEvent.ACTION_HOVER_ENTER);
                nativeOnPointerMove(nativeHandle, logical(event.getX()), logical(event.getY()));
                if (event.getActionMasked() == MotionEvent.ACTION_SCROLL)
                    nativeOnPointerScroll(nativeHandle,
                        event.getAxisValue(MotionEvent.AXIS_HSCROLL),
                        event.getAxisValue(MotionEvent.AXIS_VSCROLL));
                if (event.getActionMasked() == MotionEvent.ACTION_BUTTON_PRESS ||
                    event.getActionMasked() == MotionEvent.ACTION_BUTTON_RELEASE) {
                    int actionButton = event.getActionButton();
                    if (actionButton == 0)
                        actionButton = event.getButtonState();
                    nativeOnPointerButton(nativeHandle, pointerButton(actionButton),
                        event.getActionMasked() == MotionEvent.ACTION_BUTTON_PRESS,
                        modifiers(event.getMetaState()), logical(event.getX()),
                        logical(event.getY()));
                }
                return true;
            }
            return super.onGenericMotionEvent(event);
        }

        @Override
        public boolean onKeyDown(int keyCode, KeyEvent event) {
            if (emitKey(keyCode, event,
                        event.getRepeatCount() == 0 ? INPUT_PRESS : INPUT_REPEAT))
                return true;
            return super.onKeyDown(keyCode, event);
        }

        @Override
        public boolean onKeyUp(int keyCode, KeyEvent event) {
            if (emitKey(keyCode, event, INPUT_RELEASE))
                return true;
            return super.onKeyUp(keyCode, event);
        }

        private static boolean isSystemOrMediaKey(int keyCode) {
            switch (keyCode) {
                case KeyEvent.KEYCODE_VOLUME_UP:
                case KeyEvent.KEYCODE_VOLUME_DOWN:
                case KeyEvent.KEYCODE_VOLUME_MUTE:
                case KeyEvent.KEYCODE_MUTE:
                case KeyEvent.KEYCODE_BACK:
                case KeyEvent.KEYCODE_HOME:
                case KeyEvent.KEYCODE_APP_SWITCH:
                case KeyEvent.KEYCODE_POWER:
                case KeyEvent.KEYCODE_CAMERA:
                case KeyEvent.KEYCODE_HEADSETHOOK:
                case KeyEvent.KEYCODE_MEDIA_PLAY:
                case KeyEvent.KEYCODE_MEDIA_PAUSE:
                case KeyEvent.KEYCODE_MEDIA_PLAY_PAUSE:
                case KeyEvent.KEYCODE_MEDIA_STOP:
                case KeyEvent.KEYCODE_MEDIA_NEXT:
                case KeyEvent.KEYCODE_MEDIA_PREVIOUS:
                case KeyEvent.KEYCODE_MEDIA_REWIND:
                case KeyEvent.KEYCODE_MEDIA_FAST_FORWARD:
                case KeyEvent.KEYCODE_MEDIA_CLOSE:
                case KeyEvent.KEYCODE_MEDIA_EJECT:
                case KeyEvent.KEYCODE_MEDIA_RECORD:
                    return true;
                default:
                    return false;
            }
        }

        private boolean emitKey(int keyCode, KeyEvent event, @InputAction int action) {
            boolean controller = (event.getSource() & InputDevice.SOURCE_GAMEPAD) ==
                                     InputDevice.SOURCE_GAMEPAD ||
                                 (event.getSource() & InputDevice.SOURCE_JOYSTICK) ==
                                     InputDevice.SOURCE_JOYSTICK;
            int gamepad = controller ? gamepadButton(keyCode) : -1;
            if (gamepad >= 0) {
                registerGamepad(event.getDevice(), event.getDeviceId());
                nativeOnGamepadButton(nativeHandle, event.getDeviceId(), gamepad, action != 0);
                return true;
            }
            if (isSystemOrMediaKey(keyCode))
                return false;
            int mapped = nativeKey(keyCode);
            int unicode = event.getUnicodeChar();
            boolean printable = unicode >= 0x20 && unicode != 0x7f;
            if (mapped == KEY_UNKNOWN && !printable)
                return false;
            if (mapped != KEY_UNKNOWN)
                nativeOnKey(nativeHandle, mapped, event.getScanCode(), action,
                            modifiers(event.getMetaState()));
            // Enter and Tab are keys, not text: the application inserts a newline itself where it wants one, as it does
            // for a hardware keyboard on a desktop. Sending both made Enter type a line break into a field that
            // sends on Enter.
            if (action == INPUT_PRESS && printable)
                nativeOnText(nativeHandle, unicode);
            return true;
        }

        @Override
        public boolean onCheckIsTextEditor() { return textInputActive; }

        @Override
        public InputConnection onCreateInputConnection(EditorInfo attributes) {
            if (!textInputActive)
                return null;
            attributes.inputType = androidInputType();
            attributes.imeOptions = androidImeOptions();
            attributes.initialSelStart = localCodeUnitIndex(selectionStart());
            attributes.initialSelEnd = localCodeUnitIndex(selectionEnd());
            editorConnection = new BaseInputConnection(this, true) {
                @Override
                public Editable getEditable() { return editable; }

                @Override
                public boolean commitText(CharSequence text, int cursor) {
                    int[] replacement = replacementRange();
                    boolean result = super.commitText(text, cursor);
                    emitTextEdit(TEXT_EDIT_COMMIT, text, replacement[0], replacement[1]);
                    if (!structuredTextInput)
                        text.codePoints().forEach(value -> nativeOnText(nativeHandle, value));
                    return result;
                }

                /** The keyboard's action key (Send, Go, ...) is Enter to the application. */
                @Override
                public boolean performEditorAction(int actionCode) {
                    nativeOnKey(nativeHandle, KEY_ENTER, 0, INPUT_PRESS, 0);
                    nativeOnKey(nativeHandle, KEY_ENTER, 0, INPUT_RELEASE, 0);
                    return true;
                }

                @Override
                public boolean setComposingText(CharSequence text, int cursor) {
                    int[] replacement = replacementRange();
                    boolean result = super.setComposingText(text, cursor);
                    emitTextEdit(TEXT_EDIT_COMPOSE, text, replacement[0], replacement[1]);
                    return result;
                }

                @Override
                public boolean finishComposingText() {
                    boolean result = super.finishComposingText();
                    emitTextEdit(TEXT_EDIT_FINISH_COMPOSITION, "", -1, -1);
                    return result;
                }

                @Override
                public boolean setSelection(int start, int end) {
                    boolean result = super.setSelection(start, end);
                    emitTextEdit(TEXT_EDIT_SET_SELECTION, "", -1, -1);
                    return result;
                }

                @Override
                public boolean setComposingRegion(int start, int end) {
                    boolean result = super.setComposingRegion(start, end);
                    emitTextEdit(TEXT_EDIT_SET_COMPOSITION, "", -1, -1);
                    return result;
                }

                @Override
                public boolean deleteSurroundingText(int beforeLength, int afterLength) {
                    int selectionStart = Math.max(0, Selection.getSelectionStart(editable));
                    int selectionEnd = Math.max(0, Selection.getSelectionEnd(editable));
                    int start = Math.max(0, Math.min(selectionStart, selectionEnd) -
                                            Math.max(0, beforeLength));
                    int end = Math.min(editable.length(),
                                       Math.max(selectionStart, selectionEnd) +
                                           Math.max(0, afterLength));
                    int replaceStart = codePointIndex(start);
                    int replaceEnd = codePointIndex(end);
                    if (replaceStart == replaceEnd && beforeLength > 0 && afterLength == 0) {
                        int count = Math.min(beforeLength, 64);
                        for (int i = 0; i < count; ++i) {
                            nativeOnKey(nativeHandle, KEY_BACKSPACE, 0, INPUT_PRESS, 0);
                            nativeOnKey(nativeHandle, KEY_BACKSPACE, 0, INPUT_RELEASE, 0);
                        }
                        return true;
                    }
                    if (replaceStart == replaceEnd && beforeLength == 0 && afterLength > 0) {
                        int count = Math.min(afterLength, 64);
                        for (int i = 0; i < count; ++i) {
                            nativeOnKey(nativeHandle, KEY_DELETE, 0, INPUT_PRESS, 0);
                            nativeOnKey(nativeHandle, KEY_DELETE, 0, INPUT_RELEASE, 0);
                        }
                        return true;
                    }
                    boolean result = super.deleteSurroundingText(beforeLength, afterLength);
                    emitTextEdit(TEXT_EDIT_DELETE, "", replaceStart, replaceEnd);
                    if (!structuredTextInput) {
                        if (beforeLength > 0 && afterLength == 0) {
                            int count = Math.min(beforeLength, 64);
                            for (int i = 0; i < count; ++i) {
                                nativeOnKey(nativeHandle, KEY_BACKSPACE, 0, INPUT_PRESS, 0);
                                nativeOnKey(nativeHandle, KEY_BACKSPACE, 0, INPUT_RELEASE, 0);
                            }
                        } else if (afterLength > 0 && beforeLength == 0) {
                            int count = Math.min(afterLength, 64);
                            for (int i = 0; i < count; ++i) {
                                nativeOnKey(nativeHandle, KEY_DELETE, 0, INPUT_PRESS, 0);
                                nativeOnKey(nativeHandle, KEY_DELETE, 0, INPUT_RELEASE, 0);
                            }
                        }
                    }
                    return result;
                }

                @Override
                public boolean deleteSurroundingTextInCodePoints(int beforeLength,
                                                                 int afterLength) {
                    int selectionStart = Math.max(0, Selection.getSelectionStart(editable));
                    int selectionEnd = Math.max(0, Selection.getSelectionEnd(editable));
                    int start = Character.offsetByCodePoints(
                        editable, Math.min(selectionStart, selectionEnd),
                        -Math.min(Math.max(0, beforeLength),
                                  Character.codePointCount(editable, 0,
                                      Math.min(selectionStart, selectionEnd))));
                    int trailing = Character.codePointCount(
                        editable, Math.max(selectionStart, selectionEnd), editable.length());
                    int end = Character.offsetByCodePoints(
                        editable, Math.max(selectionStart, selectionEnd),
                        Math.min(Math.max(0, afterLength), trailing));
                    int replaceStart = codePointIndex(start);
                    int replaceEnd = codePointIndex(end);
                    if (replaceStart == replaceEnd && beforeLength > 0 && afterLength == 0) {
                        int count = Math.min(beforeLength, 64);
                        for (int i = 0; i < count; ++i) {
                            nativeOnKey(nativeHandle, KEY_BACKSPACE, 0, INPUT_PRESS, 0);
                            nativeOnKey(nativeHandle, KEY_BACKSPACE, 0, INPUT_RELEASE, 0);
                        }
                        return true;
                    }
                    if (replaceStart == replaceEnd && beforeLength == 0 && afterLength > 0) {
                        int count = Math.min(afterLength, 64);
                        for (int i = 0; i < count; ++i) {
                            nativeOnKey(nativeHandle, KEY_DELETE, 0, INPUT_PRESS, 0);
                            nativeOnKey(nativeHandle, KEY_DELETE, 0, INPUT_RELEASE, 0);
                        }
                        return true;
                    }
                    boolean result = super.deleteSurroundingTextInCodePoints(beforeLength,
                                                                              afterLength);
                    emitTextEdit(TEXT_EDIT_DELETE, "", replaceStart, replaceEnd);
                    if (!structuredTextInput) {
                        if (beforeLength > 0 && afterLength == 0) {
                            int count = Math.min(beforeLength, 64);
                            for (int i = 0; i < count; ++i) {
                                nativeOnKey(nativeHandle, KEY_BACKSPACE, 0, INPUT_PRESS, 0);
                                nativeOnKey(nativeHandle, KEY_BACKSPACE, 0, INPUT_RELEASE, 0);
                            }
                        } else if (afterLength > 0 && beforeLength == 0) {
                            int count = Math.min(afterLength, 64);
                            for (int i = 0; i < count; ++i) {
                                nativeOnKey(nativeHandle, KEY_DELETE, 0, INPUT_PRESS, 0);
                                nativeOnKey(nativeHandle, KEY_DELETE, 0, INPUT_RELEASE, 0);
                            }
                        }
                    }
                    return result;
                }

                @Override
                public boolean requestCursorUpdates(int cursorUpdateMode) {
                    updateCursorAnchor();
                    return true;
                }
            };
            if (pendingCompositionStart >= 0 && pendingCompositionEnd >= 0) {
                synchronizingTextInput = true;
                editorConnection.setComposingRegion(codeUnitIndex(pendingCompositionStart),
                                                    codeUnitIndex(pendingCompositionEnd));
                synchronizingTextInput = false;
            }
            return editorConnection;
        }

        private int[] replacementRange() {
            int start = BaseInputConnection.getComposingSpanStart(editable);
            int end = BaseInputConnection.getComposingSpanEnd(editable);
            if (start < 0 || end < 0) {
                start = Math.max(0, Selection.getSelectionStart(editable));
                end = Math.max(0, Selection.getSelectionEnd(editable));
            }
            return new int[] {codePointIndex(Math.min(start, end)),
                              codePointIndex(Math.max(start, end))};
        }

        private int codePointIndex(int utf16Index) {
            return textStart + Character.codePointCount(editable, 0,
                Math.max(0, Math.min(utf16Index, editable.length())));
        }

        private int codeUnitIndex(int codePointIndex) {
            int count = Character.codePointCount(editable, 0, editable.length());
            return Character.offsetByCodePoints(editable, 0,
                Math.max(0, Math.min(codePointIndex - textStart, count)));
        }

        private int localCodeUnitIndex(int codePointIndex) { return codeUnitIndex(codePointIndex); }

        private int selectionStart() {
            int value = Selection.getSelectionStart(editable);
            return value < 0 ? textStart : codePointIndex(value);
        }

        private int selectionEnd() {
            int value = Selection.getSelectionEnd(editable);
            return value < 0 ? textStart : codePointIndex(value);
        }

        private void emitTextEdit(int action, CharSequence text, int replaceStart,
                                  int replaceEnd) {
            if (synchronizingTextInput)
                return;
            int selectionStart = Selection.getSelectionStart(editable);
            int selectionEnd = Selection.getSelectionEnd(editable);
            int compositionStart = BaseInputConnection.getComposingSpanStart(editable);
            int compositionEnd = BaseInputConnection.getComposingSpanEnd(editable);
            nativeOnTextEdit(nativeHandle, action, text.toString(), replaceStart, replaceEnd,
                codePointIndex(selectionStart), codePointIndex(selectionEnd),
                compositionStart < 0 ? -1 : codePointIndex(compositionStart),
                compositionEnd < 0 ? -1 : codePointIndex(compositionEnd));
        }

        void setTextInputState(String text, int newTextStart, int newDocumentLength,
                               int selectionStart, int selectionEnd, int compositionStart,
                               int compositionEnd, @TextInputType int inputType,
                               @TextInputFlags int inputFlags, @TextInputAction int action,
                               float newCursorX, float newCursorY, float newCursorWidth,
                               float newCursorHeight) {
            structuredTextInput = true;
            textStart = newTextStart;
            documentLength = newDocumentLength;
            // The keyboard reads inputType, flags and action when it connects; restart it when any changes.
            boolean configChanged = textInputType != inputType
                || textInputFlags != inputFlags
                || textInputAction != action;
            textInputType = inputType;
            textInputFlags = inputFlags;
            textInputAction = action;
            cursorX = newCursorX;
            cursorY = newCursorY;
            cursorWidth = newCursorWidth;
            cursorHeight = newCursorHeight;
            pendingCompositionStart = compositionStart;
            pendingCompositionEnd = compositionEnd;
            selectionRects = null;
            compositionRects = null;
            editable.replace(0, editable.length(), text);
            Selection.setSelection(editable, codeUnitIndex(selectionStart),
                                   codeUnitIndex(selectionEnd));
            BaseInputConnection.removeComposingSpans(editable);
            if (compositionStart >= 0 && compositionEnd >= 0 && editorConnection != null) {
                synchronizingTextInput = true;
                editorConnection.setComposingRegion(codeUnitIndex(compositionStart),
                                                    codeUnitIndex(compositionEnd));
                synchronizingTextInput = false;
            }
            InputMethodManager manager = (InputMethodManager)getContext().getSystemService(
                Context.INPUT_METHOD_SERVICE);
            if (manager != null)
                manager.updateSelection(this, Selection.getSelectionStart(editable),
                    Selection.getSelectionEnd(editable),
                    BaseInputConnection.getComposingSpanStart(editable),
                    BaseInputConnection.getComposingSpanEnd(editable));
            if (configChanged && manager != null) manager.restartInput(this);
            updateCursorAnchor();
        }

        void setTextInputGeometry(int newSelectionStart, int newSelectionEnd,
                                  int newCompositionStart, int newCompositionEnd,
                                  @Nullable float[] newSelectionRects,
                                  @Nullable float[] newCompositionRects) {
            if (!structuredTextInput || newSelectionStart < textStart ||
                newSelectionEnd < newSelectionStart || newSelectionEnd > documentLength ||
                (newCompositionStart < 0) != (newCompositionEnd < 0) ||
                (newCompositionStart >= 0 &&
                 (newCompositionStart < textStart || newCompositionEnd < newCompositionStart ||
                  newCompositionEnd > documentLength)) ||
                (newSelectionRects != null && (newSelectionRects.length & 3) != 0) ||
                (newCompositionRects != null && (newCompositionRects.length & 3) != 0))
                return;
            selectionRects = newSelectionRects == null ? null : newSelectionRects.clone();
            compositionRects = newCompositionRects == null ? null : newCompositionRects.clone();
            updateCursorAnchor();
        }

        private int androidInputType() {
            int type;
            switch (textInputType) {
            case TEXT_INPUT_EMAIL:
                type = InputType.TYPE_CLASS_TEXT | InputType.TYPE_TEXT_VARIATION_EMAIL_ADDRESS;
                break;
            case TEXT_INPUT_URL:
                type = InputType.TYPE_CLASS_TEXT | InputType.TYPE_TEXT_VARIATION_URI;
                break;
            case TEXT_INPUT_NUMBER:
                type = InputType.TYPE_CLASS_NUMBER | InputType.TYPE_NUMBER_FLAG_DECIMAL |
                       InputType.TYPE_NUMBER_FLAG_SIGNED;
                break;
            case TEXT_INPUT_PHONE:
                type = InputType.TYPE_CLASS_PHONE;
                break;
            case TEXT_INPUT_PASSWORD:
                type = InputType.TYPE_CLASS_TEXT | InputType.TYPE_TEXT_VARIATION_PASSWORD;
                break;
            default:
                type = InputType.TYPE_CLASS_TEXT;
                break;
            }
            if ((textInputFlags & TEXT_INPUT_MULTILINE) != 0)
                type |= InputType.TYPE_TEXT_FLAG_MULTI_LINE;
            if ((textInputFlags & TEXT_INPUT_AUTOCORRECT) != 0)
                type |= InputType.TYPE_TEXT_FLAG_AUTO_CORRECT;
            else
                type |= InputType.TYPE_TEXT_FLAG_NO_SUGGESTIONS;
            if ((textInputFlags & TEXT_INPUT_CAPITALIZE_SENTENCES) != 0)
                type |= InputType.TYPE_TEXT_FLAG_CAP_SENTENCES;
            return type;
        }

        private int androidImeOptions() {
            int options = EditorInfo.IME_FLAG_NO_EXTRACT_UI;
            switch (textInputAction) {
            case TEXT_INPUT_ACTION_DONE: return options | EditorInfo.IME_ACTION_DONE;
            case TEXT_INPUT_ACTION_GO: return options | EditorInfo.IME_ACTION_GO;
            case TEXT_INPUT_ACTION_NEXT: return options | EditorInfo.IME_ACTION_NEXT;
            case TEXT_INPUT_ACTION_SEARCH: return options | EditorInfo.IME_ACTION_SEARCH;
            case TEXT_INPUT_ACTION_SEND: return options | EditorInfo.IME_ACTION_SEND;
            case TEXT_INPUT_ACTION_NONE: return options | EditorInfo.IME_ACTION_NONE;
            default: return options | EditorInfo.IME_ACTION_UNSPECIFIED;
            }
        }

        private void updateCursorAnchor() {
            if (Build.VERSION.SDK_INT < 21)
                return;
            InputMethodManager manager = (InputMethodManager)getContext().getSystemService(
                Context.INPUT_METHOD_SERVICE);
            if (manager == null)
                return;
            float density = getResources().getDisplayMetrics().density;
            int[] screenLocation = new int[2];
            getLocationOnScreen(screenLocation);
            Matrix matrix = new Matrix();
            matrix.setTranslate(screenLocation[0], screenLocation[1]);
            CursorAnchorInfo.Builder builder = new CursorAnchorInfo.Builder()
                .setMatrix(matrix)
                .setSelectionRange(localCodeUnitIndex(selectionStart()),
                                   localCodeUnitIndex(selectionEnd()))
                .setInsertionMarkerLocation(cursorX * density, cursorY * density,
                    (cursorY + cursorHeight) * density, (cursorY + cursorHeight) * density,
                    CursorAnchorInfo.FLAG_HAS_VISIBLE_REGION);
            if (Build.VERSION.SDK_INT >= 33) {
                addVisibleLineBounds(builder, selectionRects, density);
                addVisibleLineBounds(builder, compositionRects, density);
                if (pendingCompositionStart >= 0 && pendingCompositionEnd >= pendingCompositionStart) {
                    int start = localCodeUnitIndex(pendingCompositionStart);
                    int end = localCodeUnitIndex(pendingCompositionEnd);
                    if (start >= 0 && end >= start && end <= editable.length())
                        builder.setComposingText(start, editable.subSequence(start, end));
                }
            }
            CursorAnchorInfo info = builder.build();
            manager.updateCursorAnchorInfo(this, info);
        }

        private static void addVisibleLineBounds(CursorAnchorInfo.Builder builder, float[] rects,
                                                 float density) {
            if (rects == null)
                return;
            for (int offset = 0; offset + 3 < rects.length; offset += 4) {
                float left = rects[offset] * density;
                float top = rects[offset + 1] * density;
                float right = left + rects[offset + 2] * density;
                float bottom = top + rects[offset + 3] * density;
                builder.addVisibleLineBounds(left, top, right, bottom);
            }
        }

        void setTextInputActive(boolean active) {
            textInputActive = active;
            InputMethodManager manager = (InputMethodManager)getContext().getSystemService(
                Context.INPUT_METHOD_SERVICE);
            if (active) {
                requestFocus();
                if (manager != null) {
                    manager.restartInput(this);
                    manager.showSoftInput(this, InputMethodManager.SHOW_IMPLICIT);
                }
            } else {
                structuredTextInput = false;
                selectionRects = null;
                compositionRects = null;
                if (Build.VERSION.SDK_INT >= 30) {
                    android.view.WindowInsetsController insets = getWindowInsetsController();
                    if (insets != null)
                        insets.hide(android.view.WindowInsets.Type.ime());
                }
                if (manager != null) {
                    manager.hideSoftInputFromWindow(getWindowToken(), 0);
                    manager.restartInput(this);
                }
            }
        }

        private float logical(float value) {
            return value / getResources().getDisplayMetrics().density;
        }
    }

    @SuppressLint("SetJavaScriptEnabled")
    static WebView create(ViewGroup parent, long handle, int flags, int x, int y, int width,
                          int height, @Nullable String initialUrl) {
        WebView view = new WebView(parent.getContext());
        view.setTag(io.nativekit.R.id.nativekit_handle, handle);
        view.setBackgroundColor(Color.TRANSPARENT);
        view.getSettings().setJavaScriptEnabled(true);
        view.setVisibility((flags & 2) != 0 ? View.GONE : View.VISIBLE);
        parent.addView(view);
        setBounds(view, x, y, width, height);
        parent.removeView(view);

        if (WebViewFeature.isFeatureSupported(WebViewFeature.WEB_MESSAGE_LISTENER)) {
            WebViewCompat.addWebMessageListener(
                view, "nativekitBridge", Collections.singleton("*"),
                (webView, message, sourceOrigin, isMainFrame, replyProxy) -> {
                    if (isMainFrame)
                        nativeOnMessage(handle, message.getData());
                });
        } else {
            // Older WebView providers lack origin-aware messaging; expose only event delivery and
            // marshal callbacks to the UI thread before accessing NativeKit state.
            view.addJavascriptInterface(new NativeKitMessageBridge(handle), "nativekitBridge");
        }

        if (WebViewFeature.isFeatureSupported(WebViewFeature.DOCUMENT_START_SCRIPT)) {
            WebViewCompat.addDocumentStartJavaScript(view, pageBridgeScript(),
                                                     Collections.singleton("*"));
        }

        view.setWebViewClient(new WebViewClient() {
            @Override
            public void onPageFinished(WebView webView, String url) {
                installPageBridge(webView);
                nativeOnNavigated(handle, url, webView.getTitle());
            }

            @Override
            public boolean shouldOverrideUrlLoading(WebView webView, WebResourceRequest request) {
                String url = request.getUrl().toString();
                return nativeOnNavigationRequest(handle, url);
            }

            @Override
            public void onReceivedError(WebView webView, WebResourceRequest request,
                                        WebResourceError error) {
                if (request.isForMainFrame()) {
                    nativeOnNavigationFailed(handle, navigationErrorCategory(error.getErrorCode()),
                                             error.getDescription().toString());
                }
            }

            @Override
            public boolean onRenderProcessGone(WebView webView, RenderProcessGoneDetail detail) {
                detachAfterRendererGone(webView);
                nativeOnRenderProcessGone(handle, detail.didCrash());
                return true;
            }
        });
        parent.addView(view);
        installPageBridge(view);
        if (initialUrl != null) {
            view.loadUrl(initialUrl);
        }
        return view;
    }

    private static void installPageBridge(WebView view) {
        view.evaluateJavascript(pageBridgeScript(), null);
    }

    private static String pageBridgeScript() {
        return "window.webkit=window.webkit||{};"
            + "window.webkit.messageHandlers=window.webkit.messageHandlers||{};"
            + "window.webkit.messageHandlers.nativekit={postMessage:function(v){"
            + "nativekitBridge.postMessage(JSON.stringify(v));}};";
    }

    static void destroy(WebView view) {
        ViewGroup parent = (ViewGroup)view.getParent();
        if (parent != null) {
            parent.removeView(view);
        }
        view.stopLoading();
        view.destroy();
    }

    static SurfaceView createSurface(ViewGroup parent, long handle, int flags, int x, int y,
                                     int width, int height) {
        SurfaceView view = new NativeSurfaceView(parent.getContext(), handle);
        view.setTag(io.nativekit.R.id.nativekit_handle, handle);
        if ((flags & 2) != 0) {
            view.setZOrderOnTop(true);
            view.getHolder().setFormat(PixelFormat.TRANSLUCENT);
        }
        view.setVisibility((flags & 1) != 0 ? View.GONE : View.VISIBLE);
        parent.addView(view);
        setBounds(view, x, y, width, height);
        parent.removeView(view);
        view.getHolder().addCallback(new SurfaceHolder.Callback() {
            @Override
            public void surfaceCreated(SurfaceHolder holder) {
                nativeOnSurfaceCreated(handle, holder.getSurface());
            }

            @Override
            public void surfaceChanged(SurfaceHolder holder, int format, int framebufferWidth,
                                       int framebufferHeight) {
                float density = view.getResources().getDisplayMetrics().density;
                nativeOnSurfaceChanged(handle, Math.round(framebufferWidth / density),
                                       Math.round(framebufferHeight / density), framebufferWidth,
                                       framebufferHeight);
            }

            @Override
            public void surfaceDestroyed(SurfaceHolder holder) {
                nativeOnSurfaceDestroyed(handle);
            }
        });
        parent.addView(view);
        return view;
    }

    static void destroySurface(SurfaceView view) {
        if (view instanceof NativeSurfaceView)
            ((NativeSurfaceView)view).setFrameCallbackEnabled(false);
        ViewGroup parent = (ViewGroup)view.getParent();
        if (parent != null)
            parent.removeView(view);
    }

    static void showSurface(SurfaceView view, boolean visible) {
        view.setVisibility(visible ? View.VISIBLE : View.GONE);
    }

    static void setSurfaceBounds(SurfaceView view, int x, int y, int width, int height) {
        setBounds(view, x, y, width, height);
    }

    static void setSurfaceFrameCallback(SurfaceView view, boolean enabled) {
        ((NativeSurfaceView)view).setFrameCallbackEnabled(enabled);
    }

    static void setSurfaceTextInputState(SurfaceView view, String text, int textStart,
                                         int documentLength, int selectionStart, int selectionEnd,
                                         int compositionStart, int compositionEnd, int inputType,
                                         int inputFlags, int action, float cursorX, float cursorY,
                                         float cursorWidth, float cursorHeight) {
        ((NativeSurfaceView)view).setTextInputState(text, textStart, documentLength,
            selectionStart, selectionEnd, compositionStart, compositionEnd, inputType,
            inputFlags, action, cursorX, cursorY, cursorWidth, cursorHeight);
    }

    static void setSurfaceTextInputGeometry(SurfaceView view, int selectionStart, int selectionEnd,
                                             int compositionStart, int compositionEnd,
                                             float[] selectionRects, float[] compositionRects) {
        ((NativeSurfaceView)view).setTextInputGeometry(selectionStart, selectionEnd,
            compositionStart, compositionEnd, selectionRects, compositionRects);
    }

    static void setSurfaceTextInputActive(SurfaceView view, boolean active) {
        ((NativeSurfaceView)view).setTextInputActive(active);
    }

    static void setSurfaceAccessibilityNode(SurfaceView view, int id, int parent,
                                             int childIndex, int role, int states, int actions,
                                             int flags, float x, float y, float width,
                                             float height,
                                             String label, String value, double numericValue,
                                             double numericMinimum, double numericMaximum,
                                             int textStart, int documentLength,
                                             int selectionStart, int selectionEnd) {
        ((NativeSurfaceView)view).setSemanticNode(id, parent, childIndex, role, states, actions,
            flags, x, y, width, height, label, value, numericValue, numericMinimum, numericMaximum,
            textStart, documentLength, selectionStart, selectionEnd);
    }

    static void removeSurfaceAccessibilityNode(SurfaceView view, int id) {
        ((NativeSurfaceView)view).removeSemanticNode(id);
    }

    static void clearSurfaceAccessibility(SurfaceView view) {
        ((NativeSurfaceView)view).clearSemanticNodes();
    }

    static void setSurfaceAccessibilityFocus(SurfaceView view, int id) {
        ((NativeSurfaceView)view).setSemanticFocus(id);
    }

    static void updateSurfaceAccessibility(SurfaceView view, int[] nodes, float[] bounds,
                                           String[] labels, String[] values, double[] ranges,
                                           int[] removed, int focus, boolean updateFocus) {
        NativeSurfaceView surface = (NativeSurfaceView)view;
        surface.batchingSemanticUpdate = true;
        try {
            for (int id : removed)
                surface.removeSemanticNode(id);
            for (int index = 0; index < labels.length; ++index) {
                int integers = index * 11;
                int rectangle = index * 4;
                int range = index * 3;
                surface.setSemanticNode(nodes[integers], nodes[integers + 1],
                    nodes[integers + 2], nodes[integers + 3], nodes[integers + 4],
                    nodes[integers + 5], nodes[integers + 10], bounds[rectangle],
                    bounds[rectangle + 1],
                    bounds[rectangle + 2], bounds[rectangle + 3], labels[index], values[index],
                    ranges[range], ranges[range + 1], ranges[range + 2], nodes[integers + 6],
                    nodes[integers + 7], nodes[integers + 8], nodes[integers + 9]);
            }
            if (updateFocus)
                surface.setSemanticFocus(focus);
        } finally {
            surface.batchingSemanticUpdate = false;
        }
        surface.sendSemanticHostEvent(AccessibilityEvent.TYPE_WINDOW_CONTENT_CHANGED);
    }

    static void setSurfaceAccessibilityTextRanges(SurfaceView view, int id, int[] positions,
                                                   float[] bounds) {
        ((NativeSurfaceView)view).setSemanticTextRanges(id, positions, bounds);
    }

    private static void detachAfterRendererGone(WebView view) {
        ViewGroup parent = (ViewGroup)view.getParent();
        if (parent != null) {
            parent.removeView(view);
        }
        // Android forbids calling any method on the WebView, including destroy(), after this
        // callback. The native side invalidates the handle and ignores delayed callbacks.
    }

    static void show(WebView view, boolean visible) {
        view.setVisibility(visible ? View.VISIBLE : View.GONE);
    }

    static void setBounds(View view, int x, int y, int width, int height) {
        float density = view.getResources().getDisplayMetrics().density;
        view.setX(Math.round(x * density));
        view.setY(Math.round(y * density));
        ViewGroup.LayoutParams layout = view.getLayoutParams();
        if (layout == null)
            layout = new ViewGroup.LayoutParams(0, 0);
        layout.width = Math.round(width * density);
        layout.height = Math.round(height * density);
        view.setLayoutParams(layout);
    }

    static void navigate(WebView view, String url, boolean bypassPolicy) { view.loadUrl(url); }

    static void setHtml(WebView view, String html, @Nullable String baseUrl) {
        view.loadDataWithBaseURL(baseUrl, html, "text/html", "UTF-8", null);
    }

    static boolean canGoBack(WebView view) { return view.canGoBack(); }

    static boolean canGoForward(WebView view) { return view.canGoForward(); }

    static void goBack(WebView view) { view.goBack(); }

    static void goForward(WebView view) { view.goForward(); }

    static void reload(WebView view) { view.reload(); }

    static void stop(WebView view) { view.stopLoading(); }

    static void evaluate(WebView view, long request, String script) {
        view.evaluateJavascript(
            script, result -> nativeOnEvaluation(viewHandle(view), request, result, null));
    }

    static void setLifecycle(ViewGroup parent, int state) {
        for (int i = 0; i < parent.getChildCount(); ++i) {
            View child = parent.getChildAt(i);
            if (child instanceof WebView) {
                if (state == NK_MOBILE_LIFECYCLE_ACTIVE) {
                    ((WebView)child).onResume();
                } else {
                    ((WebView)child).onPause();
                }
            }
        }
        for (Map.Entry<Long, ViewGroup> entry : observedHosts.entrySet()) {
            if (entry.getValue() != parent)
                continue;
            OrientationEventListener listener = orientationListeners.get(entry.getKey());
            if (listener == null)
                continue;
            if (state == NK_MOBILE_LIFECYCLE_BACKGROUND)
                listener.disable();
            else
                listener.enable();
        }
    }

    static boolean dispatchIntent(ViewGroup parent, long host, Intent intent) {
        String action = intent.getAction();
        boolean view = Intent.ACTION_VIEW.equals(action);
        boolean share = Intent.ACTION_SEND.equals(action) || Intent.ACTION_SEND_MULTIPLE.equals(action);
        if (!view && !share)
            return false;
        ArrayList<Uri> uris = new ArrayList<>();
        if (view && intent.getData() != null)
            addUniqueUri(uris, intent.getData());
        ClipData clips = intent.getClipData();
        if (clips != null) {
            for (int index = 0; index < clips.getItemCount(); ++index)
                addUniqueUri(uris, clips.getItemAt(index).getUri());
        }
        if (share) {
            if (Intent.ACTION_SEND_MULTIPLE.equals(action)) {
                ArrayList<Uri> streams = intent.getParcelableArrayListExtra(Intent.EXTRA_STREAM);
                if (streams != null)
                    for (Uri uri : streams)
                        addUniqueUri(uris, uri);
            } else {
                addUniqueUri(uris, intent.getParcelableExtra(Intent.EXTRA_STREAM));
            }
        }
        if (view && uris.isEmpty())
            return false;
        String[] values = new String[uris.size()];
        String[] mimeTypes = new String[uris.size()];
        String[] displayNames = new String[uris.size()];
        int[] resourceFlags = new int[uris.size()];
        int grants = intent.getFlags();
        int flags = (grants & Intent.FLAG_GRANT_READ_URI_PERMISSION) != 0 ? 1 : 0;
        if ((grants & Intent.FLAG_GRANT_WRITE_URI_PERMISSION) != 0)
            flags |= 2;
        for (int index = 0; index < uris.size(); ++index) {
            values[index] = uris.get(index).toString();
            mimeTypes[index] = resourceMimeType(parent.getContext(), uris.get(index),
                                                intent.getType());
            displayNames[index] = resourceDisplayName(parent.getContext(), uris.get(index));
            resourceFlags[index] = flags;
        }
        CharSequence text = share ? intent.getCharSequenceExtra(Intent.EXTRA_TEXT) : null;
        CharSequence subject = share ? intent.getCharSequenceExtra(Intent.EXTRA_SUBJECT) : null;
        nativeOnIncomingIntent(host, view ? 1 : 2, text == null ? null : text.toString(),
                               subject == null ? null : subject.toString(), values, mimeTypes,
                               displayNames, resourceFlags);
        return true;
    }

    static void setDropEnabled(ViewGroup parent, long host, boolean enabled) {
        if (!enabled) {
            parent.setOnDragListener(null);
            releaseDropPermissions(host);
            return;
        }
        parent.setOnDragListener((view, event) -> {
            if (event.getAction() == DragEvent.ACTION_DRAG_STARTED)
                return event.getClipDescription() != null;
            if (event.getAction() != DragEvent.ACTION_DROP)
                return true;
            ClipData clips = event.getClipData();
            if (clips == null)
                return false;
            Activity activity = activity(parent.getContext());
            if (activity != null && Build.VERSION.SDK_INT >= 24) {
                DragAndDropPermissions permissions = activity.requestDragAndDropPermissions(event);
                if (permissions != null)
                    dropPermissions.computeIfAbsent(host, ignored -> new ArrayList<>())
                        .add(permissions);
            }
            ArrayList<Uri> uris = new ArrayList<>();
            StringBuilder text = new StringBuilder();
            for (int index = 0; index < clips.getItemCount(); ++index) {
                ClipData.Item item = clips.getItemAt(index);
                addUniqueUri(uris, item.getUri());
                if (item.getText() != null) {
                    if (text.length() != 0)
                        text.append('\n');
                    text.append(item.getText());
                }
            }
            if (uris.isEmpty() && text.length() == 0)
                return false;
            String[] values = new String[uris.size()];
            String[] mimeTypes = new String[uris.size()];
            String[] displayNames = new String[uris.size()];
            int[] flags = new int[uris.size()];
            String fallbackMime = clips.getDescription().getMimeTypeCount() == 1
                ? clips.getDescription().getMimeType(0)
                : null;
            for (int index = 0; index < uris.size(); ++index) {
                Uri uri = uris.get(index);
                values[index] = uri.toString();
                mimeTypes[index] = resourceMimeType(parent.getContext(), uri, fallbackMime);
                displayNames[index] = resourceDisplayName(parent.getContext(), uri);
                flags[index] = 1;
            }
            float density = parent.getResources().getDisplayMetrics().density;
            nativeOnResourceDrop(host, event.getX() / density, event.getY() / density,
                                 text.length() == 0 ? null : text.toString(), values, mimeTypes,
                                 displayNames, flags);
            return true;
        });
    }

    private static void releaseDropPermissions(long host) {
        ArrayList<DragAndDropPermissions> permissions = dropPermissions.remove(host);
        if (permissions != null && Build.VERSION.SDK_INT >= 24)
            for (DragAndDropPermissions permission : permissions)
                permission.release();
    }

    @Nullable
    private static Activity activity(Context context) {
        while (context instanceof ContextWrapper) {
            if (context instanceof Activity)
                return (Activity)context;
            Context next = ((ContextWrapper)context).getBaseContext();
            if (next == context)
                break;
            context = next;
        }
        return context instanceof Activity ? (Activity)context : null;
    }

    private static void addUniqueUri(ArrayList<Uri> uris, @Nullable Uri uri) {
        if (uri != null && !uris.contains(uri))
            uris.add(uri);
    }

    @Nullable
    static String resourceMimeType(Context context, Uri uri, @Nullable String fallback) {
        try {
            String value = context.getContentResolver().getType(uri);
            return value == null || value.isEmpty() ? fallback : value;
        } catch (RuntimeException ignored) {
            return fallback;
        }
    }

    @Nullable
    static String resourceDisplayName(Context context, Uri uri) {
        try (Cursor cursor = context.getContentResolver().query(
                 uri, new String[] {OpenableColumns.DISPLAY_NAME}, null, null, null)) {
            if (cursor != null && cursor.moveToFirst()) {
                int column = cursor.getColumnIndex(OpenableColumns.DISPLAY_NAME);
                if (column >= 0 && !cursor.isNull(column)) {
                    String value = cursor.getString(column);
                    if (value != null && !value.isEmpty())
                        return value;
                }
            }
        } catch (RuntimeException ignored) {
            // Providers are allowed to omit metadata or reject metadata queries.
        }
        String fallback = uri.getLastPathSegment();
        return fallback == null || fallback.isEmpty() ? null : fallback;
    }

    static int openUrl(ViewGroup parent, String url) {
        Uri uri = Uri.parse(url);
        if (uri.getScheme() == null || uri.getScheme().isEmpty())
            return -2;
        Intent intent = new Intent(Intent.ACTION_VIEW, uri);
        if (intent.resolveActivity(parent.getContext().getPackageManager()) == null)
            return -4;
        try {
            parent.getContext().startActivity(intent);
            return 0;
        } catch (RuntimeException error) {
            return -1;
        }
    }

    static int openResource(ViewGroup parent, String uriValue, @Nullable String mimeType) {
        Uri uri = Uri.parse(uriValue);
        if (uri.getScheme() == null || uri.getScheme().isEmpty() ||
            "file".equalsIgnoreCase(uri.getScheme()))
            return -2;
        Intent intent = new Intent(Intent.ACTION_VIEW);
        intent.setDataAndType(uri, mimeType);
        intent.addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION);
        if (intent.resolveActivity(parent.getContext().getPackageManager()) == null)
            return -4;
        try {
            parent.getContext().startActivity(intent);
            return 0;
        } catch (RuntimeException error) {
            return -1;
        }
    }

    static int openResourceFd(ViewGroup parent, String uriValue, int flags) {
        Uri uri = Uri.parse(uriValue);
        if (uri.getScheme() == null || uri.getScheme().isEmpty())
            return -1;
        boolean read = (flags & 1) != 0;
        boolean write = (flags & 2) != 0;
        boolean truncate = (flags & 8) != 0;
        String mode = read && write ? (truncate ? "rwt" : "rw")
                                   : write ? (truncate ? "wt" : "rw")
                                           : "r";
        try {
            ParcelFileDescriptor descriptor = parent.getContext().getContentResolver()
                                                  .openFileDescriptor(uri, mode);
            return descriptor == null ? -1 : descriptor.detachFd();
        } catch (RuntimeException | java.io.FileNotFoundException error) {
            return -1;
        }
    }

    static int persistedResourceAccess(ViewGroup parent, String uriValue) {
        Uri uri = Uri.parse(uriValue);
        if (uri.getScheme() == null || !"content".equalsIgnoreCase(uri.getScheme()))
            return -2;
        try {
            for (UriPermission permission :
                 parent.getContext().getContentResolver().getPersistedUriPermissions()) {
                if (!uri.equals(permission.getUri()))
                    continue;
                int flags = permission.isReadPermission() ? 1 : 0;
                if (permission.isWritePermission())
                    flags |= 2;
                return flags == 0 ? 0 : flags | 4;
            }
            return 0;
        } catch (RuntimeException error) {
            return -1;
        }
    }

    static int setPersistedResourceAccess(ViewGroup parent, String uriValue, int desired) {
        int current = persistedResourceAccess(parent, uriValue);
        if (current < 0)
            return current;
        Uri uri = Uri.parse(uriValue);
        int currentAccess = current & 3;
        try {
            int acquire = desired & ~currentAccess;
            if (acquire != 0)
                parent.getContext().getContentResolver().takePersistableUriPermission(
                    uri, androidGrantFlags(acquire));
            current = persistedResourceAccess(parent, uriValue);
            if (current < 0)
                return current;
            int release = (current & 3) & ~desired;
            if (release != 0)
                parent.getContext().getContentResolver().releasePersistableUriPermission(
                    uri, androidGrantFlags(release));
            return persistedResourceAccess(parent, uriValue);
        } catch (SecurityException error) {
            return -4;
        } catch (RuntimeException error) {
            return -1;
        }
    }

    private static int androidGrantFlags(int access) {
        int flags = (access & 1) != 0 ? Intent.FLAG_GRANT_READ_URI_PERMISSION : 0;
        if ((access & 2) != 0)
            flags |= Intent.FLAG_GRANT_WRITE_URI_PERMISSION;
        return flags;
    }

    static int share(ViewGroup parent, @Nullable String title, @Nullable String text,
                     String[] uriValues, String[] mimeTypes, String[] displayNames) {
        ArrayList<Uri> uris = new ArrayList<>();
        for (String value : uriValues) {
            Uri uri = Uri.parse(value);
            if (uri.getScheme() == null || uri.getScheme().isEmpty() ||
                "file".equalsIgnoreCase(uri.getScheme()))
                return -2;
            uris.add(uri);
        }
        Intent intent = new Intent(uris.size() > 1 ? Intent.ACTION_SEND_MULTIPLE
                                                   : Intent.ACTION_SEND);
        if (text != null)
            intent.putExtra(Intent.EXTRA_TEXT, text);
        String type = commonMimeType(mimeTypes);
        intent.setType(type);
        if (uris.size() == 1)
            intent.putExtra(Intent.EXTRA_STREAM, uris.get(0));
        else if (!uris.isEmpty())
            intent.putParcelableArrayListExtra(Intent.EXTRA_STREAM, uris);
        if (!uris.isEmpty()) {
            ClipData clip = new ClipData(displayNames.length == 0 ? "NativeKit"
                                                                  : displayNames[0],
                                             new String[] {type},
                                             new ClipData.Item(uris.get(0)));
            for (int index = 1; index < uris.size(); ++index)
                clip.addItem(new ClipData.Item(uris.get(index)));
            intent.setClipData(clip);
            intent.addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION);
        }
        try {
            parent.getContext().startActivity(Intent.createChooser(intent, title));
            return 0;
        } catch (RuntimeException error) {
            return -1;
        }
    }

    private static String commonMimeType(String[] mimeTypes) {
        String result = null;
        for (String value : mimeTypes) {
            if (value == null || value.isEmpty())
                return "*/*";
            if (result == null)
                result = value;
            else if (!result.equals(value))
                return "*/*";
        }
        return result == null ? "text/plain" : result;
    }

    static boolean setClipboardText(ViewGroup parent, String text) {
        ClipboardManager clipboard = (ClipboardManager)parent.getContext().getSystemService(
            Context.CLIPBOARD_SERVICE);
        if (clipboard == null)
            return false;
        clipboard.setPrimaryClip(ClipData.newPlainText("NativeKit", text));
        return true;
    }

    static boolean setClipboardResources(ViewGroup parent, String[] uriValues, String[] mimeTypes,
                                         String[] displayNames) {
        ClipboardManager clipboard = (ClipboardManager)parent.getContext().getSystemService(
            Context.CLIPBOARD_SERVICE);
        if (clipboard == null || uriValues.length == 0)
            return false;
        Uri first = Uri.parse(uriValues[0]);
        if (first.getScheme() == null || "file".equalsIgnoreCase(first.getScheme()))
            return false;
        ArrayList<String> clipTypes = new ArrayList<>();
        clipTypes.add("text/uri-list");
        for (String mimeType : mimeTypes) {
            if (mimeType != null && !mimeType.isEmpty() && !clipTypes.contains(mimeType))
                clipTypes.add(mimeType);
        }
        ClipData clip = new ClipData(displayNames.length == 0 ? "NativeKit" : displayNames[0],
                                     clipTypes.toArray(new String[0]), new ClipData.Item(first));
        for (int index = 1; index < uriValues.length; ++index) {
            Uri uri = Uri.parse(uriValues[index]);
            if (uri.getScheme() == null || "file".equalsIgnoreCase(uri.getScheme()))
                return false;
            clip.addItem(new ClipData.Item(uri));
        }
        clipboard.setPrimaryClip(clip);
        return true;
    }

    @Nullable
    static String[] clipboardResources(ViewGroup parent) {
        ClipboardManager clipboard = (ClipboardManager)parent.getContext().getSystemService(
            Context.CLIPBOARD_SERVICE);
        if (clipboard == null || !clipboard.hasPrimaryClip())
            return null;
        ClipData clip = clipboard.getPrimaryClip();
        if (clip == null)
            return null;
        String fallbackMimeType = null;
        for (int index = 0; index < clip.getDescription().getMimeTypeCount(); ++index) {
            String candidate = clip.getDescription().getMimeType(index);
            if (!"text/uri-list".equals(candidate)) {
                fallbackMimeType = candidate;
                break;
            }
        }
        ArrayList<String> resources = new ArrayList<>();
        for (int index = 0; index < clip.getItemCount(); ++index) {
            Uri uri = clip.getItemAt(index).getUri();
            if (uri != null) {
                resources.add(uri.toString());
                resources.add(resourceMimeType(parent.getContext(), uri, fallbackMimeType));
                resources.add(resourceDisplayName(parent.getContext(), uri));
            }
        }
        return resources.toArray(new String[0]);
    }

    @Nullable
    static String clipboardText(ViewGroup parent) {
        ClipboardManager clipboard = (ClipboardManager)parent.getContext().getSystemService(
            Context.CLIPBOARD_SERVICE);
        if (clipboard == null || !clipboard.hasPrimaryClip())
            return null;
        ClipData clip = clipboard.getPrimaryClip();
        if (clip == null || clip.getItemCount() == 0)
            return null;
        CharSequence text = clip.getItemAt(0).coerceToText(parent.getContext());
        return text == null ? null : text.toString();
    }

    static boolean startFileDialog(ViewGroup parent, long request, int mode, int flags,
                                   @Nullable String title, @Nullable String suggestedName,
                                   @Nullable String[] patterns) {
        Context context = parent.getContext();
        Intent intent = new Intent(context, NativeKitDialogActivity.class);
        intent.putExtra(NativeKitDialogActivity.EXTRA_REQUEST, request);
        intent.putExtra(NativeKitDialogActivity.EXTRA_MODE, mode);
        intent.putExtra(NativeKitDialogActivity.EXTRA_FLAGS, flags);
        intent.putExtra(NativeKitDialogActivity.EXTRA_TITLE, title);
        intent.putExtra(NativeKitDialogActivity.EXTRA_SUGGESTED_NAME, suggestedName);
        intent.putExtra(NativeKitDialogActivity.EXTRA_PATTERNS, patterns);
        try {
            context.startActivity(intent);
            return true;
        } catch (RuntimeException error) {
            return false;
        }
    }

    static void cancelFileDialog(long request) {
        if (!NativeKitDialogActivity.cancel(request))
            cancelledDialogs.add(request);
    }

    static boolean takeDialogCancellation(long request) {
        return cancelledDialogs.remove(request);
    }

    static boolean showNotification(ViewGroup parent, long request, int flags, String title,
                                    String body, int timeoutMs) {
        Intent intent = new Intent(parent.getContext(), NativeKitNotificationActivity.class);
        intent.putExtra(NativeKitNotificationActivity.EXTRA_REQUEST, request);
        intent.putExtra(NativeKitNotificationActivity.EXTRA_FLAGS, flags);
        intent.putExtra(NativeKitNotificationActivity.EXTRA_TITLE, title);
        intent.putExtra(NativeKitNotificationActivity.EXTRA_BODY, body);
        intent.putExtra(NativeKitNotificationActivity.EXTRA_TIMEOUT, timeoutMs);
        try {
            parent.getContext().startActivity(intent);
            return true;
        } catch (RuntimeException error) {
            return false;
        }
    }

    static void closeNotification(ViewGroup parent, long request) {
        NativeKitNotificationActivity.cancel(parent.getContext(), request);
    }

    @Nullable
    static String systemDirectory(ViewGroup parent, int kind) {
        Context context = parent.getContext();
        switch (kind) {
            case NK_DIRECTORY_HOME:
            case NK_DIRECTORY_CONFIG:
            case NK_DIRECTORY_DATA:
                return context.getFilesDir().getAbsolutePath();
            case NK_DIRECTORY_DOCUMENTS:
                return externalDirectory(context, Environment.DIRECTORY_DOCUMENTS);
            case NK_DIRECTORY_DOWNLOADS:
                return externalDirectory(context, Environment.DIRECTORY_DOWNLOADS);
            case NK_DIRECTORY_CACHE:
            case NK_DIRECTORY_TEMP:
                return context.getCacheDir().getAbsolutePath();
            case NK_DIRECTORY_APPLICATION: {
                String sourcePath = context.getApplicationInfo().sourceDir;
                if (sourcePath == null)
                    return null;
                java.io.File source = new java.io.File(sourcePath);
                java.io.File installDirectory = source.getParentFile();
                return installDirectory == null ? null : installDirectory.getAbsolutePath();
            }
            case NK_DIRECTORY_APPLICATION_STORAGE:
                return context.getFilesDir().getAbsolutePath();
            case NK_DIRECTORY_FONTS: {
                java.io.File fonts = new java.io.File(Environment.getRootDirectory(), "fonts");
                return fonts.isDirectory() ? fonts.getAbsolutePath() : null;
            }
            default:
                return null;
        }
    }

    private static String externalDirectory(Context context, String kind) {
        java.io.File directory = context.getExternalFilesDir(kind);
        return directory == null ? context.getFilesDir().getAbsolutePath()
                                 : directory.getAbsolutePath();
    }

    static String systemLocale(ViewGroup parent) {
        Configuration configuration = parent.getResources().getConfiguration();
        Locale locale = Build.VERSION.SDK_INT >= 24 && !configuration.getLocales().isEmpty()
            ? configuration.getLocales().get(0)
            : configuration.locale;
        return locale.toLanguageTag();
    }

    @Nullable
    static String systemString(ViewGroup parent, int kind) {
        switch (kind) {
            case NK_SYSTEM_STRING_PLATFORM_VERSION:
                return Build.VERSION.RELEASE;
            case NK_SYSTEM_STRING_DEVICE_VENDOR:
                return Build.MANUFACTURER;
            case NK_SYSTEM_STRING_DEVICE_MODEL:
                return Build.MODEL;
            default:
                return null;
        }
    }

    static int systemOrientation(ViewGroup parent) {
        int device = NK_ORIENTATION_UNKNOWN;
        int display = NK_ORIENTATION_UNKNOWN;
        Configuration configuration = parent.getResources().getConfiguration();
        if (configuration.orientation == Configuration.ORIENTATION_PORTRAIT)
            display = NK_ORIENTATION_PORTRAIT;
        else if (configuration.orientation == Configuration.ORIENTATION_LANDSCAPE)
            display = NK_ORIENTATION_LANDSCAPE_RIGHT;
        Display displayObject = parent.getDisplay();
        if (displayObject != null) {
            switch (displayObject.getRotation()) {
                case Surface.ROTATION_90:
                    display = NK_ORIENTATION_LANDSCAPE_LEFT;
                    break;
                case Surface.ROTATION_180:
                    display = NK_ORIENTATION_PORTRAIT_UPSIDE_DOWN;
                    break;
                case Surface.ROTATION_270:
                    display = NK_ORIENTATION_LANDSCAPE_RIGHT;
                    break;
                default:
                    break;
            }
        }
        return device | (display << 8);
    }

    static boolean setKeepAwake(ViewGroup parent, boolean enabled) {
        Activity hostActivity = activity(parent.getContext());
        if (hostActivity == null || hostActivity.getWindow() == null)
            return false;
        if (enabled)
            hostActivity.getWindow().addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
        else
            hostActivity.getWindow().clearFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
        return true;
    }

    static int systemAppearance(ViewGroup parent) {
        int night = parent.getResources().getConfiguration().uiMode &
            Configuration.UI_MODE_NIGHT_MASK;
        int scheme = night == Configuration.UI_MODE_NIGHT_YES ? 2
                     : night == Configuration.UI_MODE_NIGHT_NO ? 1
                                                               : 0;
        boolean highContrast = Settings.Secure.getInt(parent.getContext().getContentResolver(),
                                                      "high_text_contrast_enabled", 0) != 0;
        return scheme | (highContrast ? 0x100 : 0);
    }

    static void observeHost(ViewGroup parent, long handle) {
        observedHosts.put(handle, parent);
        ensureSensors(parent.getContext());
        observeInputDevices(parent.getContext());
        View.OnLayoutChangeListener listener = (view, left, top, right, bottom, oldLeft, oldTop,
                                                oldRight, oldBottom) -> {
            emitGeometry(parent, handle);
            emitDisplayOrientation(parent, handle);
        };
        parent.setTag(io.nativekit.R.id.nativekit_layout_listener, listener);
        parent.addOnLayoutChangeListener(listener);
        ViewCompat.setOnApplyWindowInsetsListener(parent, (view, insets) -> {
            emitGeometry(parent, handle, insets);
            emitDisplayOrientation(parent, handle);
            return insets;
        });
        OrientationEventListener orientationListener = new OrientationEventListener(parent.getContext()) {
            private int lastDevice = NK_ORIENTATION_UNKNOWN;
            private int lastDisplay = NK_ORIENTATION_UNKNOWN;

            @Override
            public void onOrientationChanged(int orientation) {
                int device = deviceOrientation(orientation);
                int display = (systemOrientation(parent) >> 8) & 0xff;
                if (device == lastDevice && display == lastDisplay)
                    return;
                lastDevice = device;
                lastDisplay = display;
                nativeOnOrientation(handle, device, display);
            }
        };
        if (orientationListener.canDetectOrientation()) {
            orientationListeners.put(handle, orientationListener);
            orientationListener.enable();
        }
        parent.post(() -> emitGeometry(parent, handle));
    }

    static void unobserveHost(long handle) {
        ViewGroup parent = observedHosts.remove(handle);
        if (parent == null)
            return;
        Object value = parent.getTag(io.nativekit.R.id.nativekit_layout_listener);
        if (value instanceof View.OnLayoutChangeListener)
            parent.removeOnLayoutChangeListener((View.OnLayoutChangeListener)value);
        ViewCompat.setOnApplyWindowInsetsListener(parent, null);
        OrientationEventListener orientationListener = orientationListeners.remove(handle);
        if (orientationListener != null)
            orientationListener.disable();
        setDropEnabled(parent, handle, false);
        if (observedHosts.isEmpty() && inputManager != null && inputDeviceListener != null) {
            for (int deviceId : InputDevice.getDeviceIds())
                if (gamepadDevice(InputDevice.getDevice(deviceId)))
                    nativeOnGamepadDisconnected(deviceId);
            inputManager.unregisterInputDeviceListener(inputDeviceListener);
            inputManager = null;
            inputDeviceListener = null;
        }
    }

    private static boolean gamepadDevice(InputDevice device) {
        if (device == null)
            return false;
        int sources = device.getSources();
        return (sources & InputDevice.SOURCE_GAMEPAD) == InputDevice.SOURCE_GAMEPAD ||
               (sources & InputDevice.SOURCE_JOYSTICK) == InputDevice.SOURCE_JOYSTICK;
    }

    private static void registerGamepad(@Nullable InputDevice device, int fallbackId) {
        if (device == null) {
            nativeOnGamepadConnected(fallbackId, "Android game controller",
                                     "android-controller-" + fallbackId);
        } else if (gamepadDevice(device)) {
            nativeOnGamepadConnected(device.getId(), device.getName(), device.getDescriptor());
        }
    }

    private static void observeInputDevices(Context context) {
        if (inputManager != null)
            return;
        inputManager = (InputManager)context.getSystemService(Context.INPUT_SERVICE);
        if (inputManager == null)
            return;
        inputDeviceListener = new InputManager.InputDeviceListener() {
            @Override
            public void onInputDeviceAdded(int deviceId) {
                registerGamepad(InputDevice.getDevice(deviceId), deviceId);
            }

            @Override
            public void onInputDeviceChanged(int deviceId) {
                registerGamepad(InputDevice.getDevice(deviceId), deviceId);
            }

            @Override
            public void onInputDeviceRemoved(int deviceId) {
                nativeOnGamepadDisconnected(deviceId);
            }
        };
        inputManager.registerInputDeviceListener(inputDeviceListener, null);
        for (int deviceId : InputDevice.getDeviceIds())
            registerGamepad(InputDevice.getDevice(deviceId), deviceId);
    }

    private static void emitGeometry(ViewGroup parent, long handle) {
        emitGeometry(parent, handle, ViewCompat.getRootWindowInsets(parent));
    }

    private static void emitGeometry(ViewGroup parent, long handle,
                                     @Nullable WindowInsetsCompat windowInsets) {
        float density = parent.getResources().getDisplayMetrics().density;
        Insets bars = windowInsets == null
            ? Insets.NONE
            : windowInsets.getInsets(WindowInsetsCompat.Type.systemBars());
        Insets keyboard = windowInsets == null
            ? Insets.NONE
            : windowInsets.getInsets(WindowInsetsCompat.Type.ime());
        nativeOnGeometry(handle, Math.round(parent.getWidth() / density),
                         Math.round(parent.getHeight() / density), density,
                         Math.round(bars.left / density), Math.round(bars.top / density),
                         Math.round(bars.right / density), Math.round(bars.bottom / density),
                         Math.round(keyboard.bottom / density));
    }

    private static int deviceOrientation(int degrees) {
        if (degrees == OrientationEventListener.ORIENTATION_UNKNOWN)
            return NK_ORIENTATION_UNKNOWN;
        if (degrees < NK_ORIENTATION_ANGLE_QUARTER || degrees >= NK_ORIENTATION_ANGLE_FULL)
            return NK_ORIENTATION_PORTRAIT;
        if (degrees < NK_ORIENTATION_ANGLE_HALF)
            return NK_ORIENTATION_LANDSCAPE_LEFT;
        if (degrees < NK_ORIENTATION_ANGLE_THREE_QUARTERS)
            return NK_ORIENTATION_PORTRAIT_UPSIDE_DOWN;
        return NK_ORIENTATION_LANDSCAPE_RIGHT;
    }

    private static void emitDisplayOrientation(ViewGroup parent, long handle) {
        int display = (systemOrientation(parent) >> 8) & 0xff;
        nativeOnOrientation(handle, NK_ORIENTATION_UNKNOWN, display);
    }

    private static long viewHandle(WebView view) {
        Object value = view.getTag(io.nativekit.R.id.nativekit_handle);
        return value instanceof Long ? (Long)value : 0;
    }

    private static @Modifiers int modifiers(int meta) {
        int result = 0;
        if ((meta & KeyEvent.META_SHIFT_ON) != 0) result |= MOD_SHIFT;
        if ((meta & KeyEvent.META_CTRL_ON) != 0) result |= MOD_CONTROL;
        if ((meta & KeyEvent.META_ALT_ON) != 0) result |= MOD_ALT;
        if ((meta & KeyEvent.META_META_ON) != 0) result |= MOD_SUPER;
        if ((meta & KeyEvent.META_CAPS_LOCK_ON) != 0) result |= MOD_CAPS_LOCK;
        if ((meta & KeyEvent.META_NUM_LOCK_ON) != 0) result |= MOD_NUM_LOCK;
        return result;
    }

    private static @PointerButton int pointerButton(int button) {
        if (button == MotionEvent.BUTTON_SECONDARY) return POINTER_BUTTON_RIGHT;
        if (button == MotionEvent.BUTTON_TERTIARY) return POINTER_BUTTON_MIDDLE;
        if (button == MotionEvent.BUTTON_BACK) return POINTER_BUTTON_4;
        if (button == MotionEvent.BUTTON_FORWARD) return POINTER_BUTTON_5;
        return POINTER_BUTTON_LEFT;
    }

    private static int nativeKey(int key) {
        if (key >= KeyEvent.KEYCODE_A && key <= KeyEvent.KEYCODE_Z)
            return KEY_A + key - KeyEvent.KEYCODE_A;
        if (key >= KeyEvent.KEYCODE_0 && key <= KeyEvent.KEYCODE_9)
            return KEY_0 + key - KeyEvent.KEYCODE_0;
        if (key >= KeyEvent.KEYCODE_F1 && key <= KeyEvent.KEYCODE_F12)
            return KEY_F1 + key - KeyEvent.KEYCODE_F1;
        switch (key) {
            case KeyEvent.KEYCODE_SPACE: return KEY_SPACE;
            case KeyEvent.KEYCODE_APOSTROPHE: return KEY_APOSTROPHE;
            case KeyEvent.KEYCODE_COMMA: return KEY_COMMA;
            case KeyEvent.KEYCODE_MINUS: return KEY_MINUS;
            case KeyEvent.KEYCODE_PERIOD: return KEY_PERIOD;
            case KeyEvent.KEYCODE_SLASH: return KEY_SLASH;
            case KeyEvent.KEYCODE_SEMICOLON: return KEY_SEMICOLON;
            case KeyEvent.KEYCODE_EQUALS: return KEY_EQUAL;
            case KeyEvent.KEYCODE_LEFT_BRACKET: return KEY_LEFT_BRACKET;
            case KeyEvent.KEYCODE_BACKSLASH: return KEY_BACKSLASH;
            case KeyEvent.KEYCODE_RIGHT_BRACKET: return KEY_RIGHT_BRACKET;
            case KeyEvent.KEYCODE_GRAVE: return KEY_GRAVE_ACCENT;
            case KeyEvent.KEYCODE_ESCAPE: return KEY_ESCAPE;
            case KeyEvent.KEYCODE_ENTER: return KEY_ENTER;
            case KeyEvent.KEYCODE_TAB: return KEY_TAB;
            case KeyEvent.KEYCODE_DEL: return KEY_BACKSPACE;
            case KeyEvent.KEYCODE_INSERT: return KEY_INSERT;
            case KeyEvent.KEYCODE_FORWARD_DEL: return KEY_DELETE;
            case KeyEvent.KEYCODE_DPAD_RIGHT: return KEY_RIGHT;
            case KeyEvent.KEYCODE_DPAD_LEFT: return KEY_LEFT;
            case KeyEvent.KEYCODE_DPAD_DOWN: return KEY_DOWN;
            case KeyEvent.KEYCODE_DPAD_UP: return KEY_UP;
            case KeyEvent.KEYCODE_PAGE_UP: return KEY_PAGE_UP;
            case KeyEvent.KEYCODE_PAGE_DOWN: return KEY_PAGE_DOWN;
            case KeyEvent.KEYCODE_MOVE_HOME: return KEY_HOME;
            case KeyEvent.KEYCODE_MOVE_END: return KEY_END;
            case KeyEvent.KEYCODE_CAPS_LOCK: return KEY_CAPS_LOCK;
            case KeyEvent.KEYCODE_SCROLL_LOCK: return KEY_SCROLL_LOCK;
            case KeyEvent.KEYCODE_NUM_LOCK: return KEY_NUM_LOCK;
            case KeyEvent.KEYCODE_SYSRQ: return KEY_PRINT_SCREEN;
            case KeyEvent.KEYCODE_BREAK: return KEY_PAUSE;
            case KeyEvent.KEYCODE_SHIFT_LEFT: return KEY_LEFT_SHIFT;
            case KeyEvent.KEYCODE_CTRL_LEFT: return KEY_LEFT_CONTROL;
            case KeyEvent.KEYCODE_ALT_LEFT: return KEY_LEFT_ALT;
            case KeyEvent.KEYCODE_META_LEFT: return KEY_LEFT_SUPER;
            case KeyEvent.KEYCODE_SHIFT_RIGHT: return KEY_RIGHT_SHIFT;
            case KeyEvent.KEYCODE_CTRL_RIGHT: return KEY_RIGHT_CONTROL;
            case KeyEvent.KEYCODE_ALT_RIGHT: return KEY_RIGHT_ALT;
            case KeyEvent.KEYCODE_META_RIGHT: return KEY_RIGHT_SUPER;
            case KeyEvent.KEYCODE_MENU: return KEY_MENU;
            default: return KEY_UNKNOWN;
        }
    }

    private static int gamepadButton(int key) {
        switch (key) {
            case KeyEvent.KEYCODE_BUTTON_A: return GAMEPAD_BUTTON_A;
            case KeyEvent.KEYCODE_BUTTON_B: return GAMEPAD_BUTTON_B;
            case KeyEvent.KEYCODE_BUTTON_X: return GAMEPAD_BUTTON_X;
            case KeyEvent.KEYCODE_BUTTON_Y: return GAMEPAD_BUTTON_Y;
            case KeyEvent.KEYCODE_BUTTON_L1: return GAMEPAD_BUTTON_LEFT_BUMPER;
            case KeyEvent.KEYCODE_BUTTON_R1: return GAMEPAD_BUTTON_RIGHT_BUMPER;
            case KeyEvent.KEYCODE_BUTTON_SELECT: return GAMEPAD_BUTTON_BACK;
            case KeyEvent.KEYCODE_BUTTON_START: return GAMEPAD_BUTTON_START;
            case KeyEvent.KEYCODE_BUTTON_MODE: return GAMEPAD_BUTTON_GUIDE;
            case KeyEvent.KEYCODE_BUTTON_THUMBL: return GAMEPAD_BUTTON_LEFT_THUMB;
            case KeyEvent.KEYCODE_BUTTON_THUMBR: return GAMEPAD_BUTTON_RIGHT_THUMB;
            case KeyEvent.KEYCODE_DPAD_UP: return GAMEPAD_BUTTON_DPAD_UP;
            case KeyEvent.KEYCODE_DPAD_RIGHT: return GAMEPAD_BUTTON_DPAD_RIGHT;
            case KeyEvent.KEYCODE_DPAD_DOWN: return GAMEPAD_BUTTON_DPAD_DOWN;
            case KeyEvent.KEYCODE_DPAD_LEFT: return GAMEPAD_BUTTON_DPAD_LEFT;
            default: return -1;
        }
    }

    static int navigationErrorCategory(int errorCode) {
        switch (errorCode) {
            case WebViewClient.ERROR_UNSUPPORTED_AUTH_SCHEME:
            case WebViewClient.ERROR_AUTHENTICATION:
            case WebViewClient.ERROR_PROXY_AUTHENTICATION:
                return NK_NAVIGATION_ERROR_AUTH;
            case WebViewClient.ERROR_HOST_LOOKUP:
            case WebViewClient.ERROR_CONNECT:
            case WebViewClient.ERROR_IO:
            case WebViewClient.ERROR_TIMEOUT:
                return NK_NAVIGATION_ERROR_CONNECTION;
            case WebViewClient.ERROR_FILE_NOT_FOUND:
                return NK_NAVIGATION_ERROR_NOT_FOUND;
            case WebViewClient.ERROR_FAILED_SSL_HANDSHAKE:
            case WebViewClient.ERROR_UNSAFE_RESOURCE:
                return NK_NAVIGATION_ERROR_SECURITY;
            case WebViewClient.ERROR_UNSUPPORTED_SCHEME:
            case WebViewClient.ERROR_REDIRECT_LOOP:
            case WebViewClient.ERROR_BAD_URL:
            case WebViewClient.ERROR_FILE:
            case WebViewClient.ERROR_TOO_MANY_REQUESTS:
                return NK_NAVIGATION_ERROR_REQUEST;
            case WebViewClient.ERROR_UNKNOWN:
            default:
                return NK_NAVIGATION_ERROR_OTHER;
        }
    }

    static native void nativeOnMessage(long handle, @Nullable String json);
    private static native void nativeOnNavigated(long handle, @Nullable String url,
                                                 @Nullable String title);
    private static native void nativeOnEvaluation(long handle, long request,
                                                  @Nullable String result, @Nullable String error);
    private static native boolean nativeOnNavigationRequest(long handle, String url);
    private static native void nativeOnNavigationFailed(long handle, int category, String message);
    private static native void nativeOnRenderProcessGone(long handle, boolean crashed);
    private static native void nativeOnSurfaceCreated(long handle, Surface surface);
    private static native void nativeOnSurfaceChanged(long handle, int width, int height,
                                                      int framebufferWidth,
                                                      int framebufferHeight);
    private static native void nativeOnSurfaceDestroyed(long handle);
    private static native void nativeOnSurfaceFrame(long handle);
    private static native void nativeOnTouch(long handle, int pointerId, int action, int tool,
                                             float x, float y, float pressure, float tiltX,
                                             float tiltY, int modifiers);
    private static native void nativeOnPointerMove(long handle, float x, float y);
    private static native void nativeOnPointerEnter(long handle, boolean entered);
    private static native void nativeOnPointerButton(long handle, int button, boolean pressed,
                                                     int modifiers, float x, float y);
    private static native void nativeOnPointerScroll(long handle, float x, float y);
    private static native void nativeOnKey(long handle, int key, int scanCode, int action,
                                          int modifiers);
    private static native void nativeOnText(long handle, int codepoint);
    private static native void nativeOnTextEdit(long handle, int action, String text,
                                                int replaceStart, int replaceEnd,
                                                int selectionStart, int selectionEnd,
                                                int compositionStart, int compositionEnd);
    private static native void nativeOnAccessibilityAction(long handle, int node, int action,
                                                           String value, int selectionStart,
                                                           int selectionEnd, int granularity);
    private static native void nativeOnGamepadAxis(long handle, int device, int axis, float value);
    private static native void nativeOnGamepadButton(long handle, int device, int button,
                                                     boolean pressed);
    private static native void nativeOnGamepadConnected(int device, String name,
                                                        String descriptor);
    private static native void nativeOnGamepadDisconnected(int device);
    private static native void nativeOnSensor(long sensor, int type, float x, float y, float z,
                                               float w, int accuracy);
    private static native void nativeOnGeometry(long handle, int width, int height, float scale,
                                                int insetLeft, int insetTop, int insetRight,
                                                int insetBottom, int keyboardBottom);
    private static native void nativeOnOrientation(long handle, int device, int display);
    static native void nativeOnFileDialog(long request, boolean accepted,
                                          @Nullable String[] uris, @Nullable String[] mimeTypes,
                                          @Nullable String[] displayNames,
                                          @Nullable int[] resourceFlags);
    static native void nativeOnIncomingIntent(long host, int kind, @Nullable String text,
                                              @Nullable String subject, String[] uris,
                                              String[] mimeTypes, String[] displayNames,
                                              int[] resourceFlags);
    private static native void nativeOnResourceDrop(long host, float x, float y,
                                                    @Nullable String text, String[] uris,
                                                    String[] mimeTypes, String[] displayNames,
                                                    int[] resourceFlags);
    static native void nativeOnNotificationDelivered(long request);
    static native void nativeOnNotificationFailed(long request, String message);
    static native void nativeOnNotificationActivated(long request);
    static native void nativeOnNotificationDismissed(long request);
}
