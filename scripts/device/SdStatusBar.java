import android.content.Intent;
import android.content.res.ColorStateList;
import android.graphics.Bitmap;
import android.graphics.Canvas;
import android.graphics.Paint;
import android.graphics.Path;
import android.graphics.PorterDuff;
import android.graphics.RectF;
import android.graphics.Typeface;
import android.graphics.drawable.BitmapDrawable;
import android.graphics.drawable.ColorDrawable;
import android.graphics.drawable.Drawable;
import android.graphics.drawable.DrawableContainer;
import android.graphics.drawable.DrawableWrapper;
import android.graphics.drawable.GradientDrawable;
import android.graphics.drawable.LayerDrawable;
import android.graphics.drawable.ShapeDrawable;
import android.os.BatteryManager;
import android.os.Handler;
import android.os.Looper;
import android.os.SystemClock;
import android.view.SurfaceView;
import android.view.TextureView;
import android.view.View;
import android.view.ViewGroup;
import android.view.Window;
import android.widget.ImageView;
import java.lang.ref.WeakReference;
import java.lang.reflect.Field;
import java.util.Calendar;
import java.util.Locale;
import java.util.TimeZone;
import java.util.concurrent.atomic.AtomicLong;
import org.json.JSONArray;
import org.json.JSONObject;
import org.saildroid.host.HostApi;

/**
 * Lightweight Android 9-compatible status bar renderer for Sailfish OS.
 * Renders only on state/minute changes into a compact ARGB8888 Bitmap and pushes
 * it to the host Wayland overlay subsurface (zero per-frame GPU/CPU work, zero
 * Android View hierarchy mutation, and no UI-thread D-Bus calls).
 */
final class SdStatusBar {
    private static final long MINUTE_MS = 60_000L;
    private static final long CLOCK_SLACK_MS = 50L;
    private static final long INITIAL_TELEMETRY_DELAY_MS = 150L;
    private static final long TELEMETRY_INTERVAL_MS = 30_000L;
    private static final long RESUME_MIN_REFRESH_MS = 5_000L;

    private static final int FG_DARK = 0xD9000000;
    private static final int FG_DARK_DIM = 0x4D000000;
    private static final int FG_LIGHT = 0xF5FFFFFF;
    private static final int FG_LIGHT_DIM = 0x59FFFFFF;
    private static final int LOW_BATTERY_DARK = 0xFFD32F2F;
    private static final int LOW_BATTERY_LIGHT = 0xFFFF5252;
    private static final int CHARGE_DARK = 0xFF2E7D32;
    private static final int CHARGE_LIGHT = 0xFF66BB6A;
    private static final int LOW_BATTERY_THRESHOLD = 15;
    private static final int WIFI_LEVEL_FULL = 3;
    private static final int CELL_LEVEL_MAX = 4;

    private static final int RINGER_MODE_SILENT = 0;

    // WCAG 2.1 linearized-sRGB luminance thresholds with hysteresis:
    // keep saturated mid-tone brand bars (e.g. ~0.18-0.39) honoring the app's
    // declared SYSTEM_UI_FLAG_LIGHT_STATUS_BAR flag, while forcing dark icons
    // on clearly light bars and white icons on clearly dark bars.
    static final double LUM_TO_DARK_DEFAULT = 0.48;
    static final double LUM_TO_DARK_KEEP = 0.40;
    static final double LUM_TO_LIGHT_DEFAULT = 0.12;
    static final double LUM_TO_LIGHT_KEEP = 0.18;
    private static final double MIXED_LUM_SPREAD = 0.35;
    private static final int SHADOW_ON_DARK = 0x66000000;
    private static final int SHADOW_ON_LIGHT = 0x4DFFFFFF;
    private static final int SAMPLE_COLS = 8;
    private static final int SAMPLE_MAX_VIEWS = 256;
    private static final int SAMPLE_MAX_DEPTH = 32;
    private static final int DRAWABLE_MAX_DEPTH = 8;

    private static volatile boolean decorFieldsResolved;
    private static volatile Field decorWindowField;
    private static volatile Field decorStatusStateField;
    private static volatile Field colorStateViewField;
    private static volatile Field colorStateVisibleField;
    private static volatile Field colorStateColorField;

    static final class StripSample {
        final boolean known;
        final int avgRgb;
        final boolean mixed;
        StripSample(boolean known, int avgRgb, boolean mixed) {
            this.known = known;
            this.avgRgb = avgRgb;
            this.mixed = mixed;
        }
    }

    static final class Snapshot {
        int batteryLevel = -1;
        boolean charging;
        boolean wifiConnected;
        int wifiBars = WIFI_LEVEL_FULL;
        boolean vpnConnected;
        boolean btPowered;
        boolean btConnected;
        boolean silent;
        boolean cellAvailable;
        boolean cellOnline;
        boolean simPresent;
        boolean cellRegistered;
        int cellBars;
        String cellTech = "";

        boolean sameAs(Snapshot o) {
            if (o == null) return false;
            return batteryLevel == o.batteryLevel
                    && charging == o.charging
                    && wifiConnected == o.wifiConnected
                    && wifiBars == o.wifiBars
                    && vpnConnected == o.vpnConnected
                    && btPowered == o.btPowered
                    && btConnected == o.btConnected
                    && silent == o.silent
                    && cellAvailable == o.cellAvailable
                    && cellOnline == o.cellOnline
                    && simPresent == o.simPresent
                    && cellRegistered == o.cellRegistered
                    && cellBars == o.cellBars
                    && cellTech.equals(o.cellTech);
        }
    }

    private static Handler mainHandler;
    private static final AtomicLong updateSeq = new AtomicLong();
    private static boolean wantedVisible;
    private static int reqWidth;
    private static int reqHeight;
    private static boolean reqLightIcons;
    private static int reqBgColor;
    private static boolean reqSoftShadow;

    private static boolean hasRendered;
    private static int lastWidth;
    private static int lastHeight;
    private static boolean lastLightIcons;
    private static int lastBgColor;
    private static boolean lastSoftShadow;
    private static long lastMinute = Long.MIN_VALUE;
    private static int lastTzOffset = Integer.MIN_VALUE;
    private static String lastClockText = "";
    private static Snapshot current = new Snapshot();
    private static Snapshot lastRendered;

    private static Bitmap bitmap;
    private static Canvas canvas;
    private static int[] pixels;
    private static Paint textPaint;
    private static Paint pctPaint;
    private static Paint techPaint;
    private static Paint shapePaint;
    private static Paint strokePaint;
    private static RectF tempRect;
    private static Path tempPath;
    private static boolean paintsReady;

