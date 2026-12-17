import android.app.Activity;
import android.content.ClipData;
import android.content.ComponentName;
import android.content.Intent;
import android.content.IntentFilter;
import android.content.pm.ActivityInfo;
import android.content.pm.PackageManager;
import android.content.pm.ResolveInfo;
import android.graphics.Bitmap;
import android.graphics.BitmapFactory;
import android.graphics.Color;
import android.graphics.Matrix;
import android.graphics.SurfaceTexture;
import android.graphics.Typeface;
import android.hardware.Camera;
import android.net.Uri;
import android.os.Bundle;
import android.provider.MediaStore;
import android.view.Gravity;
import android.view.Surface;
import android.view.TextureView;
import android.view.View;
import android.widget.Button;
import android.widget.FrameLayout;
import android.widget.ImageView;
import android.widget.LinearLayout;
import android.widget.TextView;
import java.io.ByteArrayOutputStream;
import java.io.File;
import java.io.FileOutputStream;
import java.io.OutputStream;
import java.util.List;

/** Built-in camera capture Activity handling MediaStore.ACTION_IMAGE_CAPTURE on Sailfish OS. */
@SuppressWarnings("deprecation")
public final class SdCameraCapture extends Activity implements TextureView.SurfaceTextureListener {
    private static final int REQ_CAMERA_PERM = 1091;

    private TextureView previewView;
    private ImageView frozenView;
    private TextView statusText;
    private Button shutterButton;
    private Button switchButton;
    private LinearLayout confirmBar;
    private Camera camera;
    private SurfaceTexture activeSurface;
    private int cameraCount;
    private int currentCameraId;
    private int jpegRotationDegrees;
    private boolean frontFacing;
    private boolean capturing;
    private byte[] capturedJpeg;
    private Bitmap capturedPreview;

    private static Intent unwrap(Intent intent) {
        if (intent == null) return null;
        ComponentName component = intent.getComponent();
        if (Intent.ACTION_CHOOSER.equals(intent.getAction())
                && (component == null || new ComponentName(SdApkPackage.NAME, SdCameraCapture.class.getName()).equals(component))
                && (intent.getPackage() == null || SdApkPackage.NAME.equals(intent.getPackage()))) {
            Intent inner = intent.getParcelableExtra(Intent.EXTRA_INTENT);
            if (inner != null) return inner;
        }
        return intent;
    }

    public static ResolveInfo resolve(Intent intent, String type) {
        Intent selected = unwrap(intent);
        if (selected == null) return null;
        String action = selected.getAction();
        if (!MediaStore.ACTION_IMAGE_CAPTURE.equals(action)
                && !"android.media.action.IMAGE_CAPTURE_SECURE".equals(action)) {
            return null;
        }
        ComponentName component = selected.getComponent();
        if (component != null && !new ComponentName(SdApkPackage.NAME, SdCameraCapture.class.getName()).equals(component)) {
            return null;
        }
        if (selected.getPackage() != null && !SdApkPackage.NAME.equals(selected.getPackage())) {
            return null;
        }
        try {
            if (!SdCamera.available()) return null;
        } catch (Throwable unavailable) {
            return null;
        }
        ResolveInfo info = new ResolveInfo();
        info.activityInfo = activityInfo();
        info.isDefault = true;
        info.match = IntentFilter.MATCH_CATEGORY_EMPTY;
        return info;
    }

    public static ActivityInfo activityInfo() {
        ActivityInfo info = new ActivityInfo();
        info.packageName = SdApkPackage.NAME;
        info.name = SdCameraCapture.class.getName();
        info.processName = SdApkPackage.processName();
        info.applicationInfo = SdApkPackage.applicationInfo();
        info.theme = android.R.style.Theme_Material_NoActionBar_Fullscreen;
        if (SdWindowHost.hardware()) info.flags |= ActivityInfo.FLAG_HARDWARE_ACCELERATED;
        info.screenOrientation = ActivityInfo.SCREEN_ORIENTATION_PORTRAIT;
        info.enabled = true;
        info.exported = true;
        info.nonLocalizedLabel = "拍照";
        return info;
    }

    private int dp(int v) {
        return Math.round(v * getResources().getDisplayMetrics().density);
    }

    @Override protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        if (resolve(getIntent(), getIntent().getType()) == null) {
            setResult(RESULT_CANCELED);
            finish();
            return;
        }
        cameraCount = Math.max(0, Camera.getNumberOfCameras());
        currentCameraId = 0;

        FrameLayout root = new FrameLayout(this);
        root.setBackgroundColor(Color.BLACK);

