import android.hardware.Camera;
import android.hardware.CameraInfo;
import android.hardware.CameraStatus;
import android.hardware.ICameraService;
import android.hardware.ICameraServiceListener;
import android.os.Binder;
import android.os.IBinder;
import android.os.RemoteException;
import java.io.BufferedReader;
import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.InputStreamReader;
import java.lang.reflect.InvocationHandler;
import java.lang.reflect.Method;
import java.lang.reflect.Proxy;
import java.util.concurrent.ConcurrentHashMap;

/**
 * API 28 "media.camera" (ICameraService) LEGACY shim forwarding Camera2
 * CameraManager queries into AOSP's LegacyMetadataMapper & CameraDeviceUserShim
 * backed by SailDroid's Camera1 / droidmedia helper.
 */
public final class SdCameraService implements InvocationHandler {
    private static final SdCameraService INSTANCE = new SdCameraService();
    private static final ConcurrentHashMap<Integer, String> CACHED_LEGACY_PARAMS =
            new ConcurrentHashMap<Integer, String>();

    private static final String FALLBACK_LEGACY_PARAMS =
            "antibanding=auto;antibanding-values=auto,50hz,60hz,off;"
            + "effect=none;effect-values=none;"
            + "flash-mode=off;flash-mode-values=off,auto,on,torch;"
            + "focal-length=4.0;focus-areas=(0,0,0,0,0);focus-distances=0.1,1.2,Infinity;"
            + "focus-mode=continuous-picture;focus-mode-values=auto,continuous-picture,continuous-video,fixed,infinity;"
            + "horizontal-view-angle=60.0;vertical-view-angle=45.0;"
            + "jpeg-quality=90;jpeg-thumbnail-height=240;jpeg-thumbnail-quality=85;"
            + "jpeg-thumbnail-size-values=0x0,320x240;jpeg-thumbnail-width=320;"
            + "max-exposure-compensation=12;min-exposure-compensation=-12;exposure-compensation=0;exposure-compensation-step=0.166667;"
            + "max-num-detected-faces-hw=0;max-num-focus-areas=1;max-num-metering-areas=1;max-zoom=0;"
            + "picture-format=jpeg;picture-format-values=jpeg;"
            + "picture-size=1920x1080;picture-size-values=1920x1080,1280x720,640x480;"
            + "preview-format=yuv420sp;preview-format-values=yuv420sp,yuv420p;"
            + "preview-fps-range=15000,30000;preview-fps-range-values=(15000,30000),(30000,30000);"
            + "preview-frame-rate=30;preview-frame-rate-values=15,30;"
            + "preview-size=1280x720;preview-size-values=1920x1080,1280x720,640x480;"
            + "recording-hint=false;scene-mode=auto;scene-mode-values=auto;"
            + "smooth-zoom-supported=false;video-frame-format=yuv420sp;"
            + "video-size=1280x720;video-size-values=1920x1080,1280x720,640x480;"
            + "video-snapshot-supported=false;video-stabilization-supported=false;"
            + "whitebalance=auto;whitebalance-values=auto,incandescent,fluorescent,daylight,cloudy-daylight;"
            + "zoom=0;zoom-ratios=100;zoom-supported=false";

    private final Binder binder = new Binder();
    private final ICameraService service;

    private SdCameraService() {
        service = (ICameraService) Proxy.newProxyInstance(
                ICameraService.class.getClassLoader(),
                new Class<?>[]{ICameraService.class}, this);
        binder.attachInterface(service, "android.hardware.ICameraService");
    }

    public static IBinder binder() { return INSTANCE.binder; }

    private static int cameraCount() {
        try {
            if (!SdCamera.available()) return 0;
            return Math.max(0, Camera.getNumberOfCameras());
        } catch (Throwable ignored) {
            return 0;
        }
    }

    private static CameraInfo readCameraInfo(int cameraId) {
        CameraInfo out = new CameraInfo();
        out.info = new Camera.CameraInfo();
        try {
            Camera.getCameraInfo(cameraId, out.info);
        } catch (Throwable ignored) {
            out.info.facing = (cameraId == 1) ? Camera.CameraInfo.CAMERA_FACING_FRONT
                    : Camera.CameraInfo.CAMERA_FACING_BACK;
            out.info.orientation = (cameraId == 1) ? 270 : 90;
        }
        return out;
    }

    private static final String PARAMS_CACHE_PREFIX = "sdcam-params-v1|";
    private static volatile String cachedBootStamp;

    private static String bootStamp() {
        String existing = cachedBootStamp;
        if (existing != null) return existing;
        String bootId = "";
        try (BufferedReader br = new BufferedReader(
                new InputStreamReader(new FileInputStream("/proc/sys/kernel/random/boot_id"), "UTF-8"))) {
            String line = br.readLine();
            if (line != null) bootId = line.trim();
        } catch (Throwable ignored) {
            return "";
        }
        if (bootId.isEmpty()) return "";
        File lib = new File("/usr/lib64/libgstdroid-1.0.so.0");
        if (!lib.isFile()) lib = new File("/usr/lib/libgstdroid-1.0.so.0");
        if (!lib.isFile()) return "";
        String stamp = PARAMS_CACHE_PREFIX + bootId + "|" + lib.length() + "|" + lib.lastModified();
        cachedBootStamp = stamp;
        return stamp;
    }