    private static void ensurePaints() {
        if (paintsReady) return;
        paintsReady = true;
        Typeface medium = Typeface.create("sans-serif-medium", Typeface.NORMAL);
        textPaint = new Paint(Paint.ANTI_ALIAS_FLAG | Paint.SUBPIXEL_TEXT_FLAG);
        textPaint.setTypeface(medium);
        textPaint.setTextAlign(Paint.Align.LEFT);
        pctPaint = new Paint(Paint.ANTI_ALIAS_FLAG | Paint.SUBPIXEL_TEXT_FLAG);
        pctPaint.setTypeface(medium);
        pctPaint.setTextAlign(Paint.Align.RIGHT);
        techPaint = new Paint(Paint.ANTI_ALIAS_FLAG | Paint.SUBPIXEL_TEXT_FLAG);
        techPaint.setTypeface(medium);
        techPaint.setTextAlign(Paint.Align.RIGHT);
        shapePaint = new Paint(Paint.ANTI_ALIAS_FLAG);
        shapePaint.setStyle(Paint.Style.FILL);
        strokePaint = new Paint(Paint.ANTI_ALIAS_FLAG);
        strokePaint.setStyle(Paint.Style.STROKE);
        strokePaint.setStrokeCap(Paint.Cap.ROUND);
        strokePaint.setStrokeJoin(Paint.Join.ROUND);
        tempRect = new RectF();
        tempPath = new Path();
    }

    private static final Object workerLock = new Object();
    private static Thread workerThread;
    private static boolean workerRequested;
    private static long lastTelemetryUptimeMs;
    private static boolean telemetryFetchedOnce;

    private static final Runnable clockRunnable = new Runnable() {
        @Override public void run() {
            if (!wantedVisible) return;
            renderAndCommitIfChanged();
            scheduleNextClockTick();
        }
    };

    private static final Runnable telemetryRunnable = new Runnable() {
        @Override public void run() {
            if (!wantedVisible) return;
            requestTelemetryAsync();
            scheduleNextTelemetry(TELEMETRY_INTERVAL_MS);
        }
    };

    private SdStatusBar() {}

    private static Handler main() {
        Handler h = mainHandler;
        if (h == null) {
            Looper looper = Looper.getMainLooper();
            if (looper != null) {
                h = new Handler(looper);
                mainHandler = h;
            }
        }
        return h;
    }

    static double relativeLuminance(int argb) {
        double r = linearizeChannel((argb >>> 16) & 0xFF);
        double g = linearizeChannel((argb >>> 8) & 0xFF);
        double b = linearizeChannel(argb & 0xFF);
        return 0.2126 * r + 0.7152 * g + 0.0722 * b;
    }

    private static double linearizeChannel(int c) {
        double v = c / 255.0;
        return (v <= 0.03928) ? (v / 12.92) : Math.pow((v + 0.055) / 1.055, 2.4);
    }

    static int compositeOver(int fgArgb, int bgArgb) {
        int fa = (fgArgb >>> 24) & 0xFF;
        if (fa >= 255) return fgArgb;
        if (fa <= 0) return bgArgb;
        int ba = (bgArgb >>> 24) & 0xFF;
        if (ba <= 0) return fgArgb;
        float a = fa / 255.0f;
        float b = ba / 255.0f;
        float outA = a + b * (1.0f - a);
        if (outA <= 0.0f) return 0;
        int r = clampByte(Math.round((((fgArgb >>> 16) & 0xFF) * a + ((bgArgb >>> 16) & 0xFF) * b * (1.0f - a)) / outA));
        int g = clampByte(Math.round((((fgArgb >>> 8) & 0xFF) * a + ((bgArgb >>> 8) & 0xFF) * b * (1.0f - a)) / outA));
        int bl = clampByte(Math.round(((fgArgb & 0xFF) * a + (bgArgb & 0xFF) * b * (1.0f - a)) / outA));
        int oa = clampByte(Math.round(outA * 255.0f));
        return (oa << 24) | (r << 16) | (g << 8) | bl;
    }

    static int compositeDim(int rgb, float dimAmount) {
        float d = Math.max(0.0f, Math.min(1.0f, dimAmount));
        if (d <= 0.0f) return rgb | 0xFF000000;
        int da = clampByte(Math.round(d * 255.0f));
        return compositeOver(da << 24, rgb | 0xFF000000);
    }

    private static int clampByte(int v) {
        return v < 0 ? 0 : (v > 255 ? 255 : v);
    }

    /**
     * Resolve whether to draw dark glyphs (lightIcons=true, matching Android's
     * SYSTEM_UI_FLAG_LIGHT_STATUS_BAR) given declared flag and optional sampled bg.
     */
    static boolean resolveDarkIcons(boolean declaredDarkIcons, boolean hasSampledBg,
                                    int effectiveBgRgb, boolean prevDarkIcons) {
        if (!hasSampledBg) return declaredDarkIcons;
        double lum = relativeLuminance(effectiveBgRgb);
        double toDark = prevDarkIcons ? LUM_TO_DARK_KEEP : LUM_TO_DARK_DEFAULT;
        double toLight = prevDarkIcons ? LUM_TO_LIGHT_DEFAULT : LUM_TO_LIGHT_KEEP;
        if (lum >= toDark) return true;
        if (lum <= toLight) return false;
        return declaredDarkIcons;
    }

    private static void resolveDecorFields(Class<?> decorClass) {
        if (decorFieldsResolved || decorClass == null) return;
        decorFieldsResolved = true;
        try {
            Class<?> c = decorClass;
            while (c != null && !"com.android.internal.policy.DecorView".equals(c.getName())) {
                c = c.getSuperclass();
            }
            if (c == null) return;
            Field wf = c.getDeclaredField("mWindow");
            wf.setAccessible(true);
            decorWindowField = wf;
            Field sf = c.getDeclaredField("mStatusColorViewState");
            sf.setAccessible(true);
            decorStatusStateField = sf;
            Class<?> stCls = sf.getType();
            Field vf = stCls.getDeclaredField("view");
            vf.setAccessible(true);
            colorStateViewField = vf;
            Field visf = stCls.getDeclaredField("visible");
            visf.setAccessible(true);
            colorStateVisibleField = visf;
            Field cf = stCls.getDeclaredField("color");
            cf.setAccessible(true);
            colorStateColorField = cf;
        } catch (Throwable ignored) {}
    }

