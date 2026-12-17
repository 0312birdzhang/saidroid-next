import android.media.*;
import android.os.*;
import java.lang.reflect.*;
import java.util.*;
import org.json.*;

/** Query host audio routes and install the API28 PulseAudio capture bridge. */
public final class SdAudio implements InvocationHandler {
    private final Binder binder=new Binder();
    private final IAudioService service;
    private static final SdAudio instance=new SdAudio();
    private static JSONObject snapshot;private static boolean snapshotValid;private static long sampled;private static String lastSnapshotRaw;private static int lastLoggedVolume=-1;private static int lastLoggedBluetoothSco=-1;private static int lastLoggedSpeakerphone=-1;private static volatile boolean speakerphoneRequested;private static Boolean cachedBluetoothSco;private static volatile int portGeneration=1;
    private static native void nativeInstall(Class<?> channelOwner);
    private static final class FocusOwner implements IBinder.DeathRecipient {
        final String clientId;
        final IBinder token;
        final IAudioFocusDispatcher dispatcher;
        final int durationHint;
        FocusOwner(String clientId, IBinder token, IAudioFocusDispatcher dispatcher, int durationHint) {
            this.clientId = clientId;
            this.token = token;
            this.dispatcher = dispatcher;
            this.durationHint = durationHint;
        }
        @Override public void binderDied() {
            removeFocusOwner(clientId, true);
        }
    }
    private static final List<FocusOwner> focusStack = new ArrayList<FocusOwner>();
    private static final Set<String> unsupportedAudioMethods = new HashSet<String>();

    private static void dispatchFocusSafe(FocusOwner owner, int change) {
        if (owner == null || owner.dispatcher == null) return;
        try {
            owner.dispatcher.dispatchAudioFocusChange(change, owner.clientId);
        } catch (Throwable ignored) {}
    }

    private static boolean hostFocusAcquire(int usage) {
        try {
            return org.saildroid.host.HostApi.audioFocusAcquire(usage);
        } catch (Throwable ignored) {
            return false;
        }
    }

    private static void hostFocusRelease() {
        try {
            org.saildroid.host.HostApi.audioFocusRelease();
        } catch (Throwable ignored) {}
    }

    private static boolean hostSetEarpiece(boolean earpiece) {
        try {
            return org.saildroid.host.HostApi.setAudioEarpiece(earpiece);
        } catch (Throwable ignored) {
            return false;
        }
    }

    private static synchronized boolean syncCommunicationRoute() {
        boolean wantEarpiece = (appliedMode() == AudioManager.MODE_IN_COMMUNICATION) && !speakerphoneRequested;
        return hostSetEarpiece(wantEarpiece);
    }

    public static void onHostAudioFocusChanged(int change) {
        FocusOwner top;
        synchronized (focusStack) {
            top = focusStack.isEmpty() ? null : focusStack.get(focusStack.size() - 1);
        }
        if (top != null) {
            System.err.println("SDAUDIO=host_focus_event|change=" + change + "|client=" + top.clientId);
            dispatchFocusSafe(top, change);
        }
    }

