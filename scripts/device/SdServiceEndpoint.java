import android.app.IServiceConnection;
import android.content.*;
import android.os.*;

/** Private-kernel Binder protocol to a real declared Android service process. */
public final class SdServiceEndpoint extends Binder {
    public static final String DESCRIPTOR="org.saildroid.process.Services";
    public static final int BIND=1,UNBIND=2,START=3,STOP=4,PEEK=5,TASKS=6,BROADCAST=7,START_ACTIVITY=8,MANIFEST_RECEIVER=9,FINISH_ACTIVITY=10,PING_MAIN=11,REAP_UNRESPONSIVE=12,PROCESS_INFO=13,PROCESS_STATE_SYNC=14;
    private static SdServiceEndpoint instance;
    private SdServiceEndpoint(){attachInterface(null,DESCRIPTOR);}
    public static void publish()throws RemoteException{
        instance=new SdServiceEndpoint();String process=SdApkPackage.processName();
        SdKernelServices.registry().addService(SdKernelServices.processName(SdApkPackage.NAME,process),instance,false,0);
        System.err.println("SDSERVICE=process_endpoint|process="+process+"|pid="+android.os.Process.myPid());
    }
    private static volatile Handler mainHandler;
    private static boolean wantReply(Parcel reply,int flags){return reply!=null&&(flags&IBinder.FLAG_ONEWAY)==0;}
    @Override protected boolean onTransact(int code,Parcel data,Parcel reply,int flags)throws RemoteException{
        if(code==INTERFACE_TRANSACTION){if(reply!=null)reply.writeString(DESCRIPTOR);return true;}
        if(code<BIND||code>PROCESS_STATE_SYNC)return super.onTransact(code,data,reply,flags);
        if(Binder.getCallingUid()!=android.os.Process.myUid())throw new SecurityException("Service process caller UID differs");
        data.enforceInterface(DESCRIPTOR);
        if(code==START_ACTIVITY){
            Intent intent=Intent.CREATOR.createFromParcel(data);IBinder callback=data.readStrongBinder();String caller=data.readString();
            String callerClass=data.dataAvail()>0?data.readString():null;
            boolean forResult=data.dataAvail()>0&&data.readInt()!=0;
            boolean embedded=data.dataAvail()>0&&data.readInt()!=0;
            if(!SdApkPackage.NAME.equals(caller)||callback==null)throw new SecurityException("Activity caller differs");
            java.util.List<android.content.pm.ResolveInfo> choices=SdApkPackage.resolveActivities(intent,intent.getType(),0);
            if(choices.isEmpty()||!SdApkPackage.processName().equals(choices.get(0).activityInfo.processName))throw new SecurityException("Activity is not declared in this process");
            SdActivityHost.requestRemoteStart(intent,callback,caller,callerClass,forResult,embedded);
            if(wantReply(reply,flags)){reply.writeNoException();reply.writeInt(android.os.Process.myPid());}
            return true;
        }
        if(code==FINISH_ACTIVITY){
            IBinder callback=data.readStrongBinder();String caller=data.readString();
            if(!SdApkPackage.NAME.equals(caller)||callback==null)throw new SecurityException("Activity caller differs");
            SdActivityHost.requestRemoteFinish(callback);
            if(wantReply(reply,flags))reply.writeNoException();
            return true;
        }
        if(code==PING_MAIN){
            String caller=data.readString();
            int timeoutMs=Math.max(100,Math.min(5000,data.readInt()));
            if(!SdApkPackage.NAME.equals(caller))throw new SecurityException("Ping caller package differs");
            if(!wantReply(reply,flags))return true;
            Looper main=Looper.getMainLooper();
            boolean alive=false;
            if(main!=null){
                if(Looper.myLooper()==main){
                    alive=true;
                }else{
                    Handler h=mainHandler;
                    if(h==null){h=new Handler(main);mainHandler=h;}
                    final java.util.concurrent.CountDownLatch latch=new java.util.concurrent.CountDownLatch(1);
                    if(h.post(new Runnable(){public void run(){latch.countDown();}})){
                        try{alive=latch.await(timeoutMs,java.util.concurrent.TimeUnit.MILLISECONDS);}
                        catch(InterruptedException ignored){Thread.currentThread().interrupt();}
                    }
                }
            }
            reply.writeNoException();reply.writeInt(alive?1:0);
            return true;
        }
        if(code==REAP_UNRESPONSIVE){
            String caller=data.readString();
            String reason=data.dataAvail()>0?data.readString():"watchdog";
            if(!SdApkPackage.NAME.equals(caller))throw new SecurityException("Reap caller package differs");
            String proc=SdApkPackage.processName();
            boolean isMain=proc==null||proc.isEmpty()||SdApkPackage.NAME.equals(proc);
            boolean visible=SdActivityHost.hasForegroundWindow();
            if(!isMain&&!visible){
                System.err.println("SDSERVICE=reap_unresponsive|process="+proc+"|pid="+android.os.Process.myPid()+"|reason="+reason);
                android.os.Process.killProcess(android.os.Process.myPid());
            }else{
                System.err.println("SDSERVICE=reap_skipped|process="+proc+"|main="+isMain+"|foreground="+visible+"|reason="+reason);
            }
            if(wantReply(reply,flags)){reply.writeNoException();reply.writeInt(!isMain&&!visible?1:0);}
            return true;
        }
        if(code==MANIFEST_RECEIVER){
            String caller=data.readString();
            if(!SdApkPackage.NAME.equals(caller))throw new SecurityException("Receiver caller package differs");
            Intent intent=Intent.CREATOR.createFromParcel(data);
            int result=data.readInt();
            String resultData=data.readString();
            Bundle extras=data.readBundle();
            String[] permissions=data.createStringArray();
            int user=data.readInt();
            try { SdManifestReceivers.deliverLocal(intent,result,resultData,extras,permissions,user); }
            catch (RuntimeException failure) { throw failure; }
            catch (Exception failure) { throw new IllegalStateException("Manifest receiver dispatch failed",failure); }
            if(wantReply(reply,flags))reply.writeNoException();
            return true;
        }
        if(code==BROADCAST){
            Intent intent=Intent.CREATOR.createFromParcel(data);String type=data.readString();int result=data.readInt();String resultData=data.readString();Bundle extras=data.readBundle();String[] permissions=data.createStringArray();int user=data.readInt();
            String caller=data.readString();
            if(!SdApkPackage.NAME.equals(caller))throw new SecurityException("Broadcast caller package differs");
            try{SdServices.activityManager().deliverBroadcast(intent,type,result,resultData,extras,permissions,user,true);}catch(Exception failure){System.err.println("SDBROADCAST=delivery_failed|type="+failure.getClass().getName());failure.printStackTrace();}
            if(wantReply(reply,flags))reply.writeNoException();
            return true;
        }
        if(code==PROCESS_INFO){
            String caller=data.readString();
            if(!SdApkPackage.NAME.equals(caller))throw new SecurityException("Process info caller differs");
            android.app.ActivityManager.RunningAppProcessInfo info=SdActivityManagerService.currentSnapshot();
            if(wantReply(reply,flags)){
                reply.writeNoException();
                if(info!=null){reply.writeInt(1);info.writeToParcel(reply,0);}
                else reply.writeInt(0);
            }
            return true;
        }
        if(code==PROCESS_STATE_SYNC){
            String caller=data.readString();
            boolean foreground=data.dataAvail()>0&&data.readInt()!=0;
            if(!SdApkPackage.NAME.equals(caller))throw new SecurityException("Process state sync caller differs");
            if(foreground)SdServices.onFamilyResumed();
            else SdRemoteServices.invalidateProcessCache();
            if(wantReply(reply,flags))reply.writeNoException();
            return true;
        }
        if(code==TASKS){int maximum=data.readInt();java.util.List<android.app.ActivityManager.RunningTaskInfo> list=SdActivityHost.runningTasks(maximum);if(wantReply(reply,flags)){reply.writeNoException();reply.writeTypedList(list);}return true;}
        if(code==UNBIND){IBinder conn=data.readStrongBinder();boolean result=conn!=null&&SdServiceHost.unbind(IServiceConnection.Stub.asInterface(conn));if(wantReply(reply,flags)){reply.writeNoException();reply.writeInt(result?1:0);}return true;}
        Intent intent=Intent.CREATOR.createFromParcel(data);String type=data.readString();
        if(code==BIND){IServiceConnection callback=IServiceConnection.Stub.asInterface(data.readStrongBinder());int mode=data.readInt();String caller=data.readString();int user=data.readInt();int result=SdServiceHost.bind(intent,type,callback,mode,caller,user);if(wantReply(reply,flags)){reply.writeNoException();reply.writeInt(result);}return true;}
        if(code==START){boolean foreground=data.readInt()!=0;String caller=data.readString();int user=data.readInt();ComponentName result=SdServiceHost.start(intent,type,foreground,caller,user);if(wantReply(reply,flags)){reply.writeNoException();reply.writeInt(result==null?0:1);if(result!=null)result.writeToParcel(reply,0);}return true;}
        if(code==STOP){int result=SdServiceHost.stop(intent,type,data.readInt());if(wantReply(reply,flags)){reply.writeNoException();reply.writeInt(result);}return true;}
        if(code==PEEK){IBinder result=SdServiceHost.peek(intent,type);if(wantReply(reply,flags)){reply.writeNoException();reply.writeStrongBinder(result);}return true;}
        return super.onTransact(code,data,reply,flags);
    }
}
