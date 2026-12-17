import android.os.IBinder;
import android.os.RemoteException;
import android.os.SystemClock;
import java.util.concurrent.atomic.AtomicBoolean;

public final class SdProcessStartup {
    public static final long TIMEOUT_MS = 120000;
    private SdProcessStartup() {}

    public static IBinder awaitEndpoint(String name, String failure) throws RemoteException, InterruptedException {
        return awaitEndpoint(name, failure, null);
    }

    public static IBinder awaitEndpoint(String name, String failure, AtomicBoolean cancelled) throws RemoteException, InterruptedException {
        long start = SystemClock.uptimeMillis();
        long sleepMs = 2;
        while (true) {
            if (cancelled != null && cancelled.get()) return null;
            IBinder endpoint = SdKernelServices.registry().checkService(name);
            if (endpoint != null && endpoint.isBinderAlive()) return endpoint;
            long elapsed = SystemClock.uptimeMillis() - start;
            if (elapsed >= TIMEOUT_MS) throw new IllegalStateException(failure);
            long remaining = TIMEOUT_MS - elapsed;
            Thread.sleep(Math.min(sleepMs, remaining));
            if (sleepMs < 100) {
                sleepMs = Math.min(100, sleepMs * 2);
            }
        }
    }
}