    private static int requestFocus(Object[] args) {
        AudioAttributes aa = (args[0] instanceof AudioAttributes) ? (AudioAttributes) args[0] : null;
        int durationHint = (args[1] instanceof Integer) ? ((Integer) args[1]).intValue() : AudioManager.AUDIOFOCUS_GAIN;
        IBinder token = (args[2] instanceof IBinder) ? (IBinder) args[2] : null;
        IAudioFocusDispatcher dispatcher = (args[3] instanceof IAudioFocusDispatcher) ? (IAudioFocusDispatcher) args[3] : null;
        String clientId = (args[4] instanceof String) ? (String) args[4] : "";
        int usage = (aa != null) ? aa.getUsage() : AudioAttributes.USAGE_MEDIA;

        boolean hostGranted = hostFocusAcquire(usage);
        if (!hostGranted) {
            System.err.println("SDAUDIO=focus_request|owners=0|host_focus=unchanged|result=0|reason=android-focus-unavailable");
            return AudioManager.AUDIOFOCUS_REQUEST_FAILED;
        }

        FocusOwner displaced = null;
        int lossCode = AudioManager.AUDIOFOCUS_LOSS;
        if (durationHint == AudioManager.AUDIOFOCUS_GAIN_TRANSIENT
                || durationHint == AudioManager.AUDIOFOCUS_GAIN_TRANSIENT_EXCLUSIVE) {
            lossCode = AudioManager.AUDIOFOCUS_LOSS_TRANSIENT;
        } else if (durationHint == AudioManager.AUDIOFOCUS_GAIN_TRANSIENT_MAY_DUCK) {
            lossCode = AudioManager.AUDIOFOCUS_LOSS_TRANSIENT_CAN_DUCK;
        }
        int count;
        synchronized (focusStack) {
            for (int i = focusStack.size() - 1; i >= 0; i--) {
                FocusOwner existing = focusStack.get(i);
                if (existing.clientId.equals(clientId)) {
                    if (existing.token != null) {
                        try { existing.token.unlinkToDeath(existing, 0); } catch (Throwable ignored) {}
                    }
                    focusStack.remove(i);
                }
            }
            if (!focusStack.isEmpty()) {
                displaced = focusStack.get(focusStack.size() - 1);
            }
            FocusOwner owner = new FocusOwner(clientId, token, dispatcher, durationHint);
            if (token != null) {
                try { token.linkToDeath(owner, 0); } catch (Throwable ignored) {}
            }
            focusStack.add(owner);
            count = focusStack.size();
        }
        if (displaced != null) {
            dispatchFocusSafe(displaced, lossCode);
        }
        System.err.println("SDAUDIO=focus_request|owners=" + count + "|host_focus=granted|result=1|usage=" + usage + "|client=" + clientId);
        return AudioManager.AUDIOFOCUS_REQUEST_GRANTED;
    }

    private static int removeFocusOwner(String clientId, boolean fromDeath) {
        FocusOwner restored = null;
        boolean wasEmpty;
        boolean nowEmpty;
        boolean removed = false;
        int count;
        synchronized (focusStack) {
            wasEmpty = focusStack.isEmpty();
            boolean wasTop = !wasEmpty && focusStack.get(focusStack.size() - 1).clientId.equals(clientId);
            for (int i = focusStack.size() - 1; i >= 0; i--) {
                FocusOwner existing = focusStack.get(i);
                if (existing.clientId.equals(clientId)) {
                    if (!fromDeath && existing.token != null) {
                        try { existing.token.unlinkToDeath(existing, 0); } catch (Throwable ignored) {}
                    }
                    focusStack.remove(i);
                    removed = true;
                }
            }
            nowEmpty = focusStack.isEmpty();
            count = focusStack.size();
            if (wasTop && !nowEmpty) {
                restored = focusStack.get(focusStack.size() - 1);
            }
        }
        if (wasEmpty || !removed) {
            System.err.println("SDAUDIO=focus_abandon|owners=" + count + "|host_focus=unchanged|result=1");
            return AudioManager.AUDIOFOCUS_REQUEST_GRANTED;
        }
        if (nowEmpty) {
            hostFocusRelease();
            System.err.println("SDAUDIO=focus_abandon|owners=0|host_focus=released|result=1");
        } else {
            if (restored != null) {
                dispatchFocusSafe(restored, AudioManager.AUDIOFOCUS_GAIN);
            }
            System.err.println("SDAUDIO=focus_abandon|owners=" + count + "|host_focus=retained|result=1");
        }
        return AudioManager.AUDIOFOCUS_REQUEST_GRANTED;
    }

