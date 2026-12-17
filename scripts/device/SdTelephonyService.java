import android.os.Binder;
import android.os.IBinder;
import android.telephony.ServiceState;
import android.telephony.SignalStrength;
import android.telephony.SubscriptionInfo;
import android.telephony.TelephonyManager;
import com.android.internal.telephony.ISub;
import com.android.internal.telephony.ITelephony;
import java.lang.reflect.InvocationHandler;
import java.lang.reflect.Method;
import java.lang.reflect.Proxy;
import java.util.Collections;
import java.util.List;
import org.json.JSONObject;

/**
 * Read-only API 28 ITelephony ("phone") and ISub ("isub") bridged to Sailfish OS oFono.
 * Strictly refuses hardware/subscriber identifiers (IMEI/MEID/IMSI/ICCID/NAI).
 */
public final class SdTelephonyService {
    private static final long SNAPSHOT_TTL_NS = 2_000_000_000L;
    private static volatile JSONObject cachedSnap;
    private static volatile long cachedAtNs;

    public interface TelephonyBackend {
        String snapshotJson();
    }

    private static volatile TelephonyBackend testBackend;

    static void setBackendForTesting(TelephonyBackend backend) {
        testBackend = backend;
        cachedSnap = null;
        cachedAtNs = 0L;
    }

    private static final PhoneHandler PHONE = new PhoneHandler();
    private static final SubHandler SUB = new SubHandler();

    public static IBinder phoneBinder() { return PHONE.binder; }
    public static IBinder subBinder() { return SUB.binder; }

    static JSONObject snapshot() {
        long now = System.nanoTime();
        JSONObject cur = cachedSnap;
        if (cur != null && (now - cachedAtNs) < SNAPSHOT_TTL_NS) return cur;
        JSONObject fresh = new JSONObject();
        try {
            TelephonyBackend backend = testBackend;
            if (backend != null) {
                String res = backend.snapshotJson();
                if (res != null && !res.isEmpty()) {
                    fresh = new JSONObject(res);
                }
            } else {
                Class<?> hostApi = Class.forName("org.saildroid.host.HostApi");
                Object res = hostApi.getMethod("telephonySnapshot").invoke(null);
                if (res instanceof String && !((String) res).isEmpty()) {
                    fresh = new JSONObject((String) res);
                }
            }
        } catch (Throwable ignored) {
        }
        cachedSnap = fresh;
        cachedAtNs = now;
        syncGsmSystemProperties(fresh);
        return fresh;
    }

    public static void warmUpAsync() {
        Thread t = new Thread(new Runnable() {
            @Override public void run() {
                try { snapshot(); } catch (Throwable ignored) {}
            }
        }, "SailDroid-telephony-sync");
        t.setDaemon(true);
        t.start();
    }

    static String mccToCountryIso(String mcc) {
        if (mcc == null || mcc.isEmpty()) return "";
        if ("460".equals(mcc) || "461".equals(mcc)) return "cn";
        if ("310".equals(mcc) || "311".equals(mcc) || "312".equals(mcc) || "313".equals(mcc) || "316".equals(mcc)) return "us";
        if ("234".equals(mcc) || "235".equals(mcc)) return "gb";
        if ("440".equals(mcc) || "441".equals(mcc)) return "jp";
        if ("450".equals(mcc)) return "kr";
        if ("454".equals(mcc)) return "hk";
        if ("455".equals(mcc)) return "mo";
        if ("466".equals(mcc)) return "tw";
        if ("525".equals(mcc)) return "sg";
        if ("262".equals(mcc)) return "de";
        if ("208".equals(mcc)) return "fr";
        if ("222".equals(mcc)) return "it";
        if ("214".equals(mcc)) return "es";
        if ("250".equals(mcc)) return "ru";
        if ("505".equals(mcc)) return "au";
        if ("302".equals(mcc)) return "ca";
        if ("404".equals(mcc) || "405".equals(mcc)) return "in";
        return "";
    }

    static String networkTypeLabel(String tech) {
        if (tech == null) return "Unknown";
        String t = tech.toLowerCase(java.util.Locale.US);
        if ("nr".equals(t) || "5g".equals(t) || "lte".equals(t)) return "LTE";
        if ("hspa".equals(t) || "hspa+".equals(t)) return "HSPAP";
        if ("hsdpa".equals(t)) return "HSDPA";
        if ("hsupa".equals(t)) return "HSUPA";
        if ("umts".equals(t)) return "UMTS";
        if ("edge".equals(t)) return "EDGE";
        if ("gsm".equals(t) || "gprs".equals(t)) return "GPRS";
        return "Unknown";
    }

    private static void setSysPropSafe(String key, String value) {
        if (key == null || value == null) return;
        try {
            android.os.SystemProperties.set(key, value);
        } catch (Throwable ignored) {
        }
    }