        previewView = new TextureView(this);
        previewView.setSurfaceTextureListener(this);
        root.addView(previewView, new FrameLayout.LayoutParams(-1, -1));

        frozenView = new ImageView(this);
        frozenView.setScaleType(ImageView.ScaleType.FIT_CENTER);
        frozenView.setBackgroundColor(Color.BLACK);
        frozenView.setVisibility(View.GONE);
        root.addView(frozenView, new FrameLayout.LayoutParams(-1, -1));

        statusText = new TextView(this);
        statusText.setTextColor(Color.WHITE);
        statusText.setTextSize(15f);
        statusText.setGravity(Gravity.CENTER);
        statusText.setPadding(dp(20), dp(20), dp(20), dp(20));
        statusText.setVisibility(View.GONE);
        root.addView(statusText, new FrameLayout.LayoutParams(-1, -2, Gravity.CENTER));

        LinearLayout topBar = new LinearLayout(this);
        topBar.setOrientation(LinearLayout.HORIZONTAL);
        topBar.setBackgroundColor(Color.argb(120, 0, 0, 0));
        topBar.setPadding(dp(16), dp(20), dp(16), dp(12));

        Button cancelBtn = new Button(this);
        cancelBtn.setText("取消");
        cancelBtn.setOnClickListener(v -> {
            setResult(RESULT_CANCELED);
            finish();
        });
        topBar.addView(cancelBtn, new LinearLayout.LayoutParams(-2, -2));

        View spacer = new View(this);
        topBar.addView(spacer, new LinearLayout.LayoutParams(0, 1, 1f));

        switchButton = new Button(this);
        switchButton.setText("切换镜头");
        switchButton.setVisibility(cameraCount > 1 ? View.VISIBLE : View.GONE);
        switchButton.setOnClickListener(v -> {
            if (cameraCount > 1 && !capturing && capturedJpeg == null) {
                currentCameraId = (currentCameraId + 1) % cameraCount;
                restartCamera();
            }
        });
        topBar.addView(switchButton, new LinearLayout.LayoutParams(-2, -2));
        root.addView(topBar, new FrameLayout.LayoutParams(-1, -2, Gravity.TOP));

        FrameLayout bottomZone = new FrameLayout(this);
        bottomZone.setBackgroundColor(Color.argb(140, 0, 0, 0));
        bottomZone.setPadding(dp(24), dp(18), dp(24), dp(28));

        shutterButton = new Button(this);
        shutterButton.setText("拍照");
        shutterButton.setTextSize(17f);
        shutterButton.setTypeface(Typeface.DEFAULT_BOLD);
        shutterButton.setPadding(dp(36), dp(14), dp(36), dp(14));
        shutterButton.setOnClickListener(v -> captureStill());
        bottomZone.addView(shutterButton, new FrameLayout.LayoutParams(-2, -2, Gravity.CENTER));

        confirmBar = new LinearLayout(this);
        confirmBar.setOrientation(LinearLayout.HORIZONTAL);
        confirmBar.setVisibility(View.GONE);

        Button retakeBtn = new Button(this);
        retakeBtn.setText("重拍");
        retakeBtn.setOnClickListener(v -> retake());
        confirmBar.addView(retakeBtn, new LinearLayout.LayoutParams(0, -2, 1f));

        Button acceptBtn = new Button(this);
        acceptBtn.setText("使用照片");
        acceptBtn.setTypeface(Typeface.DEFAULT_BOLD);
        acceptBtn.setOnClickListener(v -> commitCapture());
        confirmBar.addView(acceptBtn, new LinearLayout.LayoutParams(0, -2, 1f));
        bottomZone.addView(confirmBar, new FrameLayout.LayoutParams(-1, -2, Gravity.CENTER));