    private static File paramsCacheFile(int cameraId) {
        if (SdApkPackage.DATA == null || SdApkPackage.DATA.isEmpty()) return null;
        return new File(SdApkPackage.DATA, "cache/sd-camera-params-" + cameraId + ".cache");
    }

    private static String loadCachedParamsFromDisk(int cameraId) {
        String stamp = bootStamp();
        if (stamp.isEmpty() || !SdCamera.available()) return null;
        File f = paramsCacheFile(cameraId);
        if (f == null || !f.isFile() || f.length() <= stamp.length() || f.length() > 65536) return null;
        try (BufferedReader br = new BufferedReader(
                new InputStreamReader(new FileInputStream(f), "UTF-8"))) {
            String header = br.readLine();
            if (!stamp.equals(header)) return null;
            String flat = br.readLine();
            if (flat != null && flat.contains("preview-size")) return flat;
        } catch (Throwable ignored) {
        }
        return null;
    }

    private static void saveCachedParamsToDisk(int cameraId, String flat) {
        String stamp = bootStamp();
        if (stamp.isEmpty() || flat == null || flat.isEmpty() || flat.indexOf('\n') >= 0 || flat.indexOf('\r') >= 0) return;
        File f = paramsCacheFile(cameraId);
        if (f == null) return;
        File dir = f.getParentFile();
        if (dir == null || (!dir.isDirectory() && !dir.mkdirs())) return;
        File tmp = new File(dir, ".sd-camera-params-" + cameraId + "-" + android.os.Process.myPid() + "-" + android.os.Process.myTid() + ".tmp");
        try {
            try (FileOutputStream out = new FileOutputStream(tmp)) {
                out.write((stamp + "\n" + flat + "\n").getBytes("UTF-8"));
            }
            if (!tmp.renameTo(f)) {
                tmp.delete();
            }
        } catch (Throwable ignored) {
            tmp.delete();
        }
    }

    private static String legacyParametersFor(int cameraId) {
        String cached = CACHED_LEGACY_PARAMS.get(Integer.valueOf(cameraId));
        if (cached != null && !cached.isEmpty()) return cached;
        String disk = loadCachedParamsFromDisk(cameraId);
        if (disk != null) {
            CACHED_LEGACY_PARAMS.put(Integer.valueOf(cameraId), disk);
            return disk;
        }
        Camera cam = null;
        try {
            cam = Camera.open(cameraId);
            if (cam != null) {
                String flat = cam.getParameters().flatten();
                if (flat != null && !flat.isEmpty()) {
                    CACHED_LEGACY_PARAMS.put(Integer.valueOf(cameraId), flat);
                    saveCachedParamsToDisk(cameraId, flat);
                    return flat;
                }
            }
        } catch (Throwable ignored) {
            // Permission may not yet be granted when querying characteristics.
        } finally {
            if (cam != null) {
                try { cam.release(); } catch (Throwable ignored) {}
            }
        }
        return FALLBACK_LEGACY_PARAMS;
    }

    @Override public Object invoke(Object proxy, Method method, Object[] args) throws Throwable {
        String n = method.getName();
        if ("asBinder".equals(n)) return binder;
        if ("toString".equals(n)) return "SailDroid Camera2 LEGACY ICameraService";
        if ("hashCode".equals(n)) return System.identityHashCode(proxy);
        if ("equals".equals(n)) return proxy == args[0];

        if ("getNumberOfCameras".equals(n)) {
            return Integer.valueOf(cameraCount());
        }
        if ("addListener".equals(n)) {
            int count = cameraCount();
            CameraStatus[] statuses = new CameraStatus[count];
            for (int i = 0; i < count; i++) {
                CameraStatus st = new CameraStatus();
                st.cameraId = Integer.toString(i);
                st.status = 1; // ICameraServiceListener.STATUS_PRESENT
                statuses[i] = st;
            }
            return statuses;
        }
        if ("removeListener".equals(n) || "notifySystemEvent".equals(n) || "setTorchMode".equals(n)) {
            return null;
        }
        if ("getCameraInfo".equals(n)) {
            int id = (args != null && args.length > 0 && args[0] instanceof Integer)
                    ? ((Integer) args[0]).intValue() : 0;
            return readCameraInfo(id);
        }
        if ("supportsCameraApi".equals(n)) {
            int apiVer = (args != null && args.length > 1 && args[1] instanceof Integer)
                    ? ((Integer) args[1]).intValue() : ICameraService.API_VERSION_2;
            // Route Camera2 clients through AOSP's built-in LEGACY shim (CameraDeviceUserShim).
            return Boolean.valueOf(apiVer == ICameraService.API_VERSION_1);
        }
        if ("getLegacyParameters".equals(n)) {
            int id = (args != null && args.length > 0 && args[0] instanceof Integer)
                    ? ((Integer) args[0]).intValue() : 0;
            return legacyParametersFor(id);
        }
        if ("getCameraVendorTagDescriptor".equals(n) || "getCameraVendorTagCache".equals(n)) {
            return null;
        }
        if ("getCameraCharacteristics".equals(n)) {
            throw new RemoteException("Camera2 LEGACY device uses getLegacyParameters");
        }
        if ("connectDevice".equals(n) || "connect".equals(n) || "connectLegacy".equals(n)) {
            throw new RemoteException("Camera2 LEGACY device connects via CameraDeviceUserShim");
        }
        return method.getReturnType() == Boolean.TYPE ? Boolean.FALSE
                : method.getReturnType() == Integer.TYPE ? Integer.valueOf(0) : null;
    }
}