    static void syncGsmSystemProperties(JSONObject s) {
        if (s == null || !s.optBoolean("available", false)) return;
        boolean sim = s.optBoolean("simPresent", false);
        boolean simReady = s.optBoolean("simReady", true);
        String simState = !sim ? "ABSENT" : (simReady ? "READY" : "PIN_REQUIRED");
        String mcc = s.optString("mcc", "");
        String mnc = s.optString("mnc", "");
        String simMcc = s.optString("simMcc", "");
        String simMnc = s.optString("simMnc", "");
        if (simMcc.isEmpty()) simMcc = mcc;
        if (simMnc.isEmpty()) simMnc = mnc;
        String opNumeric = (mcc + mnc);
        String simNumeric = (simMcc + simMnc);
        String opAlpha = s.optString("operatorName", "");
        String opIso = mccToCountryIso(mcc);
        String simIso = mccToCountryIso(simMcc);
        setSysPropSafe("gsm.sim.state", simState);
        if (!simNumeric.isEmpty()) setSysPropSafe("gsm.sim.operator.numeric", simNumeric);
        if (!opAlpha.isEmpty()) {
            setSysPropSafe("gsm.sim.operator.alpha", opAlpha);
            setSysPropSafe("gsm.operator.alpha", opAlpha);
        }
        if (!simIso.isEmpty()) setSysPropSafe("gsm.sim.operator.iso-country", simIso);
        if (!opNumeric.isEmpty()) setSysPropSafe("gsm.operator.numeric", opNumeric);
        if (!opIso.isEmpty()) setSysPropSafe("gsm.operator.iso-country", opIso);
        setSysPropSafe("gsm.network.type", networkTypeLabel(s.optString("technology", "")));
        setSysPropSafe("gsm.operator.isroaming", s.optBoolean("roaming", false) ? "true" : "false");
    }

    static int mapTechnology(String tech) {
        if (tech == null) return TelephonyManager.NETWORK_TYPE_UNKNOWN;
        String t = tech.toLowerCase(java.util.Locale.US);
        if ("nr".equals(t) || "5g".equals(t) || "lte".equals(t)) return TelephonyManager.NETWORK_TYPE_LTE;
        if ("hspa".equals(t) || "hspa+".equals(t)) return TelephonyManager.NETWORK_TYPE_HSPAP;
        if ("hsdpa".equals(t)) return TelephonyManager.NETWORK_TYPE_HSDPA;
        if ("hsupa".equals(t)) return TelephonyManager.NETWORK_TYPE_HSUPA;
        if ("umts".equals(t)) return TelephonyManager.NETWORK_TYPE_UMTS;
        if ("edge".equals(t)) return TelephonyManager.NETWORK_TYPE_EDGE;
        if ("gsm".equals(t) || "gprs".equals(t)) return TelephonyManager.NETWORK_TYPE_GPRS;
        return TelephonyManager.NETWORK_TYPE_UNKNOWN;
    }

    static ServiceState currentServiceState() {
        JSONObject s = snapshot();
        ServiceState ss = new ServiceState();
        if (!s.optBoolean("available", false) || !s.optBoolean("online", false)) {
            ss.setStateOutOfService();
            return ss;
        }
        String reg = s.optString("status", "");
        boolean registered = "registered".equalsIgnoreCase(reg) || "roaming".equalsIgnoreCase(reg);
        ss.setState(registered ? ServiceState.STATE_IN_SERVICE : ServiceState.STATE_OUT_OF_SERVICE);
        ss.setRoaming("roaming".equalsIgnoreCase(reg));
        String opName = s.optString("operatorName", "");
        String mcc = s.optString("mcc", "");
        String mnc = s.optString("mnc", "");
        String numeric = (mcc + mnc);
        if (!opName.isEmpty() || !numeric.isEmpty()) {
            ss.setOperatorName(opName, opName, numeric);
        }
        return ss;
    }

    static int currentCallState() {
        return snapshot().optInt("callState", TelephonyManager.CALL_STATE_IDLE);
    }

    private static boolean isDeniedIdentifier(String n) {
        return n.startsWith("getDeviceId") || n.startsWith("getImei")
                || n.startsWith("getMeid") || n.startsWith("getSubscriberId")
                || n.startsWith("getIccSerialNumber") || n.startsWith("getNai")
                || n.startsWith("getLine1Number") || n.startsWith("getSimSerialNumber");
    }