    private static int readDecorStatusBarColor(View root, View[] outStatusView) {
        if (root == null) return 0;
        resolveDecorFields(root.getClass());
        try {
            if (decorStatusStateField != null
                    && "com.android.internal.policy.DecorView".equals(root.getClass().getName())) {
                Object st = decorStatusStateField.get(root);
                if (st != null) {
                    Object sv = colorStateViewField != null ? colorStateViewField.get(st) : null;
                    if (outStatusView != null && sv instanceof View) outStatusView[0] = (View) sv;
                    boolean vis = colorStateVisibleField != null && Boolean.TRUE.equals(colorStateVisibleField.get(st));
                    if (vis && colorStateColorField != null) {
                        return colorStateColorField.getInt(st);
                    }
                }
            }
            if (decorWindowField != null
                    && "com.android.internal.policy.DecorView".equals(root.getClass().getName())) {
                Object win = decorWindowField.get(root);
                if (win instanceof Window) {
                    return ((Window) win).getStatusBarColor();
                }
            }
        } catch (Throwable ignored) {}
        return 0;
    }

    private static final class StripAccum {
        final int[] col = new int[SAMPLE_COLS];
        final boolean[] unknown = new boolean[SAMPLE_COLS];
        final int barW, barH;
        final float sampleY;
        final View statusView;
        boolean visitedStatusView;
        int visited;
        StripAccum(int barW, int barH, View statusView) {
            this.barW = barW;
            this.barH = barH;
            this.sampleY = Math.max(0.5f, barH * 0.5f);
            this.statusView = statusView;
        }
        void paint(int idx, int argb, float alphaScale) {
            int a = clampByte(Math.round(((argb >>> 24) & 0xFF) * alphaScale));
            if (a <= 0) return;
            int scaled = (a << 24) | (argb & 0x00FFFFFF);
            col[idx] = compositeOver(scaled, col[idx]);
            if (a >= 235) unknown[idx] = false;
        }
    }

    static StripSample sampleTopStrip(View root, int barW, int barH, float dimAbove) {
        if (root == null || barW <= 0 || barH <= 0) return new StripSample(false, 0, true);
        View[] statusViewRef = new View[1];
        int statusColor = readDecorStatusBarColor(root, statusViewRef);
        View statusView = statusViewRef[0];
        if (statusView != null && statusView.getVisibility() == View.VISIBLE
                && statusView.getHeight() > 0 && statusView.getAlpha() >= 0.92f
                && (statusColor >>> 24) >= 235) {
            int eff = compositeDim(statusColor, dimAbove);
            return new StripSample(true, eff, false);
        }
        StripAccum acc = new StripAccum(barW, barH, statusView);
        try {
            walkStrip(root, 0f, 0f, 1.0f, 0, acc);
        } catch (Throwable ignored) {}
        if (!acc.visitedStatusView && (statusColor >>> 24) > 0) {
            for (int i = 0; i < SAMPLE_COLS; i++) acc.paint(i, statusColor, 1.0f);
        }
        if (dimAbove > 0.0f) {
            int da = clampByte(Math.round(Math.min(1.0f, dimAbove) * 255.0f));
            for (int i = 0; i < SAMPLE_COLS; i++) {
                if ((acc.col[i] >>> 24) > 0) acc.paint(i, da << 24, 1.0f);
            }
        }
        // Evaluate left (clock: 0,1,2) and right (icons: 5,6,7) glyph zones.
        int[] glyphCols = {0, 1, 2, 5, 6, 7};
        int unknownCount = 0;
        int knownCount = 0;
        double sumR = 0, sumG = 0, sumB = 0;
        double minLum = 1.0, maxLum = 0.0;
        for (int idx : glyphCols) {
            if (acc.unknown[idx]) {
                unknownCount++;
                continue;
            }
            int c = acc.col[idx];
            if (((c >>> 24) & 0xFF) < 128) continue;
            int opaque = compositeOver(c, 0xFF000000);
            knownCount++;
            sumR += (opaque >>> 16) & 0xFF;
            sumG += (opaque >>> 8) & 0xFF;
            sumB += opaque & 0xFF;
            double lum = relativeLuminance(opaque);
            if (lum < minLum) minLum = lum;
            if (lum > maxLum) maxLum = lum;
        }
        if (unknownCount >= 3 || knownCount < 3) {
            return new StripSample(false, 0, true);
        }
        int avgRgb = 0xFF000000
                | (clampByte((int) Math.round(sumR / knownCount)) << 16)
                | (clampByte((int) Math.round(sumG / knownCount)) << 8)
                | clampByte((int) Math.round(sumB / knownCount));
        boolean mixed = (maxLum - minLum) >= MIXED_LUM_SPREAD;
        return new StripSample(true, avgRgb, mixed);
    }

    private static void walkStrip(View v, float parentX, float parentY, float parentAlpha,
                                  int depth, StripAccum acc) {
        if (v == null || depth > SAMPLE_MAX_DEPTH || acc.visited >= SAMPLE_MAX_VIEWS) return;
        if (v.getVisibility() != View.VISIBLE) return;
        float alpha = parentAlpha * v.getAlpha();
        if (alpha <= 0.01f) return;
        float left = parentX + (depth == 0 ? 0f : v.getLeft()) + v.getTranslationX();
        float top = parentY + (depth == 0 ? 0f : v.getTop()) + v.getTranslationY();
        int vw = v.getWidth();
        int vh = v.getHeight();
        if (vw <= 0 || vh <= 0) return;
        float right = left + vw;
        float bottom = top + vh;
        if (top >= acc.barH || bottom <= 0f || right <= 0f || left >= acc.barW) return;
        acc.visited++;
        if (v == acc.statusView) acc.visitedStatusView = true;

        boolean coversY = acc.sampleY >= top && acc.sampleY < bottom;
        boolean skipTiny = vw < acc.barH && vh < acc.barH;
        if (coversY && !skipTiny) {
            Drawable bg = v.getBackground();
            if (bg != null) {
                sampleDrawableInto(bg, v.getDrawableState(), left, top, vw, vh, alpha, 0, acc);
            }
            if (v instanceof ImageView && vw >= acc.barW / 4) {
                Drawable fg = ((ImageView) v).getDrawable();
                if (fg != null) {
                    sampleDrawableInto(fg, v.getDrawableState(), left, top, vw, vh, alpha, 0, acc);
                }
            }
            if (v instanceof SurfaceView || v instanceof TextureView || isWebViewLike(v)) {
                markUnknown(left, right, acc);
            }
        }
        if (v instanceof ViewGroup) {
            ViewGroup vg = (ViewGroup) v;
            float cx = left - v.getScrollX();
            float cy = top - v.getScrollY();
            int count = vg.getChildCount();
            for (int i = 0; i < count; i++) {
                walkStrip(vg.getChildAt(i), cx, cy, alpha, depth + 1, acc);
                if (acc.visited >= SAMPLE_MAX_VIEWS) return;
            }
        }
    }

