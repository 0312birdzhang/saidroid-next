/** Android Camera1 access backed by the phone's isolated droidmedia helper. */
public final class SdCamera {
    private static volatile boolean installed;
    private static volatile SdAppPermissions cachedPerms;
    private static native void nativeInstall();
    private static native int nativeCount();
    private static native void nativeSetCachePath(String path);
    private static native void nativeWarmHelper();

    public static synchronized void install() {
        if (installed) return;
        System.load(System.getenv("ANDROID_ROOT") + "/lib/libsdcamera-host.so");
        nativeInstall();
        try {
            if (SdApkPackage.DATA != null && !SdApkPackage.DATA.isEmpty()) {
                java.io.File cacheDir = new java.io.File(SdApkPackage.DATA, "cache");
                if (cacheDir.isDirectory() || cacheDir.mkdirs()) {
                    nativeSetCachePath(new java.io.File(cacheDir, "sd-camera-metadata.cache").getPath());
                }
            }
        } catch (Throwable ignored) {
        }
        SdCameraAppOps.install();
        SdCameraPolicy.install();
        installed = true;
        try {
            final SdAppPermissions perms = permissions();
            if (perms != null && perms.canRequest("android.permission.CAMERA")) {
                final boolean activityProcess = System.getProperty("saidroid.activity") != null;
                Thread warmup = new Thread(new Runnable() {
                    @Override public void run() {
                        try {
                            int count = nativeCount();
                            if (count > 0 && activityProcess && perms.holds("android.permission.CAMERA")) {
                                nativeWarmHelper();
                            }
                        } catch (Throwable ignored) {
                        }
                    }
                }, "SailDroid camera metadata warmup");
                warmup.setDaemon(true);
                warmup.start();
            }
        } catch (Throwable ignored) {
        }
    }

    private static SdAppPermissions permissions() throws Exception {
        SdAppPermissions p = cachedPerms;
        if (p != null) return p;
        p = new SdAppPermissions(SdApkPackage.APK, SdApkPackage.NAME);
        cachedPerms = p;
        return p;
    }

    public static boolean available() {
        return installed && nativeCount() > 0;
    }

    public static void enforceAccess() {
        try {
            if (!permissions().holds("android.permission.CAMERA")) {
                throw new SecurityException("Camera access requires explicit application permission");
            }
        } catch (SecurityException failure) {
            throw failure;
        } catch (Exception failure) {
            throw new IllegalStateException("Cannot verify camera permission", failure);
        }
    }
}
