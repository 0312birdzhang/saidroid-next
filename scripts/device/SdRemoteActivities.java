import android.content.Intent;
import android.content.pm.ActivityInfo;
import android.os.*;
import java.util.HashMap;
import java.util.concurrent.*;
import java.util.concurrent.atomic.AtomicBoolean;
import java.util.concurrent.atomic.AtomicInteger;

/** Declared Activity processes communicate through the private kernel Binder. */
public final class SdRemoteActivities {
    static final String CALLBACK="org.saildroid.process.ActivityResult";
    static final int READY=1,RESULT=2,BACKGROUND=3,COVER=4,MOVE_TASK_TO_BACK=5;
    private static ExecutorService newDaemonPool(int maxThreads,final String prefix,int queueCap){
        final AtomicInteger seq=new AtomicInteger();
        BlockingQueue<Runnable> q=queueCap>0?new LinkedBlockingQueue<Runnable>(queueCap):new LinkedBlockingQueue<Runnable>();
        ThreadPoolExecutor pool=new ThreadPoolExecutor(maxThreads,maxThreads,30L,TimeUnit.SECONDS,q,new ThreadFactory(){
            public Thread newThread(Runnable r){
                Thread t=new Thread(r,prefix+"-"+seq.incrementAndGet());
                t.setDaemon(true);
                return t;
            }
        });
        pool.allowCoreThreadTimeOut(true);
        return pool;
    }
    private static final ExecutorService startWorkers=newDaemonPool(6,"SdRemoteAct-Start",0);
    private static final ExecutorService probeWorkers=newDaemonPool(4,"SdRemoteAct-Probe",32);
    private static final ExecutorService controlWorkers=newDaemonPool(4,"SdRemoteAct-Ctrl",0);
    private static final ScheduledExecutorService probeTimer=Executors.newSingleThreadScheduledExecutor(new ThreadFactory(){
        public Thread newThread(Runnable r){
            Thread t=new Thread(r,"SdRemoteAct-Timer");
            t.setDaemon(true);
            return t;
        }
    });
    private static final HashMap<String,Object> starters=new HashMap<String,Object>();
    public interface Lifecycle {
        void ready(boolean opaque);
        default void ready(boolean opaque,boolean embedded){ready(opaque);}
        default void dispatched(){}
        void finished(int code,Intent data,boolean foreground);
        void backgrounded();
        void failed(String type);
        void cover(int width,int height,boolean opaque,ParcelFileDescriptor pfd);
        void moveTaskToBack();
    }
    static final long PROCESS_PROGRESS_MIN_DELTA=2L;
    public interface ProbeCallback {
        void onResult(boolean responsive,boolean transportTimeout);
        default void onResult(boolean responsive,boolean transportTimeout,boolean progressed){
            onResult(responsive,transportTimeout);
        }
    }
    private static volatile Handler mainHandler;
    private static boolean post(Runnable runnable){
        Handler h=mainHandler;
        if(h==null){
            Looper main=Looper.getMainLooper();
            if(main==null)return false;
            h=new Handler(main);
            mainHandler=h;
        }
        Message message=Message.obtain(h,runnable);
        message.setAsynchronous(true);
        return h.sendMessage(message);
    }
    private static final class Callback extends Binder {
        final Lifecycle lifecycle;
        final AtomicBoolean complete=new AtomicBoolean();
        volatile IBinder endpoint;
        volatile int targetPid=-1;
        volatile String targetStartTicks;
        volatile long lastProgressSample=-1L;
        volatile String targetProcess;
        volatile IBinder.DeathRecipient deathRecipient;
        Callback(Lifecycle lifecycle){this.lifecycle=lifecycle;attachInterface(null,CALLBACK);}
        void attachTarget(IBinder ep,String proc,IBinder.DeathRecipient dr){this.endpoint=ep;this.targetProcess=proc;this.deathRecipient=dr;}
        void unlinkDeath(){
            IBinder ep=this.endpoint;IBinder.DeathRecipient dr=this.deathRecipient;this.deathRecipient=null;
            if(ep!=null&&dr!=null){try{ep.unlinkToDeath(dr,0);}catch(RuntimeException ignored){}}
        }
        void failed(final String type){if(complete.compareAndSet(false,true)){unlinkDeath();post(new Runnable(){public void run(){lifecycle.failed(type);}});}}
        @Override protected boolean onTransact(int code,Parcel data,Parcel reply,int flags)throws RemoteException{
            if(code==INTERFACE_TRANSACTION){reply.writeString(CALLBACK);return true;}
            if(code<READY||code>MOVE_TASK_TO_BACK)return super.onTransact(code,data,reply,flags);
            if(Binder.getCallingUid()!=android.os.Process.myUid())throw new SecurityException("Activity result UID differs");
            data.enforceInterface(CALLBACK);
            if(code==READY){
                final boolean opaque=data.dataAvail()<=0||data.readInt()!=0;
                final boolean hasEmbedded=data.dataAvail()>0;
                final boolean actualEmbedded=hasEmbedded&&data.readInt()!=0;
                if(!complete.get())post(new Runnable(){public void run(){
                    if(complete.get())return;
                    if(hasEmbedded)lifecycle.ready(opaque,actualEmbedded);
                    else lifecycle.ready(opaque);
                }});
            }else if(code==RESULT){
                final int result=data.readInt();
                final Intent value=data.readInt()!=0?Intent.CREATOR.createFromParcel(data):null;
                final boolean foreground=data.readInt()!=0;
                if(complete.compareAndSet(false,true)){unlinkDeath();post(new Runnable(){public void run(){lifecycle.finished(result,value,foreground);}});}
            }else if(code==BACKGROUND){
                if(!complete.get())post(new Runnable(){public void run(){if(!complete.get())lifecycle.backgrounded();}});
            }else if(code==COVER){
                final int cw=data.readInt();
                final int ch=data.readInt();
                final boolean opaque=data.readInt()!=0;
                final ParcelFileDescriptor pfd=data.readInt()!=0?ParcelFileDescriptor.CREATOR.createFromParcel(data):null;
                if(!complete.get()){
                    boolean queued=post(new Runnable(){public void run(){
                        try{
                            if(!complete.get())lifecycle.cover(cw,ch,opaque,pfd);
                        }finally{
                            if(pfd!=null)try{pfd.close();}catch(Exception ignored){}
                        }
                    }});
                    if(!queued&&pfd!=null){
                        try{pfd.close();}catch(Exception ignored){}
                    }
                }else if(pfd!=null){
                    try{pfd.close();}catch(Exception ignored){}
                }
            }else{
                if(!complete.get())post(new Runnable(){public void run(){if(!complete.get())lifecycle.moveTaskToBack();}});
            }
            return true;
        }
    }
    public static IBinder start(final Intent intent,final ActivityInfo info,final Lifecycle lifecycle){
        return start(intent,info,null,false,false,lifecycle);
    }
    private static Object starterGate(String processName){
        synchronized(starters){
            Object gate=starters.get(processName);
            if(gate==null){gate=new Object();starters.put(processName,gate);}
            return gate;
        }
    }
    private static String readStartTicks(int pid){
        if(pid<=0)return null;
        try{
            byte[] raw=java.nio.file.Files.readAllBytes(java.nio.file.Paths.get("/proc/"+pid+"/stat"));
            String stat=new String(raw,java.nio.charset.StandardCharsets.US_ASCII);
            int rparen=stat.lastIndexOf(')');
            if(rparen<0||rparen+2>=stat.length())return null;
            String[] fields=stat.substring(rparen+1).trim().split("\\s+");
            return fields.length>19?fields[19]:null;
        }catch(Exception ignored){
            return null;
        }
    }
    public static IBinder start(final Intent intent,final ActivityInfo info,final String callerClass,final boolean forResult,final boolean embedded,final Lifecycle lifecycle){
        if(!SdKernelServices.enabled())throw new UnsupportedOperationException("Activity processes require private Binder");
        final Intent intentCopy=new Intent(intent);
        final Callback callback=new Callback(lifecycle);
        startWorkers.execute(new Runnable(){public void run(){try{
            String name=SdKernelServices.processName(SdApkPackage.NAME,info.processName);
            IBinder found=SdKernelServices.registry().checkService(name);
            if(found!=null&&!found.isBinderAlive())found=null;
            if(found==null){
                synchronized(starterGate(info.processName)){
                    if(callback.complete.get())return;
                    found=SdKernelServices.registry().checkService(name);
                    if(found!=null&&!found.isBinderAlive())found=null;
                    if(found==null){
                        org.saildroid.host.HostApi.startActivityProcess(SdApkPackage.NAME,info.name,info.processName);
                        found=SdProcessStartup.awaitEndpoint(name,"Activity process startup deadline",callback.complete);
                    }
                }
            }
            if(found==null||callback.complete.get())return;
            final IBinder endpoint=found;
            final IBinder.DeathRecipient death=new IBinder.DeathRecipient(){public void binderDied(){callback.failed("process-ended");}};
            endpoint.linkToDeath(death,0);
            callback.attachTarget(endpoint,info.processName,death);
            if(callback.complete.get()){callback.unlinkDeath();return;}
            Parcel data=Parcel.obtain(),reply=Parcel.obtain();
            try{
                data.writeInterfaceToken(SdServiceEndpoint.DESCRIPTOR);
                intentCopy.setComponent(new android.content.ComponentName(info.packageName,info.name)).writeToParcel(data,0);
                data.writeStrongBinder(callback);data.writeString(SdApkPackage.NAME);
                data.writeString(callerClass);data.writeInt(forResult?1:0);data.writeInt(embedded?1:0);
                if(!endpoint.transact(SdServiceEndpoint.START_ACTIVITY,data,reply,0))throw new RemoteException("Activity endpoint unavailable");
                reply.readException();
                if(reply.dataAvail()>0){
                    callback.targetPid=reply.readInt();
                    callback.targetStartTicks=readStartTicks(callback.targetPid);
                    callback.lastProgressSample=readProcessProgress(callback.targetPid);
                }
            }finally{data.recycle();reply.recycle();}
            if(!callback.complete.get()){
                post(new Runnable(){public void run(){if(!callback.complete.get())lifecycle.dispatched();}});
            }
        }catch(Exception failure){
            if(failure instanceof InterruptedException)Thread.currentThread().interrupt();
            System.err.println("SDREMOTE_ACTIVITY=start_failed|class="+info.name+"|type="+failure.getClass().getName());
            failure.printStackTrace();callback.failed(failure.getClass().getName());
        }}});
        return callback;
    }
    static void cancel(IBinder callbackToken){
        if(!(callbackToken instanceof Callback))return;
        Callback cb=(Callback)callbackToken;
        cb.complete.set(true);
        cb.unlinkDeath();
    }
    static long parseProcStatProgress(String stat){
        if(stat==null)return -1L;
        int rparen=stat.lastIndexOf(')');
        if(rparen<0||rparen+2>=stat.length())return -1L;
        String[] fields=stat.substring(rparen+1).trim().split("\\s+");
        if(fields.length<13)return -1L;
        try{
            long majflt=Long.parseLong(fields[9]);
            long utime=Long.parseLong(fields[11]);
            long stime=Long.parseLong(fields[12]);
            if(majflt<0||utime<0||stime<0)return -1L;
            return majflt+utime+stime;
        }catch(NumberFormatException ignored){
            return -1L;
        }
    }
    static long readProcessProgress(int pid){
        if(pid<=0)return -1L;
        try{
            byte[] raw=java.nio.file.Files.readAllBytes(java.nio.file.Paths.get("/proc/"+pid+"/stat"));
            return parseProcStatProgress(new String(raw,java.nio.charset.StandardCharsets.US_ASCII));
        }catch(Exception ignored){
            return -1L;
        }
    }
    private static void finishProbe(final Callback cb,final IBinder endpoint,final ProbeCallback result,
                                    final boolean completed,final boolean alive){
        if(cb.complete.get())return;
        if(!endpoint.isBinderAlive()){cb.failed("process-ended");return;}
        final boolean transportTimeout=!completed;
        final boolean responsive=completed&&alive;
        boolean progressedLocal=false;
        long sample=readProcessProgress(cb.targetPid);
        long prev=cb.lastProgressSample;
        if(sample>=0){
            if(!responsive&&prev>=0&&sample>=prev&&(sample-prev)>=PROCESS_PROGRESS_MIN_DELTA){
                progressedLocal=true;
            }
            cb.lastProgressSample=sample;
        }
        final boolean progressed=progressedLocal;
        post(new Runnable(){public void run(){if(!cb.complete.get())result.onResult(responsive,transportTimeout,progressed);}});
    }
    static void probeMainLooper(final IBinder callbackToken,final int timeoutMs,final ProbeCallback result){
        if(!(callbackToken instanceof Callback)||result==null)return;
        final Callback cb=(Callback)callbackToken;
        if(cb.complete.get())return;
        final IBinder endpoint=cb.endpoint;
        if(endpoint==null||!endpoint.isBinderAlive()){cb.failed("process-ended");return;}
        final int clamped=Math.max(100,Math.min(5000,timeoutMs));
        final AtomicBoolean reported=new AtomicBoolean();
        final ScheduledFuture<?> timeoutTask=probeTimer.schedule(new Runnable(){
            public void run(){
                if(reported.compareAndSet(false,true)){
                    finishProbe(cb,endpoint,result,false,false);
                }
            }
        },clamped+500L,TimeUnit.MILLISECONDS);
        try{
            probeWorkers.execute(new Runnable(){public void run(){
                boolean alive=false;
                boolean completed=false;
                Parcel data=Parcel.obtain(),reply=Parcel.obtain();
                try{
                    data.writeInterfaceToken(SdServiceEndpoint.DESCRIPTOR);
                    data.writeString(SdApkPackage.NAME);
                    data.writeInt(clamped);
                    if(endpoint.transact(SdServiceEndpoint.PING_MAIN,data,reply,0)){
                        reply.readException();
                        alive=reply.readInt()!=0;
                        completed=true;
                    }
                }catch(Exception ignored){
                }finally{
                    data.recycle();reply.recycle();
                }
                if(reported.compareAndSet(false,true)){
                    timeoutTask.cancel(false);
                    finishProbe(cb,endpoint,result,completed,alive);
                }
            }});
        }catch(RejectedExecutionException saturated){
            if(reported.compareAndSet(false,true)){
                timeoutTask.cancel(false);
                finishProbe(cb,endpoint,result,false,false);
            }
        }
    }
    static void reapUnresponsive(final IBinder callbackToken,final boolean allowSignalFallback){
        if(!(callbackToken instanceof Callback))return;
        final Callback cb=(Callback)callbackToken;
        final IBinder endpoint=cb.endpoint;
        final int pid=cb.targetPid;
        final String startTicks=cb.targetStartTicks;
        final String proc=cb.targetProcess;
        if(proc==null||proc.isEmpty()||SdApkPackage.NAME.equals(proc))return;
        cb.complete.set(true);
        if(endpoint==null||!endpoint.isBinderAlive()){cb.unlinkDeath();return;}
        final AtomicBoolean done=new AtomicBoolean();
        final ScheduledFuture<?> fallbackTimer;
        if(allowSignalFallback&&pid>0&&pid!=android.os.Process.myPid()){
            fallbackTimer=probeTimer.schedule(new Runnable(){public void run(){
                if(!done.compareAndSet(false,true))return;
                try{
                    // Keep DeathRecipient linked until after isBinderAlive() so the cached state is fresh,
                    // and confirm start_ticks matches to avoid killing a recycled PID.
                    if(endpoint.isBinderAlive()){
                        String curTicks=readStartTicks(pid);
                        if(startTicks==null||startTicks.equals(curTicks)){
                            System.err.println("SDREMOTE_ACTIVITY=reap_signal_fallback|process="+proc+"|pid="+pid);
                            android.os.Process.killProcess(pid);
                        }
                    }
                }finally{
                    cb.unlinkDeath();
                }
            }},500L,TimeUnit.MILLISECONDS);
        }else{
            fallbackTimer=null;
        }
        controlWorkers.execute(new Runnable(){public void run(){
            Parcel data=Parcel.obtain(),reply=Parcel.obtain();
            try{
                data.writeInterfaceToken(SdServiceEndpoint.DESCRIPTOR);
                data.writeString(SdApkPackage.NAME);
                data.writeString("launch-watchdog");
                if(endpoint.transact(SdServiceEndpoint.REAP_UNRESPONSIVE,data,reply,0)){
                    reply.readException();
                    // Target answered (either killed itself or intentionally skipped because foreground/main).
                    if(done.compareAndSet(false,true)){
                        if(fallbackTimer!=null)fallbackTimer.cancel(false);
                        cb.unlinkDeath();
                    }
                }
            }catch(DeadObjectException dead){
                if(done.compareAndSet(false,true)){
                    if(fallbackTimer!=null)fallbackTimer.cancel(false);
                    cb.unlinkDeath();
                }
            }catch(Exception ignored){
            }finally{
                data.recycle();reply.recycle();
                if(fallbackTimer==null&&done.compareAndSet(false,true)){
                    cb.unlinkDeath();
                }
            }
        }});
    }
    public static void requestFinish(final ActivityInfo info,final IBinder callback){
        if(!SdKernelServices.enabled()||info==null||callback==null)return;
        controlWorkers.execute(new Runnable(){public void run(){try{
            String name=SdKernelServices.processName(SdApkPackage.NAME,info.processName);
            IBinder endpoint=SdKernelServices.registry().checkService(name);
            if(endpoint==null||!endpoint.isBinderAlive())return;
            Parcel data=Parcel.obtain(),reply=Parcel.obtain();
            try{
                data.writeInterfaceToken(SdServiceEndpoint.DESCRIPTOR);
                data.writeStrongBinder(callback);data.writeString(SdApkPackage.NAME);
                if(endpoint.transact(SdServiceEndpoint.FINISH_ACTIVITY,data,reply,0))reply.readException();
            }finally{data.recycle();reply.recycle();}
        }catch(Exception ignored){}}});
    }
    static void ready(IBinder callback)throws RemoteException{
        ready(callback,true);
    }
    static void ready(IBinder callback,boolean opaque)throws RemoteException{
        Parcel data=Parcel.obtain();try{
            data.writeInterfaceToken(CALLBACK);data.writeInt(opaque?1:0);
            if(!callback.transact(READY,data,null,IBinder.FLAG_ONEWAY))throw new RemoteException("Activity caller ended");
        }catch(DeadObjectException ended){
            // A caller can launch its successor and finish its own process
            // before the successor's asynchronous launch verification runs.
            System.err.println("SDREMOTE_ACTIVITY=ready_caller_ended|activity_retained=true");
        }finally{data.recycle();}
    }
    static void ready(IBinder callback,boolean opaque,boolean embedded)throws RemoteException{
        Parcel data=Parcel.obtain();try{
            data.writeInterfaceToken(CALLBACK);data.writeInt(opaque?1:0);data.writeInt(embedded?1:0);
            if(!callback.transact(READY,data,null,IBinder.FLAG_ONEWAY))throw new RemoteException("Activity caller ended");
        }catch(DeadObjectException ended){
            System.err.println("SDREMOTE_ACTIVITY=ready_caller_ended|activity_retained=true");
        }finally{data.recycle();}
    }
    static void finish(IBinder callback,int code,Intent value,boolean foreground)throws RemoteException{
        Parcel data=Parcel.obtain();try{
            data.writeInterfaceToken(CALLBACK);data.writeInt(code);data.writeInt(value==null?0:1);if(value!=null)value.writeToParcel(data,0);data.writeInt(foreground?1:0);
            if(!callback.transact(RESULT,data,null,IBinder.FLAG_ONEWAY))throw new RemoteException("Activity caller ended");
        }finally{data.recycle();}
    }
    static void background(IBinder callback)throws RemoteException{
        Parcel data=Parcel.obtain();try{
            data.writeInterfaceToken(CALLBACK);
            if(!callback.transact(BACKGROUND,data,null,IBinder.FLAG_ONEWAY))throw new RemoteException("Activity caller ended");
        }finally{data.recycle();}
    }
    static void sendCover(IBinder callback,int width,int height,boolean opaque,ParcelFileDescriptor pfd)throws RemoteException{
        if(callback==null||pfd==null||width<1||height<1)return;
        Parcel data=Parcel.obtain();try{
            data.writeInterfaceToken(CALLBACK);
            data.writeInt(width);data.writeInt(height);data.writeInt(opaque?1:0);
            data.writeInt(1);pfd.writeToParcel(data,0);
            callback.transact(COVER,data,null,IBinder.FLAG_ONEWAY);
        }finally{data.recycle();}
    }
    static void moveTaskToBack(IBinder callback)throws RemoteException{
        if(callback==null)return;
        Parcel data=Parcel.obtain();try{
            data.writeInterfaceToken(CALLBACK);
            callback.transact(MOVE_TASK_TO_BACK,data,null,IBinder.FLAG_ONEWAY);
        }finally{data.recycle();}
    }
}