    private static boolean isWebViewLike(View v) {
        String name = v.getClass().getName();
        return name.contains("WebView");
    }

    private static void markUnknown(float left, float right, StripAccum acc) {
        for (int i = 0; i < SAMPLE_COLS; i++) {
            float sx = (i + 0.5f) * acc.barW / SAMPLE_COLS;
            if (sx >= left && sx < right) acc.unknown[i] = true;
        }
    }

    private static void sampleDrawableInto(Drawable d, int[] state, float left, float top,
                                           int vw, int vh, float alpha, int depth, StripAccum acc) {
        if (d == null || depth > DRAWABLE_MAX_DEPTH) return;
        float dAlpha = alpha * (d.getAlpha() / 255.0f);
        if (dAlpha <= 0.01f) return;
        if (d instanceof DrawableWrapper) {
            Drawable inner = ((DrawableWrapper) d).getDrawable();
            if (inner != null && inner != d) {
                sampleDrawableInto(inner, state, left, top, vw, vh, dAlpha, depth + 1, acc);
            }
            return;
        }
        if (d instanceof DrawableContainer) {
            Drawable cur = ((DrawableContainer) d).getCurrent();
            if (cur != null && cur != d) {
                sampleDrawableInto(cur, state, left, top, vw, vh, dAlpha, depth + 1, acc);
            }
            return;
        }
        if (d instanceof LayerDrawable) {
            LayerDrawable ld = (LayerDrawable) d;
            int n = ld.getNumberOfLayers();
            for (int i = 0; i < n; i++) {
                if (ld.getId(i) == android.R.id.mask) continue;
                sampleDrawableInto(ld.getDrawable(i), state, left, top, vw, vh, dAlpha, depth + 1, acc);
            }
            return;
        }
        if (d instanceof ColorDrawable) {
            int color = ((ColorDrawable) d).getColor();
            paintSolid(color, left, rightOf(left, vw), dAlpha, acc);
            return;
        }
        if (d instanceof GradientDrawable) {
            GradientDrawable gd = (GradientDrawable) d;
            int[] colors = gd.getColors();
            if (colors != null && colors.length > 0) {
                GradientDrawable.Orientation ori = gd.getOrientation();
                if (ori == GradientDrawable.Orientation.LEFT_RIGHT || ori == GradientDrawable.Orientation.RIGHT_LEFT) {
                    boolean rev = ori == GradientDrawable.Orientation.RIGHT_LEFT;
                    for (int i = 0; i < SAMPLE_COLS; i++) {
                        float sx = (i + 0.5f) * acc.barW / SAMPLE_COLS;
                        if (sx < left || sx >= left + vw) continue;
                        float t = Math.max(0f, Math.min(1f, (sx - left) / vw));
                        if (rev) t = 1f - t;
                        int ci = Math.min(colors.length - 1, (int) (t * colors.length));
                        acc.paint(i, colors[ci], dAlpha);
                    }
                } else {
                    int c = (ori == GradientDrawable.Orientation.BOTTOM_TOP
                            || ori == GradientDrawable.Orientation.BL_TR
                            || ori == GradientDrawable.Orientation.BR_TL)
                            ? colors[colors.length - 1] : colors[0];
                    paintSolid(c, left, rightOf(left, vw), dAlpha, acc);
                }
                return;
            }
            ColorStateList csl = gd.getColor();
            if (csl != null) {
                int c = state != null ? csl.getColorForState(state, csl.getDefaultColor()) : csl.getDefaultColor();
                paintSolid(c, left, rightOf(left, vw), dAlpha, acc);
            }
            return;
        }
        if (d instanceof ShapeDrawable) {
            Paint p = ((ShapeDrawable) d).getPaint();
            if (p != null && p.getShader() == null) {
                paintSolid(p.getColor(), left, rightOf(left, vw), dAlpha, acc);
            }
            return;
        }
        if (d instanceof BitmapDrawable) {
            Bitmap bmp = ((BitmapDrawable) d).getBitmap();
            if (bmp == null || bmp.isRecycled() || bmp.getWidth() <= 0 || bmp.getHeight() <= 0) return;
            if (bmp.getConfig() == Bitmap.Config.HARDWARE) {
                markUnknown(left, left + vw, acc);
                return;
            }
            int bw = bmp.getWidth();
            int bh = bmp.getHeight();
            int by = Math.max(0, Math.min(bh - 1, (int) ((acc.sampleY - top) * bh / vh)));
            for (int i = 0; i < SAMPLE_COLS; i++) {
                float sx = (i + 0.5f) * acc.barW / SAMPLE_COLS;
                if (sx < left || sx >= left + vw) continue;
                int bx = Math.max(0, Math.min(bw - 1, (int) ((sx - left) * bw / vw)));
                acc.paint(i, bmp.getPixel(bx, by), dAlpha);
            }
        }
    }

    private static float rightOf(float left, int vw) {
        return left + vw;
    }

    private static void paintSolid(int argb, float left, float right, float alpha, StripAccum acc) {
        for (int i = 0; i < SAMPLE_COLS; i++) {
            float sx = (i + 0.5f) * acc.barW / SAMPLE_COLS;
            if (sx >= left && sx < right) acc.paint(i, argb, alpha);
        }
    }

    static void update(final boolean visible, final int width, final int height,
                       final boolean lightIcons, final int bgColor) {
        update(visible, width, height, lightIcons, bgColor, null, 0.0f);
    }

    static void update(final boolean visible, final int width, final int height,
                       final boolean lightIcons, final int bgColor,
                       final View controllerRoot, final float dimAbove) {
        Handler h = main();
        if (h == null) return;
        final long seq = updateSeq.incrementAndGet();
        if (Looper.myLooper() != h.getLooper()) {
            final WeakReference<View> rootRef = controllerRoot != null ? new WeakReference<View>(controllerRoot) : null;
            h.post(new Runnable() {
                @Override public void run() {
                    if (seq != updateSeq.get()) return;
                    applyUpdateOnMain(visible, width, height, lightIcons, bgColor,
                            rootRef != null ? rootRef.get() : null, dimAbove);
                }
            });
            return;
        }
        applyUpdateOnMain(visible, width, height, lightIcons, bgColor, controllerRoot, dimAbove);
    }

