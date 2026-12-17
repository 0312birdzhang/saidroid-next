import android.content.Intent;
import android.content.pm.ActivityInfo;

/**
 * Android-9-faithful policy deciding whether a cross-process Activity inside
 * the same application package belongs inside the caller's Sailfish OS task
 * window (embedded) or warrants its own independent Sailfish OS window/card.
 */
final class SdTaskPolicy {
    private SdTaskPolicy() {}

    /**
     * Normalize an Activity taskAffinity the same way AOSP compares affinities.
     * Note: PackageParser expands an omitted android:taskAffinity to the
     * package name, whereas an explicit android:taskAffinity="" becomes null
     * (meaning "no affinity with any task").
     */
    static String normalizeAffinity(String packageName, String rawAffinity) {
        if (rawAffinity == null || rawAffinity.isEmpty()) {
            return null;
        }
        String pkg = packageName != null ? packageName : "";
        if ((rawAffinity.startsWith(".") || rawAffinity.startsWith(":")) && !pkg.isEmpty()) {
            return pkg + rawAffinity;
        }
        return rawAffinity;
    }

    static String effectiveCallerAffinity(String packageName, String callerAffinity) {
        String norm = normalizeAffinity(packageName, callerAffinity);
        if (norm != null) {
            return norm;
        }
        return (packageName != null && !packageName.isEmpty()) ? packageName : null;
    }

    /**
     * Returns true when {@code target} should be hosted in an independent
     * Sailfish OS application window/Switcher card (matching real Android
     * multi-window, document-centric, or distinct-taskAffinity Recents tasks).
     * Returns false when it must stay embedded inside the caller's window.
     */
    static boolean shouldLaunchIndependent(Intent intent,
                                           ActivityInfo target,
                                           String callerPackage,
                                           String callerTaskAffinity,
                                           boolean callerHasStack,
                                           boolean forResult) {
        if (target == null) {
            return false;
        }
        int flags = intent != null ? intent.getFlags() : 0;

        // Cold-start redirect from an empty launcher host (e.g. Yingyongbao's
        // SplashActivity in :daemon) is the root of the already-opened window.
        if (!callerHasStack) {
            return false;
        }

        // Explicit Android split-screen / adjacent multi-window request always
        // opens as its own standalone Sailfish OS window.
        if ((flags & Intent.FLAG_ACTIVITY_LAUNCH_ADJACENT) != 0) {
            return true;
        }

        // Activities excluded from Recents must never spawn a separate Sailfish
        // Switcher card (helpers, daemon/push trampolines, pay/auth overlays,
        // QQ :tool QQBrowserActivity, etc.).
        if ((target.flags & ActivityInfo.FLAG_EXCLUDE_FROM_RECENTS) != 0
                || (flags & Intent.FLAG_ACTIVITY_EXCLUDE_FROM_RECENTS) != 0) {
            return false;
        }

        // Explicit document-centric launch modes create separate Recents tasks
        // unless disabled by DOCUMENT_LAUNCH_NEVER.
        int docMode = target.documentLaunchMode;
        if (docMode != ActivityInfo.DOCUMENT_LAUNCH_NEVER) {
            boolean newDocFlag = (flags & Intent.FLAG_ACTIVITY_NEW_DOCUMENT) != 0;
            boolean docManifest = docMode == ActivityInfo.DOCUMENT_LAUNCH_INTO_EXISTING
                    || docMode == ActivityInfo.DOCUMENT_LAUNCH_ALWAYS;
            if (newDocFlag || docManifest) {
                return true;
            }
        }

        boolean newTask = (flags & Intent.FLAG_ACTIVITY_NEW_TASK) != 0;
        boolean multipleTask = (flags & Intent.FLAG_ACTIVITY_MULTIPLE_TASK) != 0;
        boolean singleTask = target.launchMode == ActivityInfo.LAUNCH_SINGLE_TASK;
        boolean singleInstance = target.launchMode == ActivityInfo.LAUNCH_SINGLE_INSTANCE;

        // AOSP explicitly creates a brand-new task when NEW_TASK|MULTIPLE_TASK
        // is requested (e.g. "open in new window").
        if (newTask && multipleTask && !forResult) {
            return true;
        }

        // startActivityForResult with standard/singleTop stays in caller's task.
        if (forResult && !singleTask && !singleInstance) {
            return false;
        }

        // Explicit empty taskAffinity (null or "") means no independent task
        // identity (typical for transient helper/dialog/restart Activities).
        String pkg = target.packageName != null ? target.packageName : callerPackage;
        String targetAffinity = normalizeAffinity(pkg, target.taskAffinity);
        if (targetAffinity == null) {
            return false;
        }

        String callerAffinity = effectiveCallerAffinity(callerPackage != null ? callerPackage : pkg,
                callerTaskAffinity);
        boolean distinctAffinity = callerAffinity != null && !targetAffinity.equals(callerAffinity);

        // Real Android multi-task Activities (e.g. WeChat AppBrandUI, QQ
        // AppBrandUI1/MiniActivity1/WxaContainerMultiTaskActivity0, Alipay
        // XRiverLite1, Douyin/Hongguo MiniGameActivity0/MiniAppUIX0, Bilibili
        // AppContainerActivity0) declare a distinct taskAffinity and launch via
        // singleTask/singleInstance or FLAG_ACTIVITY_NEW_TASK.
        return distinctAffinity && (singleTask || singleInstance || newTask) && !forResult;
    }

    static boolean isExcludedFromRecents(Intent intent, ActivityInfo target) {
        if (target != null && (target.flags & ActivityInfo.FLAG_EXCLUDE_FROM_RECENTS) != 0) {
            return true;
        }
        return intent != null && (intent.getFlags() & Intent.FLAG_ACTIVITY_EXCLUDE_FROM_RECENTS) != 0;
    }
}
