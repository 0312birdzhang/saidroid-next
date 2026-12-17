#!/usr/bin/env python3
"""Exercise multi-process getRunningAppProcesses across AMS, SdRemoteServices, and SdServiceEndpoint."""

import argparse
import os
from pathlib import Path
import subprocess
import tempfile


BINDER = r"""
package android.os;

import java.io.FileDescriptor;

public class Binder implements IBinder {
    public static volatile int callingUid = 100000;
    private IInterface owner;
    private String descriptor;

    public static int getCallingUid() { return callingUid; }
    public static int getCallingPid() { return Process.myPid(); }

    public Binder() {}
    public void attachInterface(IInterface value, String name) {
        owner = value;
        descriptor = name;
    }
    public String getInterfaceDescriptor() { return descriptor; }
    public boolean pingBinder() { return true; }
    public boolean isBinderAlive() { return true; }
    public IInterface queryLocalInterface(String name) {
        return name != null && name.equals(descriptor) ? owner : null;
    }
    public void dump(FileDescriptor fd, String[] args) {}
    public void dumpAsync(FileDescriptor fd, String[] args) {}
    public void shellCommand(FileDescriptor in, FileDescriptor out, FileDescriptor err,
            String[] args, ShellCallback cb, ResultReceiver rr) {}
    public boolean transact(int code, Parcel data, Parcel reply, int flags) throws RemoteException {
        if (data != null) data.setDataPosition(0);
        boolean ok = onTransact(code, data, reply, flags);
        if (reply != null) reply.setDataPosition(0);
        return ok;
    }
    protected boolean onTransact(int code, Parcel data, Parcel reply, int flags) throws RemoteException {
        return false;
    }
    public void linkToDeath(DeathRecipient recipient, int flags) {}
    public boolean unlinkToDeath(DeathRecipient recipient, int flags) { return true; }
}
"""

PARCEL = r"""
package android.os;

import java.util.ArrayList;

public final class Parcel {
    private final ArrayList<Object> items = new ArrayList<Object>();
    private int pos = 0;

    public static Parcel obtain() { return new Parcel(); }
    public void recycle() { items.clear(); pos = 0; }
    public void setDataPosition(int p) { pos = p; }
    public int dataAvail() { return items.size() - pos; }
    public void writeInterfaceToken(String desc) { items.add(desc); }
    public void enforceInterface(String desc) {
        String actual = (String) items.get(pos++);
        if (!desc.equals(actual)) throw new SecurityException("Interface mismatch: " + actual);
    }
    public void writeNoException() { items.add(Integer.valueOf(0)); }
    public void readException() {
        int code = readInt();
        if (code != 0) throw new RuntimeException("Remote exception code=" + code);
    }
    public void writeInt(int v) { items.add(Integer.valueOf(v)); }
    public int readInt() { return ((Integer) items.get(pos++)).intValue(); }
    public void writeLong(long v) { items.add(Long.valueOf(v)); }
    public long readLong() { return ((Long) items.get(pos++)).longValue(); }
    public void writeString(String s) { items.add(s); }
    public String readString() { return (String) items.get(pos++); }
    public void writeStringArray(String[] a) { items.add(a == null ? null : a.clone()); }
    public String[] createStringArray() {
        String[] a = (String[]) items.get(pos++);
        return a == null ? null : a.clone();
    }
    public String[] readStringArray() { return createStringArray(); }
    public void writeStrongBinder(IBinder b) { items.add(b); }
    public IBinder readStrongBinder() { return (IBinder) items.get(pos++); }
}
"""

PROCESS = r"""
package android.os;

public final class Process {
    public static int myPid() { return 4201; }
    public static int myUid() { return 100000; }
}
"""

ACTIVITY_MANAGER = r"""
package android.app;

import android.os.IInterface;
import android.os.RemoteException;
import java.util.List;

public interface IActivityManager extends IInterface {
    List<ActivityManager.RunningAppProcessInfo> getRunningAppProcesses() throws RemoteException;
}
"""