    private static void applyUpdateOnMain(boolean visible, int width, int height,
                                          boolean lightIcons, int bgColor,
                                          View controllerRoot, float dimAbove) {
        Handler h = main();
        boolean wasVisible = wantedVisible;
        wantedVisible = visible && width > 0 && height > 0;
        reqWidth = width;
        reqHeight = height;
        reqBgColor = bgColor;
        boolean effectiveLight = lightIcons;
        boolean softShadow = false;
        if (wantedVisible) {
            int bgAlpha = (bgColor >>> 24) & 0xFF;
            if (bgAlpha >= 235) {
                int eff = compositeDim(bgColor, dimAbove);
                effectiveLight = resolveDarkIcons(lightIcons, true, eff,
                        hasRendered ? lastLightIcons : lightIcons);
            } else if (bgAlpha == 0 && controllerRoot != null) {
                StripSample sample = sampleTopStrip(controllerRoot, width, height, dimAbove);
                effectiveLight = resolveDarkIcons(lightIcons, sample.known, sample.avgRgb,
                        hasRendered ? lastLightIcons : lightIcons);
                softShadow = sample.mixed || !sample.known;
            }
        }
        reqLightIcons = effectiveLight;
        reqSoftShadow = softShadow;
        if (!wantedVisible) {
            if (h != null) {
                h.removeCallbacks(clockRunnable);
                h.removeCallbacks(telemetryRunnable);
            }
            if (wasVisible || !hasRendered) {
                SdWindowHost.commitStatusBar(false, null, 0, 0);
            }
            return;
        }
        boolean pushed = renderAndCommitIfChanged();
        if (!pushed && !wasVisible) {
            // Re-show the existing host wl_shm buffer without re-uploading pixels.
            if (!SdWindowHost.commitStatusBar(true, null, 0, 0)) {
                hasRendered = false;
            }
        }
        if (!wasVisible) {
            scheduleNextClockTick();
            long now = SystemClock.uptimeMillis();
            long delay = !telemetryFetchedOnce
                    ? INITIAL_TELEMETRY_DELAY_MS
                    : ((now - lastTelemetryUptimeMs >= RESUME_MIN_REFRESH_MS) ? 0L : TELEMETRY_INTERVAL_MS);
            scheduleNextTelemetry(delay);
        }
    }

    private static void scheduleNextClockTick() {
        Handler h = main();
        if (h == null || !wantedVisible) return;
        h.removeCallbacks(clockRunnable);
        long now = System.currentTimeMillis();
        long rem = MINUTE_MS - (now % MINUTE_MS);
        // Handle negative timestamps (if any) and clamp check interval to 15s when
        // far from the boundary so wall-clock jumps / deep sleep drift at most ~15s.
        if (rem <= 0L || rem > MINUTE_MS) rem = MINUTE_MS;
        long delay = Math.min(rem + CLOCK_SLACK_MS, 15000L);
        h.postDelayed(clockRunnable, Math.max(CLOCK_SLACK_MS, delay));
    }

    private static void scheduleNextTelemetry(long delayMs) {
        Handler h = main();
        if (h == null || !wantedVisible) return;
        h.removeCallbacks(telemetryRunnable);
        h.postDelayed(telemetryRunnable, Math.max(0L, delayMs));
    }

    private static void requestTelemetryAsync() {
        synchronized (workerLock) {
            workerRequested = true;
            if (workerThread == null) {
                Thread t = new Thread(new Runnable() {
                    @Override public void run() {
                        workerLoop();
                    }
                }, "SailDroid-StatusBar");
                t.setDaemon(true);
                workerThread = t;
                t.start();
            } else {
                workerLock.notifyAll();
            }
        }
    }

    private static void workerLoop() {
        try {
            while (true) {
                synchronized (workerLock) {
                    while (!workerRequested) {
                        try {
                            workerLock.wait();
                        } catch (InterruptedException ignored) {
                            return;
                        }
                    }
                    workerRequested = false;
                }
                final Snapshot fetched = fetchTelemetry();
                final long doneAt = SystemClock.uptimeMillis();
                Handler h = main();
                if (h != null) {
                    h.post(new Runnable() {
                        @Override public void run() {
                            lastTelemetryUptimeMs = doneAt;
                            telemetryFetchedOnce = true;
                            current = fetched;
                            if (wantedVisible) {
                                renderAndCommitIfChanged();
                            }
                        }
                    });
                }
            }
        } finally {
            synchronized (workerLock) {
                if (workerThread == Thread.currentThread()) workerThread = null;
            }
        }
    }

    static int wifiStrengthToBars(int strength) {
        if (strength < 0) return WIFI_LEVEL_FULL;
        if (strength == 0) return 0;
        if (strength <= 33) return 1;
        if (strength <= 66) return 2;
        return WIFI_LEVEL_FULL;
    }

    static int cellSignalToBars(int percent) {
        if (percent <= 0) return 0;
        if (percent < 25) return 1;
        if (percent < 50) return 2;
        if (percent < 75) return 3;
        return CELL_LEVEL_MAX;
    }

    static String formatCellTechnology(String raw) {
        if (raw == null || raw.isEmpty()) return "";
        String t = raw.trim().toLowerCase(Locale.US);
        if ("nr".equals(t) || "5g".equals(t)) return "5G";
        if ("lte".equals(t) || "4g".equals(t)) return "4G";
        if ("hspap".equals(t) || "hspa+".equals(t) || "dc-hspa+".equals(t)) return "H+";
        if ("hspa".equals(t) || "hsdpa".equals(t) || "hsupa".equals(t)) return "H";
        if ("umts".equals(t) || "3g".equals(t) || "evdo".equals(t)) return "3G";
        if ("edge".equals(t)) return "E";
        if ("gprs".equals(t) || "gsm".equals(t) || "2g".equals(t)) return "G";
        return "";
    }

    static void parseNetworkSnapshot(String json, Snapshot out) {
        if (json == null || json.isEmpty()) return;
        try {
            JSONObject root = new JSONObject(json);
            JSONObject services = root.optJSONObject("services");
            if (services == null) return;
            JSONArray values = services.optJSONArray("values");
            if (values == null) return;
            int bestWifiStrength = -2;
            for (int i = 0; i < values.length(); i++) {
                JSONObject svc = values.optJSONObject(i);
                if (svc == null) continue;
                String state = svc.optString("state", "");
                if (!"ready".equals(state) && !"online".equals(state)) continue;
                String type = svc.optString("type", "");
                if ("wifi".equals(type)) {
                    out.wifiConnected = true;
                    int strength = svc.optInt("strength", -1);
                    if (strength > bestWifiStrength) bestWifiStrength = strength;
                } else if ("vpn".equals(type)) {
                    out.vpnConnected = true;
                }
            }
            if (out.wifiConnected) {
                out.wifiBars = wifiStrengthToBars(bestWifiStrength < -1 ? -1 : bestWifiStrength);
            }
        } catch (Throwable ignored) {}
    }