    private static Object safeDefault(Class<?> rt) {
        if (rt == Void.TYPE) return null;
        if (rt == Boolean.TYPE) return Boolean.FALSE;
        if (rt == Integer.TYPE) return Integer.valueOf(0);
        if (rt == Long.TYPE) return Long.valueOf(0L);
        if (rt == Float.TYPE) return Float.valueOf(0f);
        if (rt == Double.TYPE) return Double.valueOf(0d);
        if (rt == List.class) return Collections.emptyList();
        if (rt == String[].class) return new String[0];
        if (rt == int[].class) return new int[0];
        return null;
    }

    private static final class PhoneHandler implements InvocationHandler {
        final Binder binder = new Binder();
        final ITelephony proxy;

        PhoneHandler() {
            proxy = (ITelephony) Proxy.newProxyInstance(
                    ITelephony.class.getClassLoader(),
                    new Class<?>[]{ITelephony.class}, this);
            binder.attachInterface(proxy, "com.android.internal.telephony.ITelephony");
        }

        @Override public Object invoke(Object p, Method m, Object[] args) throws Throwable {
            String n = m.getName();
            if ("asBinder".equals(n)) return binder;
            if ("toString".equals(n)) return "SailDroid oFono ITelephony";
            if ("hashCode".equals(n)) return System.identityHashCode(p);
            if ("equals".equals(n)) return p == args[0];
            if (isDeniedIdentifier(n)) {
                throw new SecurityException("UID " + Binder.getCallingUid()
                        + " has no READ_PHONE_STATE identifier grant");
            }
            JSONObject s = snapshot();
            if ("isIdle".equals(n) || "isIdleForSubscriber".equals(n)) {
                return Boolean.valueOf(s.optInt("callState", 0) == TelephonyManager.CALL_STATE_IDLE);
            }
            if ("isRinging".equals(n) || "isRingingForSubscriber".equals(n)) {
                return Boolean.valueOf(s.optInt("callState", 0) == TelephonyManager.CALL_STATE_RINGING);
            }
            if ("isOffhook".equals(n) || "isOffhookForSubscriber".equals(n)) {
                return Boolean.valueOf(s.optInt("callState", 0) == TelephonyManager.CALL_STATE_OFFHOOK);
            }
            if ("getCallState".equals(n) || "getCallStateForSlot".equals(n)) {
                return Integer.valueOf(s.optInt("callState", TelephonyManager.CALL_STATE_IDLE));
            }
            if ("getNetworkType".equals(n) || "getNetworkTypeForSubscriber".equals(n)
                    || "getDataNetworkType".equals(n) || "getDataNetworkTypeForSubscriber".equals(n)
                    || "getVoiceNetworkTypeForSubscriber".equals(n)) {
                return Integer.valueOf(mapTechnology(s.optString("technology", "")));
            }
            if ("getActivePhoneType".equals(n) || "getActivePhoneTypeForSlot".equals(n)) {
                return Integer.valueOf(s.optBoolean("available", false)
                        ? TelephonyManager.PHONE_TYPE_GSM : TelephonyManager.PHONE_TYPE_NONE);
            }
            if ("hasIccCard".equals(n) || "hasIccCardUsingSlotIndex".equals(n)) {
                return Boolean.valueOf(s.optBoolean("simPresent", false));
            }
            if ("isRadioOn".equals(n) || "isRadioOnForSubscriber".equals(n)) {
                return Boolean.valueOf(s.optBoolean("online", false));
            }
            if ("getServiceStateForSubscriber".equals(n)) {
                return currentServiceState();
            }
            if ("getSignalStrength".equals(n)) {
                return new SignalStrength();
            }
            if ("getDataState".equals(n)) {
                return Integer.valueOf(s.optBoolean("online", false)
                        ? TelephonyManager.DATA_CONNECTED : TelephonyManager.DATA_DISCONNECTED);
            }
            if ("isUserDataEnabled".equals(n) || "getDataEnabled".equals(n)
                    || "isDataEnabled".equals(n) || "isDataConnectivityPossible".equals(n)
                    || "isConcurrentVoiceAndDataAllowed".equals(n)) {
                return Boolean.valueOf(s.optBoolean("available", false) && s.optBoolean("online", false));
            }
            if ("getDataActivationState".equals(n)) {
                return Integer.valueOf((s.optBoolean("available", false) && s.optBoolean("online", false))
                        ? TelephonyManager.SIM_ACTIVATION_STATE_ACTIVATED
                        : TelephonyManager.SIM_ACTIVATION_STATE_UNKNOWN);
            }
            if ("getDataActivity".equals(n)) {
                return Integer.valueOf(TelephonyManager.DATA_ACTIVITY_NONE);
            }
            if ("getDefaultSim".equals(n)) {
                return Integer.valueOf(s.optBoolean("simPresent", false) ? 0 : -1);
            }
            if ("getNetworkOperator".equals(n) || "getNetworkOperatorForPhone".equals(n)) {
                return s.optString("mcc", "") + s.optString("mnc", "");
            }
            if ("getNetworkOperatorName".equals(n) || "getNetworkOperatorNameForPhone".equals(n)) {
                return s.optString("operatorName", "");
            }
            if ("getNetworkCountryIso".equals(n) || "getNetworkCountryIsoForPhone".equals(n)) {
                return mccToCountryIso(s.optString("mcc", ""));
            }
            if ("getSimOperator".equals(n) || "getSimOperatorNumericForPhone".equals(n)) {
                String smcc = s.optString("simMcc", "");
                String smnc = s.optString("simMnc", "");
                if (smcc.isEmpty()) smcc = s.optString("mcc", "");
                if (smnc.isEmpty()) smnc = s.optString("mnc", "");
                return smcc + smnc;
            }
            if ("getSimOperatorName".equals(n) || "getSimOperatorNameForPhone".equals(n)) {
                return s.optString("operatorName", "");
            }
            if ("getSimCountryIso".equals(n) || "getSimCountryIsoForPhone".equals(n)) {
                String smcc = s.optString("simMcc", "");
                if (smcc.isEmpty()) smcc = s.optString("mcc", "");
                return mccToCountryIso(smcc);
            }
            return safeDefault(m.getReturnType());
        }
    }