SERVICE_MANAGER = r"""
package android.os;

public interface IServiceManager extends IInterface {
    IBinder getService(String name) throws RemoteException;
    IBinder checkService(String name) throws RemoteException;
    void addService(String name, IBinder service, boolean allowIsolated, int dumpFlags) throws RemoteException;
    String[] listServices(int dumpFlags) throws RemoteException;
}
"""

APK_PACKAGE = r"""
public final class SdApkPackage {
    public static String NAME = "org.saildroid.demo";
    private static String proc = "org.saildroid.demo";
    public static String processName() { return proc; }
    public static void setProcessName(String p) { proc = p; }
}
"""

KERNEL = r"""
import android.os.IServiceManager;

public final class SdKernelServices {
    public static volatile boolean connected;
    public static volatile IServiceManager mockRegistry;
    public static boolean enabled() { return connected; }
    public static IServiceManager registry() {
        if (!connected) throw new IllegalStateException("Disabled");
        return mockRegistry;
    }
    public static String processName(String packageName, String process) {
        return "saidroid.process." + packageName + "." + Integer.toHexString(process.hashCode());
    }
}
"""

PROBE = r"""
import android.app.ActivityManager;
import android.app.IActivityManager;
import android.content.pm.ApplicationInfo;
import android.os.Binder;
import android.os.DeadObjectException;
import android.os.IBinder;
import android.os.IServiceManager;
import android.os.Parcel;
import android.os.RemoteException;
import java.lang.reflect.Proxy;
import java.util.ArrayList;
import java.util.HashMap;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Map;
import java.util.concurrent.CountDownLatch;
import java.util.concurrent.TimeUnit;
import java.util.concurrent.atomic.AtomicBoolean;
import java.util.concurrent.atomic.AtomicInteger;

public final class RunningAppProcessesProbe {
    private static final int LIST_BY_PREFIX = 0x5f534450;
    private static final String PKG = "org.saildroid.demo";
    private static int checks;

    private static void require(boolean ok, String msg) {
        if (!ok) throw new AssertionError(msg);
        checks++;
    }

    private static final class FakeSibling extends Binder {
        final String pkg;
        final String proc;
        final int pid;
        final int uid;
        volatile int importance;
        volatile int processState;
        final AtomicBoolean alive = new AtomicBoolean(true);
        final AtomicInteger calls = new AtomicInteger();
        volatile boolean throwDead;
        volatile CountDownLatch stallGate;
        volatile CountDownLatch entered;

        FakeSibling(String pkg, String proc, int pid, int importance, int processState) {
            this.pkg = pkg;
            this.proc = proc;
            this.pid = pid;
            this.uid = 100000;
            this.importance = importance;
            this.processState = processState;
        }

        @Override public boolean isBinderAlive() { return alive.get(); }

        @Override protected boolean onTransact(int code, Parcel data, Parcel reply, int flags)
                throws RemoteException {
            if (code != SdServiceEndpoint.PROCESS_INFO) return false;
            calls.incrementAndGet();
            if (entered != null) entered.countDown();
            CountDownLatch gate = stallGate;
            if (gate != null) {
                try { gate.await(5, TimeUnit.SECONDS); }
                catch (InterruptedException e) { Thread.currentThread().interrupt(); }
            }
            if (throwDead || !alive.get()) throw new DeadObjectException("gone");
            data.enforceInterface(SdServiceEndpoint.DESCRIPTOR);
            String caller = data.readString();
            if (!pkg.equals(caller)) throw new SecurityException("foreign caller " + caller);
            reply.writeNoException();
            reply.writeInt(1);
            ActivityManager.RunningAppProcessInfo info = new ActivityManager.RunningAppProcessInfo();
            info.processName = proc;
            info.pid = pid;
            info.uid = uid;
            info.pkgList = new String[]{pkg};
            info.importance = importance;
            info.processState = processState;
            info.writeToParcel(reply, 0);
            return true;
        }
    }

    private static final class FakeRegistry extends Binder implements IServiceManager {
        final LinkedHashMap<String, IBinder> services = new LinkedHashMap<String, IBinder>();
        volatile boolean supportPrefix = true;
        volatile IBinder lastAdded;

        @Override public IBinder asBinder() { return this; }
        @Override public IBinder getService(String name) { return services.get(name); }
        @Override public IBinder checkService(String name) { return services.get(name); }
        @Override public void addService(String name, IBinder service, boolean iso, int flags) {
            services.put(name, service);
            lastAdded = service;
        }
        @Override public String[] listServices(int flags) {
            return services.keySet().toArray(new String[0]);
        }
        @Override protected boolean onTransact(int code, Parcel data, Parcel reply, int flags) {
            if (code != LIST_BY_PREFIX || !supportPrefix) return false;
            data.enforceInterface("android.os.IServiceManager");
            String prefix = data.readString();
            String exclude = data.readString();
            ArrayList<IBinder> hits = new ArrayList<IBinder>();
            for (Map.Entry<String, IBinder> e : services.entrySet()) {
                if (!e.getKey().startsWith(prefix)) continue;
                if (exclude != null && e.getKey().equals(exclude)) continue;
                hits.add(e.getValue());
            }
            reply.writeInt(hits.size());
            for (IBinder b : hits) reply.writeStrongBinder(b);
            return true;
        }
    }

    private static Map<String, ActivityManager.RunningAppProcessInfo> byName(
            List<ActivityManager.RunningAppProcessInfo> list) {
        HashMap<String, ActivityManager.RunningAppProcessInfo> map =
                new HashMap<String, ActivityManager.RunningAppProcessInfo>();
        for (ActivityManager.RunningAppProcessInfo info : list) {
            require(map.put(info.processName, info) == null, "Duplicate processName: " + info.processName);
        }
        return map;
    }

    private static IActivityManager proxy(SdActivityManagerService ams) {
        return (IActivityManager) Proxy.newProxyInstance(
                IActivityManager.class.getClassLoader(),
                new Class<?>[]{IActivityManager.class}, ams);
    }

    public static void main(String[] args) throws Exception {
        FakeRegistry reg = new FakeRegistry();
        SdKernelServices.mockRegistry = reg;
        SdKernelServices.connected = false;

        SdActivityManagerService ams = new SdActivityManagerService();
        IActivityManager svc = proxy(ams);

        // 1. Unbound -> empty list.
        require(svc.getRunningAppProcesses().isEmpty(), "Unbound AMS must return empty list");

        // 2. SdServiceEndpoint PROCESS_INFO before bindApplication returns 0.
        SdKernelServices.connected = true;
        SdServiceEndpoint.publish();
        IBinder endpoint = reg.lastAdded;
        require(endpoint != null, "Endpoint not published");
        {
            Parcel data = Parcel.obtain(), reply = Parcel.obtain();
            data.writeInterfaceToken(SdServiceEndpoint.DESCRIPTOR);
            data.writeString(PKG);
            require(endpoint.transact(SdServiceEndpoint.PROCESS_INFO, data, reply, 0), "PROCESS_INFO rejected");
            reply.readException();
            require(reply.readInt() == 0, "Unbound endpoint must report 0");
        }

        // 3. Bind application; disabled binder returns only self.
        ApplicationInfo app = new ApplicationInfo();
        app.packageName = PKG;
        app.processName = PKG;
        ams.bindApplication(app);
        SdKernelServices.connected = false;
        List<ActivityManager.RunningAppProcessInfo> selfOnly = svc.getRunningAppProcesses();
        require(selfOnly.size() == 1 && PKG.equals(selfOnly.get(0).processName), "Self-only expected");

        // 4. Endpoint PROCESS_INFO returns real snapshot & rejects foreign caller / UID.
        ams.setActivityResumed(true);
        {
            Parcel data = Parcel.obtain(), reply = Parcel.obtain();
            data.writeInterfaceToken(SdServiceEndpoint.DESCRIPTOR);
            data.writeString(PKG);
            require(endpoint.transact(SdServiceEndpoint.PROCESS_INFO, data, reply, 0), "PROCESS_INFO rejected");
            reply.readException();
            require(reply.readInt() == 1, "Bound endpoint must report 1");
            ActivityManager.RunningAppProcessInfo info =
                    ActivityManager.RunningAppProcessInfo.CREATOR.createFromParcel(reply);
            require(info.pid == 4201 && info.uid == 100000 && PKG.equals(info.processName)
                    && info.pkgList.length == 1 && PKG.equals(info.pkgList[0])
                    && info.importance == ActivityManager.RunningAppProcessInfo.IMPORTANCE_FOREGROUND
                    && info.processState == ActivityManager.PROCESS_STATE_TOP,
                    "Endpoint snapshot mismatch");
        }
        try {
            Parcel data = Parcel.obtain(), reply = Parcel.obtain();
            data.writeInterfaceToken(SdServiceEndpoint.DESCRIPTOR);
            data.writeString("org.saildroid.other");
            endpoint.transact(SdServiceEndpoint.PROCESS_INFO, data, reply, 0);
            throw new AssertionError("Foreign caller accepted");
        } catch (SecurityException expected) { checks++; }
        try {
            Binder.callingUid = 100001;
            Parcel data = Parcel.obtain(), reply = Parcel.obtain();
            data.writeInterfaceToken(SdServiceEndpoint.DESCRIPTOR);
            data.writeString(PKG);
            endpoint.transact(SdServiceEndpoint.PROCESS_INFO, data, reply, 0);
            throw new AssertionError("Foreign UID accepted");
        } catch (SecurityException expected) { checks++; }
        finally { Binder.callingUid = 100000; }

        // 5. Enabled binder with siblings, foreign-prefix app, duplicate self pid, and dead sibling.
        SdKernelServices.connected = true;
        FakeSibling worker0 = new FakeSibling(PKG, PKG + ":worker0", 4202,
                ActivityManager.RunningAppProcessInfo.IMPORTANCE_FOREGROUND,
                ActivityManager.PROCESS_STATE_TOP);
        FakeSibling push = new FakeSibling(PKG, PKG + ":push", 4203,
                ActivityManager.RunningAppProcessInfo.IMPORTANCE_SERVICE,
                ActivityManager.PROCESS_STATE_SERVICE);
        FakeSibling foreign = new FakeSibling(PKG + ".extra", PKG + ".extra", 4204,
                ActivityManager.RunningAppProcessInfo.IMPORTANCE_FOREGROUND,
                ActivityManager.PROCESS_STATE_TOP);
        FakeSibling dupSelf = new FakeSibling(PKG, PKG + ":dup", 4201,
                ActivityManager.RunningAppProcessInfo.IMPORTANCE_SERVICE,
                ActivityManager.PROCESS_STATE_SERVICE);
        FakeSibling dead = new FakeSibling(PKG, PKG + ":dead", 4205,
                ActivityManager.RunningAppProcessInfo.IMPORTANCE_SERVICE,
                ActivityManager.PROCESS_STATE_SERVICE);
        dead.alive.set(false);
        FakeSibling racingDead = new FakeSibling(PKG, PKG + ":racing", 4206,
                ActivityManager.RunningAppProcessInfo.IMPORTANCE_SERVICE,
                ActivityManager.PROCESS_STATE_SERVICE);
        racingDead.throwDead = true;

        String kWorker0 = SdKernelServices.processName(PKG, worker0.proc);
        String kPush = SdKernelServices.processName(PKG, push.proc);
        String kForeign = SdKernelServices.processName(PKG + ".extra", foreign.proc);
        String kDup = SdKernelServices.processName(PKG, dupSelf.proc);
        String kDead = SdKernelServices.processName(PKG, dead.proc);
        String kRacing = SdKernelServices.processName(PKG, racingDead.proc);
        reg.services.put(kWorker0, worker0);
        reg.services.put(kPush, push);
        reg.services.put(kForeign, foreign);
        reg.services.put(kDup, dupSelf);
        reg.services.put(kDead, dead);
        reg.services.put(kRacing, racingDead);

        List<ActivityManager.RunningAppProcessInfo> first = svc.getRunningAppProcesses();
        Map<String, ActivityManager.RunningAppProcessInfo> m1 = byName(first);
        require(m1.size() == 3, "Expected self + worker0 + push, got " + m1.keySet());
        require(m1.get(worker0.proc).pid == 4202
                && m1.get(worker0.proc).importance == ActivityManager.RunningAppProcessInfo.IMPORTANCE_FOREGROUND
                && m1.get(worker0.proc).processState == ActivityManager.PROCESS_STATE_TOP,
                "worker0 metadata mismatch");
        require(m1.get(push.proc).pid == 4203
                && m1.get(push.proc).importance == ActivityManager.RunningAppProcessInfo.IMPORTANCE_SERVICE,
                "push metadata mismatch");
        require(dead.calls.get() == 0, "Dead binder should not be queried");

        // 6. Caller mutation cannot corrupt cache, and immediate re-query uses fresh TTL.
        m1.get(worker0.proc).pkgList[0] = "tampered";
        first.clear();
        int w0Calls = worker0.calls.get();
        Map<String, ActivityManager.RunningAppProcessInfo> m2 = byName(svc.getRunningAppProcesses());
        require(PKG.equals(m2.get(worker0.proc).pkgList[0]), "Cached pkgList was mutated");
        require(worker0.calls.get() == w0Calls, "Expected fresh TTL cache hit for worker0");

        // 7. Removing endpoint from registry immediately hides it even within fresh TTL.
        reg.services.remove(kPush);
        Map<String, ActivityManager.RunningAppProcessInfo> m3 = byName(svc.getRunningAppProcesses());
        require(m3.size() == 2 && !m3.containsKey(push.proc), "Removed sibling still reported");

        // 8. Legacy broker fallback (LIST_BY_PREFIX unsupported) + refreshed importance after TTL.
        reg.supportPrefix = false;
        worker0.importance = ActivityManager.RunningAppProcessInfo.IMPORTANCE_BACKGROUND;
        worker0.processState = ActivityManager.PROCESS_STATE_CACHED_EMPTY;
        Thread.sleep(130);
        Map<String, ActivityManager.RunningAppProcessInfo> m4 = byName(svc.getRunningAppProcesses());
        require(m4.size() == 2
                && m4.get(worker0.proc).importance == ActivityManager.RunningAppProcessInfo.IMPORTANCE_BACKGROUND
                && m4.get(worker0.proc).processState == ActivityManager.PROCESS_STATE_CACHED_EMPTY,
                "Legacy fallback or refreshed state mismatch");
        require(worker0.calls.get() == w0Calls + 1, "Expected exactly 1 refresh call after TTL");

        // 9. Stalled cached sibling returns cached fallback within budget and deduplicates in-flight call.
        reg.supportPrefix = true;
        CountDownLatch gate = new CountDownLatch(1);
        CountDownLatch entered = new CountDownLatch(1);
        worker0.stallGate = gate;
        worker0.entered = entered;
        Thread.sleep(130);
        int beforeStall = worker0.calls.get();
        long t0 = System.nanoTime();
        Map<String, ActivityManager.RunningAppProcessInfo> m5 = byName(svc.getRunningAppProcesses());
        long elapsedMs = (System.nanoTime() - t0) / 1_000_000L;
        require(m5.containsKey(worker0.proc), "Stalled cached sibling missing");
        require(elapsedMs < 800, "Stalled refresh exceeded budget: " + elapsedMs + "ms");
        require(entered.await(1, TimeUnit.SECONDS), "Stalled refresh did not invoke endpoint");
        // Second call while still stalled must reuse the single in-flight future.
        Map<String, ActivityManager.RunningAppProcessInfo> m6 = byName(svc.getRunningAppProcesses());
        require(m6.containsKey(worker0.proc), "Second stalled call dropped sibling");
        require(worker0.calls.get() == beforeStall + 1,
                "Expected single deduplicated in-flight query, got " + (worker0.calls.get() - beforeStall));
        gate.countDown();

        // 10. reportActivityResumed keeps per-Activity importance accurate; invalidateProcessCache
        //     bypasses the fresh TTL immediately; PROCESS_STATE_SYNC rejects foreign callers.
        Binder actTok = new Binder();
        android.content.pm.ActivityInfo ai = new android.content.pm.ActivityInfo();
        ai.packageName = PKG;
        ai.name = PKG + ".Main";
        ams.registerActivity(actTok, ai, new android.content.Intent("test.main"), 0);
        ams.reportActivityResumed(actTok, true);
        require(SdActivityManagerService.currentSnapshot().importance
                == ActivityManager.RunningAppProcessInfo.IMPORTANCE_FOREGROUND,
                "reportActivityResumed(true) must report IMPORTANCE_FOREGROUND");
        ams.reportActivityResumed(new Binder(), false);
        require(SdActivityManagerService.currentSnapshot().importance
                == ActivityManager.RunningAppProcessInfo.IMPORTANCE_FOREGROUND,
                "Unknown token must be ignored by reportActivityResumed");
        ams.reportActivityResumed(actTok, false);
        require(SdActivityManagerService.currentSnapshot().importance
                == ActivityManager.RunningAppProcessInfo.IMPORTANCE_BACKGROUND,
                "reportActivityResumed(false) must report IMPORTANCE_BACKGROUND");
        ams.reportActivityResumed(actTok, true);
        Thread.sleep(50);
        Map<String, ActivityManager.RunningAppProcessInfo> preInv = byName(svc.getRunningAppProcesses());
        require(preInv.containsKey(worker0.proc), "worker0 missing before invalidation");
        int callsBeforeInv = worker0.calls.get();
        worker0.importance = ActivityManager.RunningAppProcessInfo.IMPORTANCE_FOREGROUND;
        worker0.processState = ActivityManager.PROCESS_STATE_TOP;
        SdRemoteServices.invalidateProcessCache();
        Map<String, ActivityManager.RunningAppProcessInfo> postInv = byName(svc.getRunningAppProcesses());
        require(worker0.calls.get() == callsBeforeInv + 1
                && postInv.get(worker0.proc).importance == ActivityManager.RunningAppProcessInfo.IMPORTANCE_FOREGROUND,
                "invalidateProcessCache must refresh immediately inside fresh TTL");
        try {
            Parcel data = Parcel.obtain(), reply = Parcel.obtain();
            data.writeInterfaceToken(SdServiceEndpoint.DESCRIPTOR);
            data.writeString("org.foreign.app");
            data.writeInt(0);
            endpoint.transact(SdServiceEndpoint.PROCESS_STATE_SYNC, data, reply, 0);
            throw new AssertionError("Foreign PROCESS_STATE_SYNC accepted");
        } catch (SecurityException expected) {}

        System.out.println("RUNNING_APP_PROCESSES=passed|checks=" + checks + "|stalled_ms=" + elapsedMs + "|invalidation=true");
        System.exit(0);
    }
}
"""


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--framework", type=Path, required=True)
    parser.add_argument("--classes", type=Path, action="append", required=True)
    arguments = parser.parse_args()
    device_dir = Path(__file__).resolve().parents[1]
    with tempfile.TemporaryDirectory(prefix="saildroid-running-procs-") as temporary:
        work = Path(temporary)
        classes = work / "classes"
        classes.mkdir()
        retained = os.pathsep.join(map(str, [arguments.framework, *arguments.classes]))
        subprocess.run(
            ["javac", "--release", "8", "-encoding", "UTF-8", "-nowarn",
             "-sourcepath", "", "-cp", retained, "-d", str(classes),
             str(device_dir / "SdServiceEndpoint.java"),
             str(device_dir / "SdRemoteServices.java"),
             str(device_dir / "SdActivityManagerService.java")],
            check=True,
        )
        sources = {
            "android/os/Binder.java": BINDER,
            "android/os/Parcel.java": PARCEL,
            "android/os/Process.java": PROCESS,
            "android/os/IServiceManager.java": SERVICE_MANAGER,
            "android/app/IActivityManager.java": ACTIVITY_MANAGER,
            "SdApkPackage.java": APK_PACKAGE,
            "SdKernelServices.java": KERNEL,
            "RunningAppProcessesProbe.java": PROBE,
        }
        paths = []
        for name, contents in sources.items():
            path = work / name
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text(contents, encoding="utf-8", newline="\n")
            paths.append(str(path))
        classpath = str(classes) + os.pathsep + retained
        subprocess.run(
            ["javac", "--release", "8", "-encoding", "UTF-8", "-nowarn",
             "-sourcepath", "", "-cp", classpath, "-d", str(classes), *paths],
            check=True,
        )
        subprocess.run(
            ["java", "-cp", classpath, "RunningAppProcessesProbe"],
            check=True,
        )


if __name__ == "__main__":
    main()