    static void parseTelephonySnapshot(String json, Snapshot out) {
        if (json == null || json.isEmpty()) return;
        try {
            JSONObject root = new JSONObject(json);
            out.cellAvailable = root.optBoolean("available", false);
            out.cellOnline = root.optBoolean("online", false);
            out.simPresent = root.optBoolean("simPresent", false);
            String status = root.optString("status", "");
            out.cellRegistered = "registered".equals(status) || "roaming".equals(status);
            out.cellBars = cellSignalToBars(root.optInt("signalPercent", 0));
            out.cellTech = formatCellTechnology(root.optString("technology", ""));
        } catch (Throwable ignored) {}
    }

    static void parseBluetoothSnapshot(String json, Snapshot out) {
        if (json == null || json.isEmpty()) return;
        try {
            JSONObject root = new JSONObject(json);
            out.btPowered = root.optBoolean("powered", false);
            JSONArray devices = root.optJSONArray("devices");
            if (out.btPowered && devices != null) {
                for (int i = 0; i < devices.length(); i++) {
                    JSONObject dev = devices.optJSONObject(i);
                    if (dev != null && dev.optBoolean("connected", false)) {
                        out.btConnected = true;
                        break;
                    }
                }
            }
        } catch (Throwable ignored) {}
    }

    private static Snapshot fetchTelemetry() {
        Snapshot snap = new Snapshot();
        try {
            Intent bat = SdBattery.stickyIntent();
            if (bat != null) {
                int level = bat.getIntExtra(BatteryManager.EXTRA_LEVEL, -1);
                int scale = bat.getIntExtra(BatteryManager.EXTRA_SCALE, 100);
                int status = bat.getIntExtra(BatteryManager.EXTRA_STATUS, -1);
                if (level >= 0 && scale > 0) {
                    snap.batteryLevel = Math.max(0, Math.min(100, (level * 100) / scale));
                }
                snap.charging = status == BatteryManager.BATTERY_STATUS_CHARGING
                        || status == BatteryManager.BATTERY_STATUS_FULL;
            }
        } catch (Throwable ignored) {}
        try {
            parseNetworkSnapshot(HostApi.networkSnapshot(), snap);
        } catch (Throwable ignored) {}
        try {
            parseTelephonySnapshot(HostApi.telephonySnapshot(), snap);
        } catch (Throwable ignored) {}
        try {
            parseBluetoothSnapshot(HostApi.bluetoothSnapshot(), snap);
        } catch (Throwable ignored) {}
        try {
            snap.silent = HostApi.ringerMode() == RINGER_MODE_SILENT;
        } catch (Throwable ignored) {}
        return snap;
    }

    static String formatClock(long nowMs) {
        Calendar cal = Calendar.getInstance();
        cal.setTimeInMillis(nowMs);
        int hour = cal.get(Calendar.HOUR_OF_DAY);
        int min = cal.get(Calendar.MINUTE);
        return String.format(Locale.US, "%02d:%02d", hour, min);
    }

    private static boolean renderAndCommitIfChanged() {
        long nowMs = System.currentTimeMillis();
        long minute = nowMs / MINUTE_MS;
        int tzOffset = TimeZone.getDefault().getOffset(nowMs);
        String clockText = (minute == lastMinute && tzOffset == lastTzOffset && !lastClockText.isEmpty())
                ? lastClockText : formatClock(nowMs);
        if (hasRendered
                && lastWidth == reqWidth
                && lastHeight == reqHeight
                && lastLightIcons == reqLightIcons
                && lastBgColor == reqBgColor
                && lastSoftShadow == reqSoftShadow
                && minute == lastMinute
                && tzOffset == lastTzOffset
                && current.sameAs(lastRendered)) {
            return false;
        }
        int w = reqWidth;
        int h = reqHeight;
        if (bitmap == null || bitmap.getWidth() != w || bitmap.getHeight() != h) {
            if (bitmap != null) bitmap.recycle();
            bitmap = Bitmap.createBitmap(w, h, Bitmap.Config.ARGB_8888);
            canvas = new Canvas(bitmap);
            pixels = new int[w * h];
        }
        float density = Math.max(1.0f, SdDisplayShim.DENSITY / 160.0f);
        drawInto(canvas, w, h, density, clockText, reqLightIcons, reqBgColor, reqSoftShadow, current);
        bitmap.getPixels(pixels, 0, w, 0, 0, w, h);
        if (!SdWindowHost.commitStatusBar(true, pixels, w, h)) {
            hasRendered = false;
            return false;
        }
        hasRendered = true;
        lastWidth = w;
        lastHeight = h;
        lastLightIcons = reqLightIcons;
        lastBgColor = reqBgColor;
        lastSoftShadow = reqSoftShadow;
        lastMinute = minute;
        lastTzOffset = tzOffset;
        lastClockText = clockText;
        lastRendered = current;
        return true;
    }

    static void drawInto(Canvas c, int w, int h, float density, String clockText,
                         boolean lightIcons, int bgColor, Snapshot snap) {
        drawInto(c, w, h, density, clockText, lightIcons, bgColor, false, snap);
    }