    private static final class SubHandler implements InvocationHandler {
        final Binder binder = new Binder();
        final ISub proxy;

        SubHandler() {
            proxy = (ISub) Proxy.newProxyInstance(
                    ISub.class.getClassLoader(),
                    new Class<?>[]{ISub.class}, this);
            binder.attachInterface(proxy, "com.android.internal.telephony.ISub");
        }

        private SubscriptionInfo buildActiveSub(JSONObject s) {
            if (!s.optBoolean("simPresent", false)) return null;
            int mcc = 0, mnc = 0;
            try { mcc = Integer.parseInt(s.optString("mcc", "0")); } catch (Throwable ignored) {}
            try { mnc = Integer.parseInt(s.optString("mnc", "0")); } catch (Throwable ignored) {}
            String op = s.optString("operatorName", "Cellular");
            return new SubscriptionInfo(1, "", 0, op, op, 0, 0xFF0077CC, "",
                    s.optBoolean("roaming", false) ? 1 : 0, null, mcc, mnc, "");
        }

        @Override public Object invoke(Object p, Method m, Object[] args) throws Throwable {
            String n = m.getName();
            if ("asBinder".equals(n)) return binder;
            if ("toString".equals(n)) return "SailDroid oFono ISub";
            if ("hashCode".equals(n)) return System.identityHashCode(p);
            if ("equals".equals(n)) return p == args[0];
            JSONObject s = snapshot();
            boolean sim = s.optBoolean("simPresent", false);
            if ("getActiveSubscriptionInfoCount".equals(n)
                    || "getActiveSubscriptionInfoCountMax".equals(n)
                    || "getAllSubInfoCount".equals(n)) {
                return Integer.valueOf(sim ? 1 : 0);
            }
            if ("getActiveSubscriptionInfoList".equals(n) || "getAllSubInfoList".equals(n)) {
                SubscriptionInfo info = buildActiveSub(s);
                return info != null ? Collections.singletonList(info) : Collections.emptyList();
            }
            if ("getActiveSubscriptionInfo".equals(n)
                    || "getActiveSubscriptionInfoForSimSlotIndex".equals(n)) {
                return buildActiveSub(s);
            }
            if ("getActiveSubIdList".equals(n)) {
                return sim ? new int[]{1} : new int[0];
            }
            if ("getSubId".equals(n)) {
                return sim ? new int[]{1} : new int[0];
            }
            if ("getDefaultSubId".equals(n) || "getDefaultDataSubId".equals(n)
                    || "getDefaultVoiceSubId".equals(n) || "getDefaultSmsSubId".equals(n)) {
                return Integer.valueOf(sim ? 1 : -1);
            }
            if ("getSlotIndex".equals(n) || "getPhoneId".equals(n)) {
                return Integer.valueOf(sim ? 0 : -1);
            }
            if ("getSimStateForSlotIndex".equals(n)) {
                if (!sim) return Integer.valueOf(TelephonyManager.SIM_STATE_ABSENT);
                return Integer.valueOf(s.optBoolean("simReady", true)
                        ? TelephonyManager.SIM_STATE_READY : TelephonyManager.SIM_STATE_PIN_REQUIRED);
            }
            if ("isActiveSubId".equals(n)) {
                return Boolean.valueOf(sim && args != null && args.length > 0 && Integer.valueOf(1).equals(args[0]));
            }
            if (n.startsWith("getDefault") && m.getReturnType() == Integer.TYPE) {
                return Integer.valueOf(-1);
            }
            return safeDefault(m.getReturnType());
        }
    }
}
