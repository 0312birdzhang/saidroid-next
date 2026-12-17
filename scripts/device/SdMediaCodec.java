/** Live runtime-probed hardware/software MediaCodec bridge backed by Sailfish GStreamer (gst-droid -> v4l2 -> software). */
public final class SdMediaCodec {
    private static volatile boolean loaded;

    private SdMediaCodec() {}

    private static native String nativeProbeSummary();
    private static native void nativeOnInputFrameAvailable(long token);

    private static synchronized void ensureLoaded() {
        if (loaded) return;
        String root = System.getenv("ANDROID_ROOT");
        if (root != null && !root.isEmpty()) {
            System.load(root + "/lib/libsdmediaplayer-host.so");
            loaded = true;
        }
    }

    public static String probeSummary() {
        try {
            ensureLoaded();
            if (!loaded) return "";
            String out = nativeProbeSummary();
            return out != null ? out : "";
        } catch (Throwable ignored) {
            return "";
        }
    }

    /**
     * Detached SurfaceTexture-backed producer Surface for MediaCodec/AMediaCodec
     * createInputSurface(). No graphics objects are created in {@code <clinit>}.
     */
    public static final class InputSurfaceBridge
            implements android.graphics.SurfaceTexture.OnFrameAvailableListener {
        public final android.graphics.SurfaceTexture texture;
        public final android.view.Surface surface;
        private final android.os.HandlerThread thread;
        private final android.os.Handler handler;
        private final long token;
        private volatile boolean attached;
        private volatile boolean released;

        InputSurfaceBridge(long token, int width, int height) {
            this.token = token;
            this.thread = new android.os.HandlerThread("sd-enc-input");
            this.thread.setDaemon(true);
            this.thread.start();
            this.handler = new android.os.Handler(this.thread.getLooper());
            android.graphics.SurfaceTexture st = new android.graphics.SurfaceTexture(false);
            st.setDefaultBufferSize(Math.max(1, width), Math.max(1, height));
            st.setOnFrameAvailableListener(this, this.handler);
            this.texture = st;
            this.surface = new android.view.Surface(st);
        }

        @Override
        public void onFrameAvailable(android.graphics.SurfaceTexture surfaceTexture) {
            if (released || token == 0L) return;
            try {
                nativeOnInputFrameAvailable(token);
            } catch (Throwable ignored) {
            }
        }

        public boolean attach(int texName) {
            if (released) return false;
            try {
                if (!attached) {
                    texture.attachToGLContext(texName);
                    attached = true;
                }
                return true;
            } catch (Throwable ignored) {
                return false;
            }
        }

        public void detach() {
            if (!attached || released) return;
            try {
                texture.detachFromGLContext();
            } catch (Throwable ignored) {
            } finally {
                attached = false;
            }
        }

        public long updateAndGetMatrix(float[] outMatrix) {
            if (released || !attached) return -1L;
            try {
                texture.updateTexImage();
                if (outMatrix != null && outMatrix.length >= 16) {
                    texture.getTransformMatrix(outMatrix);
                }
                return texture.getTimestamp();
            } catch (Throwable ignored) {
                return -1L;
            }
        }

        public void setDefaultBufferSize(int width, int height) {
            if (released) return;
            try {
                texture.setDefaultBufferSize(Math.max(1, width), Math.max(1, height));
            } catch (Throwable ignored) {
            }
        }

        public void syncHandler() {
            if (released || Thread.currentThread() == thread) return;
            final java.util.concurrent.CountDownLatch latch = new java.util.concurrent.CountDownLatch(1);
            try {
                if (handler.post(new Runnable() {
                    @Override public void run() { latch.countDown(); }
                })) {
                    latch.await(150L, java.util.concurrent.TimeUnit.MILLISECONDS);
                }
            } catch (Throwable ignored) {
            }
        }

        public void release(boolean releaseSurface) {
            released = true;
            try {
                texture.setOnFrameAvailableListener(null);
            } catch (Throwable ignored) {
            }
            if (releaseSurface) {
                try {
                    surface.release();
                } catch (Throwable ignored) {
                }
            }
            try {
                texture.release();
            } catch (Throwable ignored) {
            }
            try {
                thread.quitSafely();
            } catch (Throwable ignored) {
            }
        }
    }

    public static InputSurfaceBridge createInputSurface(long token, int width, int height) {
        try {
            return new InputSurfaceBridge(token, width, height);
        } catch (Throwable ignored) {
            return null;
        }
    }
}