    static void drawInto(Canvas c, int w, int h, float density, String clockText,
                         boolean lightIcons, int bgColor, boolean softShadow, Snapshot snap) {
        ensurePaints();
        c.drawColor(bgColor, PorterDuff.Mode.SRC);
        float s = Math.min(density, h / 24.0f);
        if (s <= 0f) return;
        float cy = h * 0.5f;
        float padX = 16.0f * s;
        int fg = lightIcons ? FG_DARK : FG_LIGHT;
        int fgDim = lightIcons ? FG_DARK_DIM : FG_LIGHT_DIM;
        if (softShadow && ((bgColor >>> 24) & 0xFF) == 0) {
            int sh = lightIcons ? SHADOW_ON_LIGHT : SHADOW_ON_DARK;
            textPaint.setShadowLayer(1.1f * s, 0f, 0.5f * s, sh);
            pctPaint.setShadowLayer(1.1f * s, 0f, 0.5f * s, sh);
            techPaint.setShadowLayer(1.0f * s, 0f, 0.4f * s, sh);
            shapePaint.setShadowLayer(1.0f * s, 0f, 0.5f * s, sh);
            strokePaint.setShadowLayer(1.0f * s, 0f, 0.5f * s, sh);
        } else {
            textPaint.clearShadowLayer();
            pctPaint.clearShadowLayer();
            techPaint.clearShadowLayer();
            shapePaint.clearShadowLayer();
            strokePaint.clearShadowLayer();
        }

        // Left: clock (keeps center clear for punch-hole cameras / notches).
        if (clockText != null && !clockText.isEmpty()) {
            textPaint.setColor(fg);
            textPaint.setTextSize(13.2f * s);
            Paint.FontMetrics fm = textPaint.getFontMetrics();
            c.drawText(clockText, padX, cy - (fm.ascent + fm.descent) * 0.5f, textPaint);
        }

        // Right-to-left system status icons.
        float rx = w - padX;
        float gap = 6.5f * s;

        if (snap.batteryLevel >= 0) {
            rx = drawBattery(c, rx, cy, s, fg, lightIcons, snap.batteryLevel, snap.charging);
            pctPaint.setColor(snap.batteryLevel <= LOW_BATTERY_THRESHOLD && !snap.charging
                    ? (lightIcons ? LOW_BATTERY_DARK : LOW_BATTERY_LIGHT) : fg);
            pctPaint.setTextSize(11.6f * s);
            Paint.FontMetrics fm = pctPaint.getFontMetrics();
            String pct = snap.batteryLevel + "%";
            float pctX = rx - 3.8f * s;
            c.drawText(pct, pctX, cy - (fm.ascent + fm.descent) * 0.5f, pctPaint);
            rx = pctX - pctPaint.measureText(pct) - gap;
        }

        if (snap.simPresent && snap.cellOnline && snap.cellRegistered) {
            rx = drawCellBars(c, rx, cy, s, fg, fgDim, snap.cellBars);
            if (!snap.cellTech.isEmpty()) {
                techPaint.setColor(fg);
                techPaint.setTextSize(9.0f * s);
                Paint.FontMetrics fm = techPaint.getFontMetrics();
                float tx = rx - 2.2f * s;
                c.drawText(snap.cellTech, tx, cy - (fm.ascent + fm.descent) * 0.5f, techPaint);
                rx = tx - techPaint.measureText(snap.cellTech);
            }
            rx -= gap;
        } else if (snap.cellAvailable && snap.simPresent && !snap.cellOnline) {
            rx = drawAirplane(c, rx, cy, s, fg) - gap;
        }

        if (snap.wifiConnected) {
            rx = drawWifi(c, rx, cy, s, fg, fgDim, snap.wifiBars) - gap;
        }

        if (snap.vpnConnected) {
            rx = drawVpnKey(c, rx, cy, s, fg) - gap;
        }

        if (snap.btPowered) {
            rx = drawBluetooth(c, rx, cy, s, fg, snap.btConnected) - gap;
        }

        if (snap.silent) {
            drawSilentBell(c, rx, cy, s, fg);
        }
    }

    private static float drawBattery(Canvas c, float rx, float cy, float s,
                                     int fg, boolean lightIcons, int level, boolean charging) {
        float nubW = 1.7f * s;
        float nubH = 4.8f * s;
        float nubGap = 0.9f * s;
        float bodyW = 21.0f * s;
        float bodyH = 11.2f * s;
        float stroke = 1.4f * s;
        float radius = 2.5f * s;

        boolean low = level <= LOW_BATTERY_THRESHOLD && !charging;
        int outlineColor = low ? (lightIcons ? LOW_BATTERY_DARK : LOW_BATTERY_LIGHT) : fg;
        int fillColor = charging ? (lightIcons ? CHARGE_DARK : CHARGE_LIGHT) : outlineColor;

        shapePaint.setColor(outlineColor);
        tempRect.set(rx - nubW, cy - nubH * 0.5f, rx, cy + nubH * 0.5f);
        c.drawRoundRect(tempRect, nubW * 0.5f, nubW * 0.5f, shapePaint);

        float right = rx - nubW - nubGap;
        float left = right - bodyW;
        float top = cy - bodyH * 0.5f;
        float bottom = cy + bodyH * 0.5f;

        strokePaint.setColor(outlineColor);
        strokePaint.setStrokeWidth(stroke);
        float halfS = stroke * 0.5f;
        tempRect.set(left + halfS, top + halfS, right - halfS, bottom - halfS);
        c.drawRoundRect(tempRect, radius, radius, strokePaint);

        float inset = stroke + 1.0f * s;
        float innerW = Math.max(0f, bodyW - inset * 2f);
        float innerH = Math.max(0f, bodyH - inset * 2f);
        if (level > 0 && innerW > 0f) {
            float fillW = Math.max(1.4f * s, innerW * (level / 100.0f));
            shapePaint.setColor(fillColor);
            tempRect.set(left + inset, top + inset, left + inset + Math.min(innerW, fillW), top + inset + innerH);
            float innerR = Math.max(1.0f, radius - inset * 0.6f);
            c.drawRoundRect(tempRect, innerR, innerR, shapePaint);
        }

        if (charging) {
            float bx = (left + right) * 0.5f;
            tempPath.reset();
            tempPath.moveTo(bx + 0.6f * s, top + 1.4f * s);
            tempPath.lineTo(bx - 3.0f * s, cy + 0.5f * s);
            tempPath.lineTo(bx - 0.3f * s, cy + 0.5f * s);
            tempPath.lineTo(bx - 0.9f * s, bottom - 1.4f * s);
            tempPath.lineTo(bx + 3.0f * s, cy - 0.5f * s);
            tempPath.lineTo(bx + 0.3f * s, cy - 0.5f * s);
            tempPath.close();
            boolean darkBolt = lightIcons && level < 50;
            strokePaint.setColor(darkBolt ? 0xCCFFFFFF : 0xCC000000);
            strokePaint.setStrokeWidth(1.2f * s);
            c.drawPath(tempPath, strokePaint);
            shapePaint.setColor(darkBolt ? FG_DARK : 0xFFFFFFFF);
            c.drawPath(tempPath, shapePaint);
        }
        return left;
    }