        root.addView(bottomZone, new FrameLayout.LayoutParams(-1, -2, Gravity.BOTTOM));
        setContentView(root);
    }

    @Override protected void onResume() {
        super.onResume();
        if (capturedJpeg == null) {
            ensurePermissionAndOpen();
        }
    }

    @Override protected void onPause() {
        releaseCamera();
        super.onPause();
    }

    @Override protected void onDestroy() {
        releaseCamera();
        if (capturedPreview != null && !capturedPreview.isRecycled()) {
            capturedPreview.recycle();
            capturedPreview = null;
        }
        super.onDestroy();
    }

    private void ensurePermissionAndOpen() {
        try {
            SdAppPermissions perms = new SdAppPermissions(SdApkPackage.APK, SdApkPackage.NAME);
            if (!perms.holds("android.permission.CAMERA")) {
                if (perms.canRequest("android.permission.CAMERA")) {
                    statusText.setText("正在请求摄像头权限…");
                    statusText.setVisibility(View.VISIBLE);
                    requestPermissions(new String[]{"android.permission.CAMERA"}, REQ_CAMERA_PERM);
                    return;
                }
                statusText.setText("应用未声明摄像头权限");
                statusText.setVisibility(View.VISIBLE);
                shutterButton.setEnabled(false);
                return;
            }
        } catch (Exception ignored) {
        }
        statusText.setVisibility(View.GONE);
        if (activeSurface != null) {
            openAndStartPreview();
        }
    }

    @Override public void onRequestPermissionsResult(int requestCode, String[] permissions, int[] grantResults) {
        if (requestCode == REQ_CAMERA_PERM) {
            boolean granted = grantResults != null && grantResults.length > 0
                    && grantResults[0] == PackageManager.PERMISSION_GRANTED;
            if (granted) {
                statusText.setVisibility(View.GONE);
                shutterButton.setEnabled(true);
                if (activeSurface != null) openAndStartPreview();
            } else {
                setResult(RESULT_CANCELED);
                finish();
            }
        }
    }

    private void restartCamera() {
        releaseCamera();
        if (activeSurface != null) {
            openAndStartPreview();
        }
    }

    private void openAndStartPreview() {
        if (camera != null || activeSurface == null || cameraCount <= 0) return;
        try {
            camera = Camera.open(currentCameraId);
            Camera.CameraInfo info = new Camera.CameraInfo();
            Camera.getCameraInfo(currentCameraId, info);
            frontFacing = (info.facing == Camera.CameraInfo.CAMERA_FACING_FRONT);
            int rotation = getWindowManager().getDefaultDisplay().getRotation();
            int degrees = rotation == Surface.ROTATION_90 ? 90
                    : rotation == Surface.ROTATION_180 ? 180
                    : rotation == Surface.ROTATION_270 ? 270 : 0;
            int displayOrientation;
            if (frontFacing) {
                displayOrientation = (info.orientation + degrees) % 360;
                displayOrientation = (360 - displayOrientation) % 360;
                jpegRotationDegrees = (info.orientation - degrees + 360) % 360;
            } else {
                displayOrientation = (info.orientation - degrees + 360) % 360;
                jpegRotationDegrees = displayOrientation;
            }
            camera.setDisplayOrientation(displayOrientation);
            try {
                Camera.Parameters params = camera.getParameters();
                List<String> focusModes = params.getSupportedFocusModes();
                if (focusModes != null && focusModes.contains(Camera.Parameters.FOCUS_MODE_CONTINUOUS_PICTURE)) {
                    params.setFocusMode(Camera.Parameters.FOCUS_MODE_CONTINUOUS_PICTURE);
                }
                params.setRotation(jpegRotationDegrees);
                camera.setParameters(params);
            } catch (Throwable ignored) {
            }
            camera.setPreviewTexture(activeSurface);
            camera.startPreview();
            shutterButton.setEnabled(true);
            statusText.setVisibility(View.GONE);
        } catch (Throwable failure) {
            releaseCamera();
            statusText.setText("无法打开摄像头");
            statusText.setVisibility(View.VISIBLE);
            shutterButton.setEnabled(false);
        }
    }

    private void releaseCamera() {
        capturing = false;
        if (camera != null) {
            try { camera.stopPreview(); } catch (Throwable ignored) {}
            try { camera.release(); } catch (Throwable ignored) {}
            camera = null;
        }
    }

    private void captureStill() {
        if (camera == null || capturing) return;
        capturing = true;
        shutterButton.setEnabled(false);
        try {
            camera.takePicture(null, null, (data, cam) -> {
                capturing = false;
                if (data == null || data.length == 0) {
                    shutterButton.setEnabled(true);
                    try { cam.startPreview(); } catch (Throwable ignored) {}
                    return;
                }
                Bitmap preview = decodeOrientedBitmap(data, 1280);
                byte[] normalized = normalizeJpegOrientation(data, preview);
                capturedJpeg = normalized != null ? normalized : data;
                if (capturedPreview != null && !capturedPreview.isRecycled()) {
                    capturedPreview.recycle();
                }
                capturedPreview = preview;
                frozenView.setImageBitmap(capturedPreview);
                frozenView.setVisibility(View.VISIBLE);
                shutterButton.setVisibility(View.GONE);
                switchButton.setVisibility(View.GONE);
                confirmBar.setVisibility(View.VISIBLE);
            });
        } catch (Throwable failure) {
            capturing = false;
            shutterButton.setEnabled(true);
        }
    }

    private Bitmap decodeOrientedBitmap(byte[] jpeg, int maxDim) {
        try {
            BitmapFactory.Options bounds = new BitmapFactory.Options();
            bounds.inJustDecodeBounds = true;
            BitmapFactory.decodeByteArray(jpeg, 0, jpeg.length, bounds);
            if (bounds.outWidth <= 0 || bounds.outHeight <= 0) return null;
            int sample = 1;
            while ((bounds.outWidth / (sample * 2)) >= maxDim || (bounds.outHeight / (sample * 2)) >= maxDim) {
                sample *= 2;
            }
            BitmapFactory.Options opts = new BitmapFactory.Options();
            opts.inSampleSize = sample;
            Bitmap raw = BitmapFactory.decodeByteArray(jpeg, 0, jpeg.length, opts);
            if (raw == null || (jpegRotationDegrees == 0 && !frontFacing)) return raw;
            Matrix m = new Matrix();
            if (jpegRotationDegrees != 0) m.postRotate(jpegRotationDegrees);
            if (frontFacing) m.postScale(-1f, 1f);
            Bitmap rotated = Bitmap.createBitmap(raw, 0, 0, raw.getWidth(), raw.getHeight(), m, true);
            if (rotated != raw) raw.recycle();
            return rotated;
        } catch (Throwable ignored) {
            return null;
        }
    }

    private byte[] normalizeJpegOrientation(byte[] rawJpeg, Bitmap oriented) {
        if (oriented == null || (jpegRotationDegrees == 0 && !frontFacing)) return rawJpeg;
        try {
            ByteArrayOutputStream bos = new ByteArrayOutputStream(rawJpeg.length);
            if (oriented.compress(Bitmap.CompressFormat.JPEG, 92, bos)) {
                return bos.toByteArray();
            }
        } catch (Throwable ignored) {
        }
        return rawJpeg;
    }

    private void retake() {
        capturedJpeg = null;
        frozenView.setImageBitmap(null);
        frozenView.setVisibility(View.GONE);
        confirmBar.setVisibility(View.GONE);
        shutterButton.setVisibility(View.VISIBLE);
        shutterButton.setEnabled(true);
        if (cameraCount > 1) switchButton.setVisibility(View.VISIBLE);
        if (camera != null) {
            try { camera.startPreview(); } catch (Throwable ignored) { restartCamera(); }
        } else {
            openAndStartPreview();
        }
    }

    private void commitCapture() {
        if (capturedJpeg == null) return;
        Intent req = unwrap(getIntent());
        Uri outputUri = req != null ? req.getParcelableExtra(MediaStore.EXTRA_OUTPUT) : null;
        if (outputUri == null && req != null && req.getClipData() != null && req.getClipData().getItemCount() > 0) {
            outputUri = req.getClipData().getItemAt(0).getUri();
        }
        Intent result = new Intent();
        boolean wroteOutput = false;
        if (outputUri != null) {
            try {
                if ("file".equals(outputUri.getScheme()) && outputUri.getPath() != null) {
                    File out = new File(outputUri.getPath());
                    if (out.getParentFile() != null) out.getParentFile().mkdirs();
                    try (OutputStream os = new FileOutputStream(out)) {
                        os.write(capturedJpeg);
                    }
                    wroteOutput = true;
                } else {
                    try (OutputStream os = getContentResolver().openOutputStream(outputUri)) {
                        if (os != null) {
                            os.write(capturedJpeg);
                            wroteOutput = true;
                        }
                    }
                }
                if (wroteOutput) {
                    result.setData(outputUri);
                    result.addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION);
                    result.setClipData(ClipData.newRawUri("Captured image", outputUri));
                }
            } catch (Throwable failure) {
                System.err.println("SDCAMERA=capture_output_failed|error=" + failure.getClass().getSimpleName());
            }
        }
        if (!wroteOutput) {
            Bitmap thumb = decodeOrientedBitmap(capturedJpeg, 240);
            if (thumb != null) {
                result.putExtra("data", thumb);
            }
        }
        setResult(RESULT_OK, result);
        finish();
    }

    @Override public void onSurfaceTextureAvailable(SurfaceTexture surface, int width, int height) {
        activeSurface = surface;
        if (capturedJpeg == null) ensurePermissionAndOpen();
    }

    @Override public void onSurfaceTextureSizeChanged(SurfaceTexture surface, int width, int height) {}

    @Override public boolean onSurfaceTextureDestroyed(SurfaceTexture surface) {
        activeSurface = null;
        releaseCamera();
        return true;
    }

    @Override public void onSurfaceTextureUpdated(SurfaceTexture surface) {}
}