    private SdAudio(){service=(IAudioService)Proxy.newProxyInstance(IAudioService.class.getClassLoader(),new Class<?>[]{IAudioService.class},this);binder.attachInterface(service,"android.media.IAudioService");}
    public static IBinder binder(){return instance.binder;}
    private static volatile boolean coreInstalled;
    public static synchronized void installCore(){
        if(coreInstalled)return;
        System.load(System.getenv("ANDROID_ROOT")+"/lib/libsdhostapi.so");
        try{
            // Android 9 moved this constant getter to AudioTrack. Resolve the
            // class without running its initializer before JNI is registered.
            String owner=Build.VERSION.SDK_INT>=29?"android.media.AudioSystem":"android.media.AudioTrack";
            nativeInstall(Class.forName(owner,false,SdAudio.class.getClassLoader()));
        }catch(ClassNotFoundException failure){throw new IllegalStateException("Audio channel constant owner unavailable",failure);}
        coreInstalled=true;
    }
    private static volatile boolean fullInstalled;
    public static synchronized void install(){
        if(fullInstalled)return;
        installCore();
        SdCamera.install();
        SdAudioRecord.install();
        SdAudioTrack.install();
        SdRtp.install();
        fullInstalled=true;
    }
    private static synchronized JSONObject snapshot()throws Exception{
        long now=System.nanoTime();
        if(!snapshotValid||snapshot==null||now-sampled>500_000_000L){
            String raw=org.saildroid.host.HostApi.audioSnapshot();
            if(snapshot==null||!raw.equals(lastSnapshotRaw)){
                snapshot=new JSONObject(raw);
                lastSnapshotRaw=raw;
                cachedBluetoothSco=null;
            }
            sampled=now;
            snapshotValid=true;
        }
        return snapshot;
    }
    private static JSONObject output()throws Exception{
        JSONArray outputs=snapshot().getJSONArray("outputs");for(int i=0;i<outputs.length();i++)if(outputs.getJSONObject(i).getBoolean("default"))return outputs.getJSONObject(i);throw new IllegalStateException("Host default audio output unavailable");
    }
    static JSONObject recordingInput() throws Exception {
        JSONArray inputs = snapshot().getJSONArray("inputs");
        JSONObject fallback = null;
        for (int index = 0; index < inputs.length(); index++) {
            JSONObject input = inputs.getJSONObject(index);
            if (!input.optBoolean("physical")) continue;
            if (input.getBoolean("default")) return input;
            if (fallback == null) fallback = input;
        }
        if (fallback == null) throw new IllegalStateException("Physical host microphone unavailable");
        return fallback;
    }
    public static boolean recordingAvailable() {
        if (Build.VERSION.SDK_INT != 28) return false;
        try { recordingInput(); return true; }
        catch (Exception unavailable) { return false; }
    }
    public static int primaryOutputSamplingRate()throws Exception{
        int rate=output().getInt("rate");
        if(rate<=0)throw new IllegalStateException("Host default output has no sampling rate");
        System.err.println("SDAUDIO=primary_output_rate|hz="+rate+"|source=pulseaudio-default-sink");
        return rate;
    }
    public static int primaryOutputFrameCount(){
        System.err.println("SDAUDIO=primary_output_frames|value=unavailable|android_property=null");
        return 0;
    }
    static int volume()throws Exception{return output().getBoolean("muted")?0:Math.max(0,Math.min(100,(int)Math.round(output().getDouble("volume")*100)));}
    public static boolean bluetoothScoRoute(JSONObject output)throws Exception{
        String api=output.getString("device_api");
        String protocol=output.getString("bluetooth_protocol").toLowerCase(Locale.ROOT);
        String profile=output.getString("bluez5_profile").toLowerCase(Locale.ROOT);
        boolean bluetooth=api.equals("bluez")||api.equals("bluez5");
        boolean sco=protocol.equals("sco")||protocol.equals("headset_head_unit")
                ||protocol.equals("handsfree_head_unit")||protocol.equals("headset_audio_gateway")
                ||protocol.equals("handsfree_audio_gateway")||protocol.equals("hsp")||protocol.equals("hfp");
        sco=sco||profile.equals("headset-head-unit")||profile.equals("handsfree-head-unit")
                ||profile.equals("headset-audio-gateway")||profile.equals("handsfree-audio-gateway")
                ||profile.equals("hsp_hs")||profile.equals("hfp_hf")||profile.equals("hsp_ag")||profile.equals("hfp_ag");
        return bluetooth&&sco;
    }
    public static synchronized boolean bluetoothScoOn()throws Exception{
        snapshot();
        Boolean cached=cachedBluetoothSco;
        boolean on;
        if(cached!=null){
            on=cached.booleanValue();
        }else{
            on=bluetoothScoRoute(output());
            cachedBluetoothSco=Boolean.valueOf(on);
        }
        int state=on?1:0;
        if(state!=lastLoggedBluetoothSco){
            lastLoggedBluetoothSco=state;
            System.err.println("SDAUDIO=bluetooth_sco|on="+on+"|source=pulseaudio-default-sink");
        }
        return on;
    }
    public static boolean bluetoothA2dpRoute(JSONObject output)throws Exception{
        String api=output.optString("device_api","");
        String protocol=output.optString("bluetooth_protocol","").toLowerCase(Locale.ROOT);
        String profile=output.optString("bluez5_profile","").toLowerCase(Locale.ROOT);
        boolean bluetooth=api.equals("bluez")||api.equals("bluez5");
        boolean a2dp=protocol.contains("a2dp")||profile.contains("a2dp");
        return bluetooth&&a2dp;
    }
    public static boolean bluetoothA2dpOn()throws Exception{
        return bluetoothA2dpRoute(output());
    }
    public static AudioRoutesInfo currentAudioRoutesInfo(){
        AudioRoutesInfo info=new AudioRoutesInfo();
        info.mainType=AudioRoutesInfo.MAIN_SPEAKER;
        try{
            JSONObject route=output();
            if(bluetoothA2dpRoute(route)){
                String desc=route.optString("description","");
                info.bluetoothName=desc.isEmpty()?route.optString("name","Bluetooth"):desc;
            }
            String name=route.optString("name","").toLowerCase(Locale.ROOT);
            String desc=route.optString("description","").toLowerCase(Locale.ROOT);
            if(name.contains("hdmi")||desc.contains("hdmi"))info.mainType=AudioRoutesInfo.MAIN_HDMI;
            else if(name.contains("usb")||desc.contains("usb"))info.mainType=AudioRoutesInfo.MAIN_USB;
            else if(name.contains("headset")||desc.contains("headset"))info.mainType=AudioRoutesInfo.MAIN_HEADSET;
            else if(name.contains("headphone")||desc.contains("headphone"))info.mainType=AudioRoutesInfo.MAIN_HEADPHONES;
        }catch(Exception ignored){}
        return info;
    }
    public static boolean streamActive(int stream,int lookback)throws Exception{
        JSONArray outputs=snapshot().getJSONArray("outputs");for(int i=0;i<outputs.length();i++)if(outputs.getJSONObject(i).getBoolean("active"))return true;return false;
    }
    public static boolean microphoneMuted()throws Exception{
        if (!recordingAvailable()) return true;
        return recordingInput().getBoolean("muted");
    }
    public static int listPorts(ArrayList<Object> ports,int[] generation)throws Exception{
        if(ports==null||generation==null||generation.length!=1)throw new IllegalArgumentException("Audio port list arguments");
        JSONObject data=snapshot();int serial=1;
        Class<?> handle=Class.forName("android.media.AudioHandle"),gain=Class.forName("android.media.AudioGain"),port=Class.forName("android.media.AudioDevicePort");Constructor<?> hc=handle.getDeclaredConstructor(int.class);hc.setAccessible(true);Object gains=Array.newInstance(gain,0);
        Constructor<?> pc=port.getDeclaredConstructor(handle,String.class,int[].class,int[].class,int[].class,int[].class,gains.getClass(),int.class,String.class);pc.setAccessible(true);
        for(String direction:new String[]{"outputs","inputs"}){
            JSONArray rows=data.getJSONArray(direction);
            for(int i=0;i<rows.length();i++){
                JSONObject row=rows.getJSONObject(i);boolean input=direction.equals("inputs");int id=row.getInt("id")+(input?0x10000:1);
                if (input && !row.optBoolean("physical")) continue;
                String name=row.getString("name");int channels=row.getInt("channels");int type=input?0x80000004:2;
                // The host route is a physical PulseAudio sink/source, not an
                // Android mixer port. Profiles expose their actual channel count.
                Object value=pc.newInstance(hc.newInstance(id),row.getString("description"),new int[]{row.getInt("rate")},new int[0],new int[]{(1<<channels)-1},new int[]{AudioFormat.ENCODING_PCM_16BIT},gains,type,name);ports.add(value);serial=31*serial+name.hashCode()+channels;
            }
        }
        portGeneration=serial==0?1:serial;generation[0]=portGeneration;return 0;
    }
    public static int listPatches(ArrayList<Object> patches,int[] generation){if(patches==null||generation==null||generation.length!=1)return -22;generation[0]=portGeneration;return 0;}
    public static void setupEvents(final Object reference){
        // Android supplies a WeakReference. Subscribe to actual PulseAudio events
        // and notify the framework only when its routes change, with zero idle polling.
        final java.lang.ref.WeakReference<?> owner=(java.lang.ref.WeakReference<?>)reference;
        Thread thread=new Thread(new Runnable(){public void run(){String previous=null;long generation=0;try{
            Method post=Class.forName("android.media.AudioPortEventHandler").getDeclaredMethod("postEventFromNative",Object.class,int.class,int.class,int.class,Object.class);post.setAccessible(true);
            while(owner.get()!=null){
                synchronized(SdAudio.class){snapshotValid=false;}
                String now=snapshot().toString();
                if(previous!=null&&!previous.equals(now))post.invoke(null,reference,1,0,0,null);
                previous=now;
                generation=org.saildroid.host.HostApi.awaitAudioRouteChange(generation,30000L);
            }
        }catch(Exception failure){System.err.println("SDAUDIO=route_monitor_unavailable|type="+failure.getClass().getName());}}},"SailDroid-audio-routes");thread.setDaemon(true);thread.start();
    }
    private static final int APPLIED_ANDROID_MODE=AudioManager.MODE_NORMAL;
    private static final Map<IBinder, IBinder.DeathRecipient> communicationOwners = new IdentityHashMap<IBinder, IBinder.DeathRecipient>();
    private static final Map<IBinder, IBinder.DeathRecipient> playbackCallbacks = new IdentityHashMap<IBinder, IBinder.DeathRecipient>();
    private static final Map<IBinder, IBinder.DeathRecipient> recordingCallbacks = new IdentityHashMap<IBinder, IBinder.DeathRecipient>();
    private static final Map<IBinder, IBinder.DeathRecipient> routeObservers = new IdentityHashMap<IBinder, IBinder.DeathRecipient>();
    private static SdAppPermissions modePermissions;
    private static synchronized void registerCallbackBinder(final Map<IBinder, IBinder.DeathRecipient> map, IInterface dispatcher) throws RemoteException {
        if (dispatcher == null) throw new IllegalArgumentException("Audio configuration dispatcher is required");
        final IBinder token = dispatcher.asBinder();
        if (map.containsKey(token)) return;
        IBinder.DeathRecipient death = new IBinder.DeathRecipient() {
            public void binderDied() { synchronized (SdAudio.class) { map.remove(token); } }
        };
        token.linkToDeath(death, 0);
        map.put(token, death);
    }
    private static synchronized void unregisterCallbackBinder(Map<IBinder, IBinder.DeathRecipient> map, IInterface dispatcher) {
        if (dispatcher == null) return;
        IBinder token = dispatcher.asBinder();
        IBinder.DeathRecipient death = map.remove(token);
        if (death != null) token.unlinkToDeath(death, 0);
    }
    private static synchronized int appliedMode() {
        return communicationOwners.isEmpty() ? APPLIED_ANDROID_MODE : AudioManager.MODE_IN_COMMUNICATION;
    }
    private static synchronized void setMode(int mode, final IBinder token, String owner) throws Exception {
        if (!SdApkPackage.NAME.equals(owner) || Binder.getCallingUid() != android.os.Process.myUid()) {
            throw new SecurityException("Audio mode owner differs");
        }
        if (modePermissions == null) modePermissions = new SdAppPermissions(SdApkPackage.APK, SdApkPackage.NAME);
        if (!modePermissions.holds("android.permission.MODIFY_AUDIO_SETTINGS")) throw new SecurityException("Audio settings permission required");
        if (token == null) throw new IllegalArgumentException("Audio mode owner token required");
        if (mode != AudioManager.MODE_NORMAL && mode != AudioManager.MODE_IN_COMMUNICATION) {
            if (mode == AudioManager.MODE_RINGTONE || mode == AudioManager.MODE_IN_CALL) {
                System.err.println("SDAUDIO=mode_ignored|requested=" + mode + "|applied=" + appliedMode());
                return;
            }
            throw new UnsupportedOperationException("Audio mode requires an unavailable host call policy");
        }
        if (mode == AudioManager.MODE_NORMAL) {
            IBinder.DeathRecipient recipient = communicationOwners.remove(token);
            if (recipient != null) token.unlinkToDeath(recipient, 0);
        } else if (!communicationOwners.containsKey(token)) {
            IBinder.DeathRecipient recipient = new IBinder.DeathRecipient() {
                public void binderDied() {
                    synchronized (SdAudio.class) {
                        communicationOwners.remove(token);
                        syncCommunicationRoute();
                    }
                }
            };
            token.linkToDeath(recipient, 0);
            communicationOwners.put(token, recipient);
        }
        boolean portApplied = syncCommunicationRoute();
        System.err.println("SDAUDIO=mode_applied|mode=" + appliedMode() + "|speakerphone=" + speakerphoneRequested + "|port_applied=" + portApplied + "|backend=pulseaudio-voip-role");
    }
    @Override public Object invoke(Object proxy,Method method,Object[] args)throws Throwable{
        String name=method.getName();if(name.equals("asBinder"))return binder;if(name.equals("toString"))return "PulseAudio read-only Android audio service";if(name.equals("hashCode"))return System.identityHashCode(proxy);if(name.equals("equals"))return proxy==args[0];
        if(name.equals("getMode")&&method.getDeclaringClass()==IAudioService.class
                &&method.getReturnType()==Integer.TYPE&&method.getParameterTypes().length==0){
            return appliedMode();
        }
        if (name.equals("setMode") && method.getDeclaringClass() == IAudioService.class && Build.VERSION.SDK_INT == 28) {
            setMode((Integer) args[0], (IBinder) args[1], (String) args[2]);
            return null;
        }
        if (name.equals("setSpeakerphoneOn") && method.getDeclaringClass() == IAudioService.class
                && method.getReturnType() == Void.TYPE && method.getParameterTypes().length == 1
                && method.getParameterTypes()[0] == Boolean.TYPE) {
            boolean on = Boolean.TRUE.equals(args[0]);
            boolean portApplied;
            int mode;
            synchronized (SdAudio.class) {
                speakerphoneRequested = on;
                mode = appliedMode();
                portApplied = syncCommunicationRoute();
            }
            System.err.println("SDAUDIO=speakerphone_set|on=" + on + "|mode=" + mode + "|port_applied=" + portApplied);
            return null;
        }
        if(name.equals("isSpeakerphoneOn")&&method.getDeclaringClass()==IAudioService.class
                &&method.getReturnType()==Boolean.TYPE&&method.getParameterTypes().length==0){
            // Android queries the applied communication force-use override.
            boolean on = speakerphoneRequested;
            int state = on ? 1 : 0;
            if (state != lastLoggedSpeakerphone) {
                lastLoggedSpeakerphone = state;
                System.err.println("SDAUDIO=speakerphone|on=" + on + "|mode=" + appliedMode() + "|source=android-applied-communication-policy");
            }
            return on;
        }
        if(name.equals("getStreamVolume")||name.equals("getLastAudibleStreamVolume")){int value=volume();if(value!=lastLoggedVolume){lastLoggedVolume=value;System.err.println("SDAUDIO=volume|index="+value+"|source=pulseaudio|range=0-100");}return value;}
        if(name.equals("getStreamMaxVolume"))return 100;
        if(name.equals("getStreamMinVolume"))return 0;
        if(name.equals("isStreamMute")||name.equals("isMasterMute"))return output().getBoolean("muted");
        if(name.equals("isMusicActive"))return streamActive(3,0);
        if(name.equals("getRingerModeExternal")||name.equals("getRingerModeInternal"))return org.saildroid.host.HostApi.ringerMode();
        if(name.equals("isMicrophoneMuted"))return microphoneMuted();
        if(name.equals("isCameraSoundForced")){
            android.content.res.Resources resources=android.content.res.Resources.getSystem();int id=resources.getIdentifier("config_camera_sound_forced","bool","android");
            boolean forced=(id!=0&&resources.getBoolean(id))||SystemProperties.getBoolean("audio.camerasound.force",false);
            System.err.println("SDAUDIO=camera_sound_forced|value="+forced+"|source=android-resource-and-property|host_policy=unchanged");return forced;
        }
        if(name.equals("isBluetoothScoOn"))return bluetoothScoOn();
        if(name.equals("isBluetoothA2dpOn"))return bluetoothA2dpOn();
        if(name.equals("startWatchingRoutes")){
            if(args!=null&&args.length>0&&args[0] instanceof IAudioRoutesObserver){
                registerCallbackBinder(routeObservers,(IAudioRoutesObserver)args[0]);
            }
            return currentAudioRoutesInfo();
        }
        if(name.equals("requestAudioFocus")){
            if(args==null||args.length!=9||!SdApkPackage.NAME.equals(args[5]))throw new SecurityException("Audio focus caller differs from application");
            return requestFocus(args);
        }
        if(name.equals("abandonAudioFocus")){
            if(args==null||args.length!=4||!SdApkPackage.NAME.equals(args[3]))throw new SecurityException("Audio focus caller differs from application");
            String clientId=(args[1] instanceof String)?(String)args[1]:"";
            return removeFocusOwner(clientId,false);
        }
        if(name.equals("unregisterAudioFocusClient")){
            String clientId=(args!=null&&args.length>0&&args[0] instanceof String)?(String)args[0]:"";
            removeFocusOwner(clientId,false);
            return null;
        }
        if(name.equals("getCurrentAudioFocus")){
            synchronized(focusStack){
                return focusStack.isEmpty()?AudioManager.AUDIOFOCUS_NONE:focusStack.get(focusStack.size()-1).durationHint;
            }
        }
        if(name.equals("isAudioServerRunning"))return Boolean.TRUE;
        if(name.equals("isValidRingerMode")){
            int r=(args!=null&&args.length>0&&args[0] instanceof Integer)?((Integer)args[0]).intValue():-1;
            return Boolean.valueOf(r>=AudioManager.RINGER_MODE_SILENT&&r<=AudioManager.RINGER_MODE_NORMAL);
        }
        if(name.equals("getUiSoundsStreamType"))return Integer.valueOf(AudioManager.STREAM_SYSTEM);
        if(name.equals("isStreamAffectedByRingerMode")){
            int s=(args!=null&&args.length>0&&args[0] instanceof Integer)?((Integer)args[0]).intValue():-1;
            return Boolean.valueOf(s==AudioManager.STREAM_RING||s==AudioManager.STREAM_NOTIFICATION||s==AudioManager.STREAM_SYSTEM);
        }
        if(name.equals("isStreamAffectedByMute"))return Boolean.TRUE;
        if(name.equals("registerPlaybackCallback")){registerCallbackBinder(playbackCallbacks,(IPlaybackConfigDispatcher)args[0]);return null;}
        if(name.equals("unregisterPlaybackCallback")){unregisterCallbackBinder(playbackCallbacks,(IPlaybackConfigDispatcher)args[0]);return null;}
        if(name.equals("registerRecordingCallback")){registerCallbackBinder(recordingCallbacks,(IRecordingConfigDispatcher)args[0]);return null;}
        if(name.equals("unregisterRecordingCallback")){unregisterCallbackBinder(recordingCallbacks,(IRecordingConfigDispatcher)args[0]);return null;}
        if(name.equals("getActiveRecordingConfigurations"))return Collections.<AudioRecordingConfiguration>emptyList();
        if(name.equals("getRingtonePlayer"))return null;
        if(name.equals("setStreamVolume")||name.equals("adjustStreamVolume")||name.equals("adjustSuggestedStreamVolume")
                ||name.equals("setMasterMute")||name.equals("setMicrophoneMute")
                ||name.equals("setRingerModeExternal")||name.equals("setRingerModeInternal")
                ||name.equals("startBluetoothSco")||name.equals("startBluetoothScoVirtualCall")
                ||name.equals("stopBluetoothSco")||name.equals("stopBluetoothScoVirtualCall")
                ||name.equals("setBluetoothScoOn")||name.equals("setBluetoothA2dpOn")
                ||name.equals("forceVolumeControlStream")||name.equals("reloadAudioSettings")
                ||name.equals("playerHasOpPlayAudio")||name.equals("setVibrateSetting")
                ||name.equals("playSoundEffect")||name.equals("playSoundEffectVolume")
                ||name.equals("loadSoundEffects")||name.equals("unloadSoundEffects")
                ||name.equals("avrcpSupportsAbsoluteVolume")||name.equals("disableSafeMediaVolume")){
            return method.getReturnType()==Boolean.TYPE?Boolean.FALSE:method.getReturnType()==Integer.TYPE?Integer.valueOf(0):null;
        }
        if(name.equals("trackPlayer")||name.equals("playerAttributes")||name.equals("playerEvent")||name.equals("releasePlayer")||name.equals("getActivePlaybackConfigurations"))return SdMediaPlayerAudio.invoke(name,args);
        synchronized (unsupportedAudioMethods) {
            if (unsupportedAudioMethods.add(name)) {
                System.err.println("SDAUDIO=unsupported|method=" + name);
            }
        }
        throw SdRuntimeDiagnostics.unsupported("Host audio service",method);
    }
}