    private static float drawCellBars(Canvas c, float rx, float cy, float s, int fg, int fgDim, int bars) {
        float barW = 2.0f * s;
        float barGap = 1.5f * s;
        float maxH = 11.6f * s;
        float bottom = cy + maxH * 0.5f;
        float totalW = CELL_LEVEL_MAX * barW + (CELL_LEVEL_MAX - 1) * barGap;
        float left = rx - totalW;
        for (int i = 0; i < CELL_LEVEL_MAX; i++) {
            float frac = (i + 1) / (float) CELL_LEVEL_MAX;
            float bh = maxH * (0.28f + 0.72f * frac);
            float bx = left + i * (barW + barGap);
            shapePaint.setColor(i < bars ? fg : fgDim);
            tempRect.set(bx, bottom - bh, bx + barW, bottom);
            c.drawRoundRect(tempRect, barW * 0.45f, barW * 0.45f, shapePaint);
        }
        return left;
    }

    private static float drawWifi(Canvas c, float rx, float cy, float s, int fg, int fgDim, int bars) {
        float outerR = 10.2f * s;
        float halfSpan = outerR * 0.72f;
        float cx = rx - halfSpan;
        float ay = cy + 4.8f * s;
        float stroke = 1.55f * s;
        float[] radii = {3.8f * s, 7.0f * s, outerR};
        strokePaint.setStrokeWidth(stroke);
        for (int i = 0; i < radii.length; i++) {
            float r = radii[i];
            strokePaint.setColor(i < bars ? fg : fgDim);
            tempRect.set(cx - r, ay - r, cx + r, ay + r);
            c.drawArc(tempRect, 225f, 90f, false, strokePaint);
        }
        shapePaint.setColor(fg);
        c.drawCircle(cx, ay, 1.3f * s, shapePaint);
        return rx - halfSpan * 2f;
    }

    private static float drawVpnKey(Canvas c, float rx, float cy, float s, int fg) {
        float totalW = 14.0f * s;
        float left = rx - totalW;
        float ringR = 2.6f * s;
        float stroke = 1.4f * s;
        strokePaint.setColor(fg);
        strokePaint.setStrokeWidth(stroke);
        c.drawCircle(left + ringR + stroke * 0.5f, cy, ringR, strokePaint);
        float shaftStart = left + ringR * 2f + stroke * 0.5f;
        float shaftEnd = rx - stroke * 0.5f;
        c.drawLine(shaftStart, cy, shaftEnd, cy, strokePaint);
        c.drawLine(shaftEnd - 0.8f * s, cy, shaftEnd - 0.8f * s, cy + 2.8f * s, strokePaint);
        c.drawLine(shaftEnd - 3.6f * s, cy, shaftEnd - 3.6f * s, cy + 2.1f * s, strokePaint);
        return left;
    }

    private static float drawBluetooth(Canvas c, float rx, float cy, float s, int fg, boolean connected) {
        float w = 8.4f * s;
        float h = 11.4f * s;
        float left = rx - w;
        float cx = left + w * 0.5f;
        float top = cy - h * 0.5f;
        float bottom = cy + h * 0.5f;
        float wing = 2.7f * s;
        int alpha = (fg >>> 24);
        int color = connected ? fg : (((int) (alpha * 0.80f)) << 24) | (fg & 0x00FFFFFF);
        strokePaint.setColor(color);
        strokePaint.setStrokeWidth(1.45f * s);
        tempPath.reset();
        tempPath.moveTo(cx - wing, cy - wing);
        tempPath.lineTo(cx + wing, cy + wing);
        tempPath.lineTo(cx, bottom);
        tempPath.lineTo(cx, top);
        tempPath.lineTo(cx + wing, cy - wing);
        tempPath.lineTo(cx - wing, cy + wing);
        c.drawPath(tempPath, strokePaint);
        if (connected) {
            shapePaint.setColor(fg);
            c.drawCircle(left + 0.9f * s, cy, 0.95f * s, shapePaint);
            c.drawCircle(rx - 0.9f * s, cy, 0.95f * s, shapePaint);
        }
        return left;
    }

    private static float drawSilentBell(Canvas c, float rx, float cy, float s, int fg) {
        float w = 11.6f * s;
        float h = 11.4f * s;
        float left = rx - w;
        float cx = left + w * 0.5f;
        float top = cy - h * 0.5f;
        float bottom = cy + h * 0.5f;
        strokePaint.setColor(fg);
        strokePaint.setStrokeWidth(1.3f * s);
        tempPath.reset();
        tempPath.moveTo(cx - 3.6f * s, bottom - 2.4f * s);
        tempPath.lineTo(cx + 3.6f * s, bottom - 2.4f * s);
        tempPath.lineTo(cx + 2.8f * s, cy - 0.6f * s);
        tempRect.set(cx - 2.8f * s, top + 1.2f * s, cx + 2.8f * s, top + 6.8f * s);
        tempPath.arcTo(tempRect, 0f, -180f, false);
        tempPath.close();
        c.drawPath(tempPath, strokePaint);
        shapePaint.setColor(fg);
        c.drawCircle(cx, bottom - 0.9f * s, 1.0f * s, shapePaint);
        c.drawLine(left + 1.2f * s, top + 1.0f * s, rx - 1.2f * s, bottom - 1.0f * s, strokePaint);
        return left;
    }

    private static float drawAirplane(Canvas c, float rx, float cy, float s, int fg) {
        float size = 12.0f * s;
        float left = rx - size;
        float cx = left + size * 0.5f;
        shapePaint.setColor(fg);
        tempPath.reset();
        tempPath.moveTo(cx, cy - 5.6f * s);
        tempPath.lineTo(cx + 1.1f * s, cy - 1.5f * s);
        tempPath.lineTo(cx + 5.6f * s, cy + 1.0f * s);
        tempPath.lineTo(cx + 5.6f * s, cy + 2.2f * s);
        tempPath.lineTo(cx + 1.1f * s, cy + 1.0f * s);
        tempPath.lineTo(cx + 1.0f * s, cy + 4.0f * s);
        tempPath.lineTo(cx + 2.8f * s, cy + 5.0f * s);
        tempPath.lineTo(cx + 2.8f * s, cy + 5.8f * s);
        tempPath.lineTo(cx, cy + 5.1f * s);
        tempPath.lineTo(cx - 2.8f * s, cy + 5.8f * s);
        tempPath.lineTo(cx - 2.8f * s, cy + 5.0f * s);
        tempPath.lineTo(cx - 1.0f * s, cy + 4.0f * s);
        tempPath.lineTo(cx - 1.1f * s, cy + 1.0f * s);
        tempPath.lineTo(cx - 5.6f * s, cy + 2.2f * s);
        tempPath.lineTo(cx - 5.6f * s, cy + 1.0f * s);
        tempPath.lineTo(cx - 1.1f * s, cy - 1.5f * s);
        tempPath.close();
        c.drawPath(tempPath, shapePaint);
        return left;
    }
}
