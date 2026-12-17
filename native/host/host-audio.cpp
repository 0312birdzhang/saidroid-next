#include "host-common.hpp"
#include "sched-policy.hpp"
#include <dlfcn.h>
#include <jni.h>
#include <pulse/pulseaudio.h>
#include <atomic>
#include <chrono>
#include <climits>
#include <condition_variable>
#include <cstdint>
#include <cstdlib>
#include <mutex>
#include <thread>
#include <type_traits>
#include <unordered_map>
#include "audio-connection.hpp"

namespace {
void notify_audio_active_delta(int delta) {
  static auto fn = reinterpret_cast<void (*)(int)>(
      dlsym(RTLD_DEFAULT, "sd_host_audio_active_delta"));
  if (fn) fn(delta);
}

struct SinkInputCheck {
  std::string own_pid;
  bool active = false;
};

void sink_input_cb(pa_context *, const pa_sink_input_info *info, int end, void *data) {
  if (end || !info) return;
  auto *check = static_cast<SinkInputCheck *>(data);
  if (info->corked) return;
  const char *pid_prop = info->proplist ? pa_proplist_gets(info->proplist, PA_PROP_APPLICATION_PROCESS_ID) : nullptr;
  if (pid_prop && check->own_pid == pid_prop) check->active = true;
}
struct QueryData {
  Json result = {{"outputs", Json::array()}, {"inputs", Json::array()}};
  std::string default_sink, default_source;
  std::string route_sink, route_active_port, route_speaker_port, route_earpiece_port;
  struct Connection {
    uint32_t device;
    std::string address;
  };
  std::vector<Connection> connections;

  void port(const char *name, bool input, int available, bool active) {
    uint32_t type = sd_audio_connection::port_device(name ? name : "", input);
    if (type && sd_audio_connection::present(available, active))
      connections.push_back({type, ""});
  }

  void endpoint(pa_proplist *properties, bool input) {
    auto property = [properties](const char *key) {
      const char *value = properties ? pa_proplist_gets(properties, key) : nullptr;
      return std::string(value ? value : "");
    };
    std::string api = property("device.api");
    if (property("device.bus") == "usb") api = "usb";
    uint32_t type = sd_audio_connection::endpoint_device(
        api, property("bluetooth.protocol"), property("api.bluez5.profile"), input);
    std::string address = property("device.string");
    if (address.empty()) address = property("api.bluez5.address");
    if (type) connections.push_back({type, address});
  }
};

struct Query : QueryData {
  pa_mainloop *loop = pa_mainloop_new();
  pa_context *context = nullptr;

  Query(){
    if(!loop)throw std::runtime_error("PulseAudio mainloop allocation failed");
    context=pa_context_new(pa_mainloop_get_api(loop),"SailDroid audio queries");
    if(!context||pa_context_connect(context,nullptr,PA_CONTEXT_NOAUTOSPAWN,nullptr)<0)throw std::runtime_error("Host audio server unavailable");
    auto end=std::chrono::steady_clock::now()+std::chrono::seconds(2);
    while(pa_context_get_state(context)!=PA_CONTEXT_READY){
      auto state=pa_context_get_state(context);
      if(!PA_CONTEXT_IS_GOOD(state)||std::chrono::steady_clock::now()>end)throw std::runtime_error("Host audio connection deadline");
      pa_mainloop_iterate(loop,1,nullptr);
    }
  }
  ~Query(){if(context){pa_context_disconnect(context);pa_context_unref(context);}if(loop)pa_mainloop_free(loop);}
  void wait(pa_operation *op){
    if(!op)throw std::runtime_error("Host audio operation unavailable");
    auto end=std::chrono::steady_clock::now()+std::chrono::seconds(2);
    while(pa_operation_get_state(op)==PA_OPERATION_RUNNING){
      pa_mainloop_iterate(loop,1,nullptr);
      if(std::chrono::steady_clock::now()>end){pa_operation_cancel(op);pa_operation_unref(op);throw std::runtime_error("Host audio query deadline");}
    }
    pa_operation_unref(op);
  }
};
void server(pa_context*,const pa_server_info *info,void *data){auto&q=*static_cast<QueryData*>(data);if(info){q.default_sink=info->default_sink_name?info->default_sink_name:"";q.default_source=info->default_source_name?info->default_source_name:"";}}
std::string property(pa_proplist *properties,const char *name){
  const char *value=properties?pa_proplist_gets(properties,name):nullptr;
  return value?value:"";
}
std::string to_lower_ascii(const char *raw) {
  std::string out;
  if (!raw) return out;
  out.reserve(strlen(raw));
  for (const unsigned char *p = reinterpret_cast<const unsigned char *>(raw); *p; ++p) {
    out.push_back((*p >= 'A' && *p <= 'Z') ? static_cast<char>(*p - 'A' + 'a') : static_cast<char>(*p));
  }
  return out;
}
void sink(pa_context*,const pa_sink_info *info,int end,void *data){
  if(end||!info)return;
  auto &query=*static_cast<QueryData*>(data);
  const std::string sname = info->name ? info->name : "";
  const bool is_default = (query.default_sink == sname);
  Json row={
    {"id",info->index},
    {"name",sname},
    {"description",info->description?info->description:""},
    {"rate",info->sample_spec.rate},
    {"channels",info->sample_spec.channels},
    {"volume",double(pa_cvolume_avg(&info->volume))/PA_VOLUME_NORM},
    {"muted",bool(info->mute)},
    {"active",info->state==PA_SINK_RUNNING},
    {"default",is_default},
    {"device_api",property(info->proplist,"device.api")},
    {"bluetooth_protocol",property(info->proplist,"bluetooth.protocol")},
    {"bluez5_profile",property(info->proplist,"api.bluez5.profile")}
  };
  query.result["outputs"].push_back(row);
  if (is_default) {
    query.route_sink = sname;
    query.route_active_port = (info->active_port && info->active_port->name) ? info->active_port->name : "";
    query.route_speaker_port.clear();
    query.route_earpiece_port.clear();
    for (uint32_t i = 0; i < info->n_ports; ++i) {
      const char *pname = (info->ports[i] && info->ports[i]->name) ? info->ports[i]->name : nullptr;
      if (!pname) continue;
      std::string low = to_lower_ascii(pname);
      if (low == "output-speaker") {
        query.route_speaker_port = pname;
      } else if (query.route_speaker_port.empty() && low.find("speaker") != std::string::npos &&
                 low.find('+') == std::string::npos && low.find("a2dp") == std::string::npos &&
                 low.find("bluetooth") == std::string::npos && low.find("sco") == std::string::npos &&
                 low.find("safe") == std::string::npos && low.find("usb") == std::string::npos &&
                 low.find("hdmi") == std::string::npos) {
        query.route_speaker_port = pname;
      }
      if (low == "output-earpiece") {
        query.route_earpiece_port = pname;
      } else if (query.route_earpiece_port.empty() && low.find("earpiece") != std::string::npos &&
                 low.find('+') == std::string::npos) {
        query.route_earpiece_port = pname;
      }
    }
  }
}
void source(pa_context*,const pa_source_info *i,int end,void *data){if(end||!i||i->monitor_of_sink!=PA_INVALID_INDEX)return;auto&q=*static_cast<QueryData*>(data);Json row={{"id",i->index},{"name",i->name?i->name:""},{"description",i->description?i->description:""},{"rate",i->sample_spec.rate},{"channels",i->sample_spec.channels},{"muted",bool(i->mute)},{"active",i->state==PA_SOURCE_RUNNING},{"default",q.default_source==(i->name?i->name:"")},{"physical",bool(i->flags&PA_SOURCE_HARDWARE)}};q.result["inputs"].push_back(row);}
void connection_sink(pa_context *, const pa_sink_info *info, int end, void *data) {
  if (end || !info) return;
  auto &query = *static_cast<QueryData *>(data);
  query.endpoint(info->proplist, false);
  bool droid = property(info->proplist, "device.api") == "droid-hal";
  for (uint32_t index = 0; index < info->n_ports; index++) {
    auto *port = info->ports[index];
    query.port(port->name, false, droid ? 0 : port->available,
               info->active_port && std::string(info->active_port->name) == port->name);
  }
}

void connection_source(pa_context *, const pa_source_info *info, int end, void *data) {
  if (end || !info || info->monitor_of_sink != PA_INVALID_INDEX) return;
  auto &query = *static_cast<QueryData *>(data);
  query.endpoint(info->proplist, true);
  bool droid = property(info->proplist, "device.api") == "droid-hal";
  for (uint32_t index = 0; index < info->n_ports; index++) {
    auto *port = info->ports[index];
    query.port(port->name, true, droid ? 0 : port->available,
               info->active_port && std::string(info->active_port->name) == port->name);
  }
}

void sink_and_connections(pa_context *, const pa_sink_info *info, int end, void *data) {
  if (end || !info) return;
  sink(nullptr, info, end, data);
  connection_sink(nullptr, info, end, data);
}

void source_and_connections(pa_context *, const pa_source_info *info, int end, void *data) {
  if (end || !info || info->monitor_of_sink != PA_INVALID_INDEX) return;
  source(nullptr, info, end, data);
  connection_source(nullptr, info, end, data);
}

void connection_card(pa_context *, const pa_card_info *info, int end, void *data) {
  if (end || !info) return;
  auto &query = *static_cast<QueryData *>(data);
  bool droid = !property(info->proplist, "droid.hw_module").empty();
  for (uint32_t index = 0; index < info->n_ports; index++) {
    auto *port = info->ports[index];
    // The droid HAL catalogue includes unplugged accessories. Built-in ports
    // can exist without selection, while external routes require selection.
    if (droid) {
      uint32_t output = sd_audio_connection::port_device(port->name ? port->name : "", false);
      uint32_t input = sd_audio_connection::port_device(port->name ? port->name : "", true);
      if (output != 1 && output != 2 && input != 0x80000004u) continue;
    }
    if (port->direction & PA_DIRECTION_OUTPUT)
      query.port(port->name, false, port->available, false);
    if (port->direction & PA_DIRECTION_INPUT)
      query.port(port->name, true, port->available, false);
  }
}

class AudioMonitor {
  std::mutex mutex;
  std::condition_variable cv;
  std::string cached_snapshot;
  std::string cached_route_sink;
  std::string cached_active_port;
  std::string cached_speaker_port;
  std::string cached_earpiece_port;
  bool switched_earpiece = false;
  std::once_flag exit_restore_once;
  std::vector<QueryData::Connection> cached_connections;
  std::unordered_map<uint32_t, int> last_logged_device_state;
  bool last_logged_device_unavailable = false;
  uint64_t generation = 0;
  bool running = false;
  bool ready = false;
  std::string failure_reason;
  pa_mainloop *active_loop = nullptr;
  std::atomic<bool> dirty{false};
  bool reported_playback_active = false;

  void set_playback_active(bool active) {
    if (active == reported_playback_active) return;
    reported_playback_active = active;
    notify_audio_active_delta(active ? 1 : -1);
  }

  static bool wait_op(pa_mainloop *loop, pa_context *ctx, pa_operation *op) {
    if (!op) return false;
    auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (pa_operation_get_state(op) == PA_OPERATION_RUNNING) {
      if (!PA_CONTEXT_IS_GOOD(pa_context_get_state(ctx)) ||
          std::chrono::steady_clock::now() > deadline) {
        pa_operation_cancel(op);
        pa_operation_unref(op);
        return false;
      }
      if (pa_mainloop_iterate(loop, 1, nullptr) < 0) {
        pa_operation_unref(op);
        return false;
      }
    }
    pa_operation_unref(op);
    return true;
  }

  bool refresh(pa_mainloop *loop, pa_context *ctx) {
    QueryData data;
    if (!wait_op(loop, ctx, pa_context_get_server_info(ctx, server, &data)) ||
        !wait_op(loop, ctx, pa_context_get_card_info_list(ctx, connection_card, &data)) ||
        !wait_op(loop, ctx, pa_context_get_sink_info_list(ctx, sink_and_connections, &data)) ||
        !wait_op(loop, ctx, pa_context_get_source_info_list(ctx, source_and_connections, &data)))
      return false;
    SinkInputCheck own_check{std::to_string(getpid()), false};
    if (wait_op(loop, ctx, pa_context_get_sink_input_info_list(ctx, sink_input_cb, &own_check))) {
      set_playback_active(own_check.active);
    }
    std::string serialized = data.result.dump();
    std::lock_guard<std::mutex> lock(mutex);
    cached_snapshot = std::move(serialized);
    cached_route_sink = std::move(data.route_sink);
    cached_active_port = std::move(data.route_active_port);
    cached_speaker_port = std::move(data.route_speaker_port);
    cached_earpiece_port = std::move(data.route_earpiece_port);
    cached_connections = std::move(data.connections);
    ++generation;
    ready = true;
    failure_reason.clear();
    cv.notify_all();
    return true;
  }

  void worker() {
    sd_sched_apply_tier(0, TIER_AUDIO_RT, false);
    pa_mainloop *loop = pa_mainloop_new();
    if (!loop) {
      std::lock_guard<std::mutex> lock(mutex);
      running = false;
      ready = false;
      failure_reason = "PulseAudio mainloop allocation failed";
      cv.notify_all();
      return;
    }
    pa_context *ctx = pa_context_new(pa_mainloop_get_api(loop), "SailDroid audio monitor");
    if (!ctx || pa_context_connect(ctx, nullptr, PA_CONTEXT_NOAUTOSPAWN, nullptr) < 0) {
      if (ctx) pa_context_unref(ctx);
      pa_mainloop_free(loop);
      std::lock_guard<std::mutex> lock(mutex);
      running = false;
      ready = false;
      failure_reason = "Host audio server unavailable";
      cv.notify_all();
      return;
    }
    auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    bool connected = false;
    while (std::chrono::steady_clock::now() <= deadline) {
      auto state = pa_context_get_state(ctx);
      if (state == PA_CONTEXT_READY) { connected = true; break; }
      if (!PA_CONTEXT_IS_GOOD(state) || pa_mainloop_iterate(loop, 1, nullptr) < 0) break;
    }
    if (!connected) {
      pa_context_disconnect(ctx);
      pa_context_unref(ctx);
      pa_mainloop_free(loop);
      std::lock_guard<std::mutex> lock(mutex);
      running = false;
      ready = false;
      failure_reason = "Host audio connection deadline";
      cv.notify_all();
      return;
    }
    pa_context_set_subscribe_callback(
        ctx,
        [](pa_context *, pa_subscription_event_type_t, uint32_t, void *userdata) {
          auto *self = static_cast<AudioMonitor *>(userdata);
          self->dirty.store(true, std::memory_order_release);
        },
        this);
    auto mask = static_cast<pa_subscription_mask_t>(
        PA_SUBSCRIPTION_MASK_SINK | PA_SUBSCRIPTION_MASK_SOURCE |
        PA_SUBSCRIPTION_MASK_SINK_INPUT |
        PA_SUBSCRIPTION_MASK_CARD | PA_SUBSCRIPTION_MASK_SERVER);
    wait_op(loop, ctx, pa_context_subscribe(ctx, mask, nullptr, nullptr));
    {
      std::lock_guard<std::mutex> lock(mutex);
      active_loop = loop;
    }
    if (refresh(loop, ctx)) {
      while (PA_CONTEXT_IS_GOOD(pa_context_get_state(ctx))) {
        if (dirty.exchange(false, std::memory_order_acq_rel)) {
          if (!refresh(loop, ctx)) break;
          continue;
        }
        if (pa_mainloop_iterate(loop, 1, nullptr) < 0) break;
      }
    }
    set_playback_active(false);
    {
      std::lock_guard<std::mutex> lock(mutex);
      active_loop = nullptr;
      running = false;
      ready = false;
      if (failure_reason.empty()) failure_reason = "Host audio server unavailable";
      ++generation;
      cv.notify_all();
    }
    pa_context_disconnect(ctx);
    pa_context_unref(ctx);
    pa_mainloop_free(loop);
  }

  void ensure_locked(std::unique_lock<std::mutex> &lock) {
    if (ready) return;
    if (!running) {
      running = true;
      failure_reason.clear();
      std::thread(&AudioMonitor::worker, this).detach();
    }
    cv.wait_for(lock, std::chrono::milliseconds(2500), [&] { return ready || !running; });
    if (!ready)
      throw std::runtime_error(failure_reason.empty() ? "Host audio server unavailable" : failure_reason);
  }

public:
  void prewarm_async() {
    std::lock_guard<std::mutex> lock(mutex);
    if (!ready && !running) {
      running = true;
      failure_reason.clear();
      std::thread(&AudioMonitor::worker, this).detach();
    }
  }

  std::string snapshot() {
    std::unique_lock<std::mutex> lock(mutex);
    ensure_locked(lock);
    return cached_snapshot;
  }

  std::vector<QueryData::Connection> connections() {
    std::unique_lock<std::mutex> lock(mutex);
    ensure_locked(lock);
    return cached_connections;
  }

  int device_connected(uint32_t device, const std::string &requested, bool *should_log) {
    std::unique_lock<std::mutex> lock(mutex);
    ensure_locked(lock);
    int state = 0;
    for (const auto &row : cached_connections) {
      if (sd_audio_connection::device_matches(device, row.device) &&
          sd_audio_connection::address_matches(requested, row.address)) {
        state = 1;
        break;
      }
    }
    last_logged_device_unavailable = false;
    auto it = last_logged_device_state.find(device);
    if (it == last_logged_device_state.end() || it->second != state) {
      last_logged_device_state[device] = state;
      *should_log = true;
    } else {
      *should_log = false;
    }
    return state;
  }

  bool mark_device_unavailable_logged() {
    std::lock_guard<std::mutex> lock(mutex);
    if (last_logged_device_unavailable) return false;
    last_logged_device_unavailable = true;
    return true;
  }

  uint64_t await_change(uint64_t known, int64_t timeout_ms) {
    std::unique_lock<std::mutex> lock(mutex);
    ensure_locked(lock);
    if (generation == known && timeout_ms > 0) {
      cv.wait_for(lock, std::chrono::milliseconds(timeout_ms),
                  [&] { return generation != known || !ready; });
    }
    if (!ready)
      throw std::runtime_error(failure_reason.empty() ? "Host audio server unavailable" : failure_reason);
    return generation;
  }

  static bool apply_sink_port(const std::string &sink_name, const std::string &port_name) {
    try {
      Query q;
      int ok = 0;
      auto cb = [](pa_context *, int success, void *ud) {
        *static_cast<int *>(ud) = success;
      };
      q.wait(pa_context_set_sink_port_by_name(q.context, sink_name.c_str(), port_name.c_str(), cb, &ok));
      return ok != 0;
    } catch (...) {
      return false;
    }
  }

  void restore_speaker_on_exit() {
    std::string sink_name;
    std::string speaker_port;
    {
      std::lock_guard<std::mutex> lock(mutex);
      if (!switched_earpiece || cached_route_sink.empty() || cached_speaker_port.empty()) return;
      if (cached_active_port != cached_earpiece_port) return;
      sink_name = cached_route_sink;
      speaker_port = cached_speaker_port;
      switched_earpiece = false;
    }
    apply_sink_port(sink_name, speaker_port);
  }

  bool set_earpiece(bool want_earpiece) {
    std::string sink_name;
    std::string target_port;
    {
      std::unique_lock<std::mutex> lock(mutex);
      ensure_locked(lock);
      if (cached_route_sink.empty() || cached_speaker_port.empty() || cached_earpiece_port.empty()) {
        return false;
      }
      // Never override an active external accessory (headset, headphone, BT, USB).
      if (cached_active_port != cached_speaker_port && cached_active_port != cached_earpiece_port) {
        return false;
      }
      target_port = want_earpiece ? cached_earpiece_port : cached_speaker_port;
      if (cached_active_port == target_port) {
        if (!want_earpiece) switched_earpiece = false;
        return true;
      }
      sink_name = cached_route_sink;
    }
    bool ok = apply_sink_port(sink_name, target_port);
    if (ok) {
      std::lock_guard<std::mutex> lock(mutex);
      if (cached_route_sink == sink_name) {
        cached_active_port = target_port;
      }
      switched_earpiece = want_earpiece;
    }
    if (ok && want_earpiece) {
      std::call_once(exit_restore_once, [] {
        std::atexit([] {
          if (AudioMonitor *m = s_exit_monitor) m->restore_speaker_on_exit();
        });
      });
    }
    fprintf(stderr, "SDAUDIO=sink_port|sink=%s|port=%s|ok=%d\n",
            sink_name.c_str(), target_port.c_str(), ok ? 1 : 0);
    return ok;
  }

  static inline AudioMonitor *s_exit_monitor = nullptr;
};

AudioMonitor &audio_monitor() {
  static AudioMonitor monitor;
  AudioMonitor::s_exit_monitor = &monitor;
  return monitor;
}
}
extern "C" JNIEXPORT jstring JNICALL Java_org_saildroid_host_HostApi_audioSnapshot(JNIEnv*e,jclass){
 try{std::string json=audio_monitor().snapshot();return e->NewStringUTF(json.c_str());}
 catch(const std::exception&x){e->ThrowNew(e->FindClass("java/lang/IllegalStateException"),x.what());return nullptr;}
}
extern "C" JNIEXPORT jlong JNICALL Java_org_saildroid_host_HostApi_awaitAudioRouteChange(JNIEnv*e,jclass,jlong known,jlong timeout_ms){
 try{return static_cast<jlong>(audio_monitor().await_change(static_cast<uint64_t>(known),timeout_ms));}
 catch(const std::exception&x){e->ThrowNew(e->FindClass("java/lang/IllegalStateException"),x.what());return known;}
}
extern "C" JNIEXPORT jint JNICALL Java_org_saildroid_host_HostApi_ringerMode(JNIEnv*e,jclass){
 GError*error=nullptr;auto bus=g_bus_get_sync(G_BUS_TYPE_SESSION,nullptr,&error);
 if(!bus){g_clear_error(&error);e->ThrowNew(e->FindClass("java/lang/IllegalStateException"),"Profile service bus unavailable");return 0;}
 auto result=g_dbus_connection_call_sync(bus,"com.nokia.profiled","/com/nokia/profiled","com.nokia.profiled","get_profile",nullptr,G_VARIANT_TYPE("(s)"),G_DBUS_CALL_FLAGS_NONE,1500,nullptr,&error);g_object_unref(bus);
 if(!result){g_clear_error(&error);e->ThrowNew(e->FindClass("java/lang/IllegalStateException"),"Host ringing profile unavailable");return 0;}
 const char*profile=nullptr;g_variant_get(result,"(&s)",&profile);int mode=!strcmp(profile,"silent")?0:2;g_variant_unref(result);return mode;
}
static jint connection_state(JNIEnv *env, jclass, jint device, jstring address) {
  const char *chars = address ? env->GetStringUTFChars(address, nullptr) : nullptr;
  if (address && !chars) return 0;
  std::string requested = chars ? chars : "";
  if (chars) env->ReleaseStringUTFChars(address, chars);
  try {
    bool should_log = false;
    int state = audio_monitor().device_connected(uint32_t(device), requested, &should_log);
    if (should_log) {
      fprintf(stderr, "SDAUDIO=device_connection|device=%u|state=%d|source=pulseaudio-ports\n",
              uint32_t(device), state);
    }
    return state;
  } catch (const std::exception &failure) {
    if (audio_monitor().mark_device_unavailable_logged()) {
      fprintf(stderr, "SDAUDIO=device_connection_unavailable|reason=%s\n", failure.what());
    }
    return 0;
  }
}

static JavaVM *g_audio_jvm = nullptr;
static jclass audio_class;
static jmethodID ports_method, patches_method, stream_method, mic_method, primary_rate_method, primary_frames_method, events_method, focus_change_method;

namespace {
class SailfishAudioFocus {
  static constexpr uint32_t kResourceAudioPlayback = 1u << 0;
  using CallbackFn = void (*)(void *, uint32_t, void *);
  using CreateFn = void *(*)(const char *, uint32_t, uint32_t, uint32_t, CallbackFn, void *);
  using AdviceFn = int (*)(void *, CallbackFn, void *);
  using AudioCfgFn = int (*)(void *, const char *, uint32_t, const char *);
  using BoolSetFn = int (*)(void *);
  using VoidSetFn = void (*)(void *);

  std::mutex mutex;
  std::condition_variable cv;
  bool probed = false;
  bool available = false;
  bool loop_started = false;
  bool wanted = false;
  bool granted = false;
  bool pending_reply = false;
  bool rset_acquired = false;
  uint64_t pending_seq = 0;
  uint32_t in_flight_releases = 0;
  void *active_rset = nullptr;
  std::string current_class = "player";
  std::string rset_class;
  GMainLoop *loop = nullptr;
  void *dl = nullptr;
  void *rset = nullptr;
  CreateFn fn_create = nullptr;
  AdviceFn fn_advice = nullptr;
  AudioCfgFn fn_audio = nullptr;
  BoolSetFn fn_acquire = nullptr;
  BoolSetFn fn_release = nullptr;
  VoidSetFn fn_destroy = nullptr;

  void post_async(GSourceFunc fn) {
    GSource *src = g_idle_source_new();
    g_source_set_callback(src, fn, this, nullptr);
    g_source_attach(src, nullptr);
    g_source_unref(src);
  }

  template <typename Vm>
  static jint attach_thread_compat(Vm *vm, JNIEnv **out) {
    if constexpr (std::is_invocable_v<decltype(&Vm::AttachCurrentThread), Vm *, void **, void *>) {
      return vm->AttachCurrentThread(reinterpret_cast<void **>(out), nullptr);
    } else {
      return vm->AttachCurrentThread(out, nullptr);
    }
  }

  static void notify_java_focus_change(int change) {
    JavaVM *vm = g_audio_jvm;
    jclass cls = audio_class;
    if (!vm || !cls) return;
    JNIEnv *env = nullptr;
    bool attached = false;
    jint st = vm->GetEnv(reinterpret_cast<void **>(&env), JNI_VERSION_1_6);
    if (st == JNI_EDETACHED) {
      if (attach_thread_compat(vm, &env) != JNI_OK || !env) return;
      attached = true;
    } else if (st != JNI_OK || !env) {
      return;
    }
    if (!focus_change_method) {
      focus_change_method = env->GetStaticMethodID(cls, "onHostAudioFocusChanged", "(I)V");
    }
    if (focus_change_method) {
      env->CallStaticVoidMethod(cls, focus_change_method, static_cast<jint>(change));
    }
    if (env->ExceptionCheck()) env->ExceptionClear();
    if (attached) vm->DetachCurrentThread();
  }

  static void on_grant_cb(void *r, uint32_t resources, void *userdata) {
    auto *self = static_cast<SailfishAudioFocus *>(userdata);
    int notify_change = 0;
    {
      std::lock_guard<std::mutex> lock(self->mutex);
      if (r != self->active_rset) return;
      bool now_granted = (resources & kResourceAudioPlayback) != 0;
      if (!now_granted && self->in_flight_releases > 0) {
        // Ignore the asynchronous revocation (resources=0) emitted for our own
        // prior resource_set_release() so an immediate re-acquire is not aborted.
        --self->in_flight_releases;
        self->granted = false;
        return;
      }
      if (now_granted) {
        self->in_flight_releases = 0;
      }
      bool was_granted = self->granted;
      bool was_pending = self->pending_reply;
      self->granted = now_granted;
      if (was_pending) {
        self->pending_reply = false;
        if (!now_granted) self->rset_acquired = false;
      } else if (self->wanted) {
        if (was_granted && !now_granted) {
          self->rset_acquired = false;
          notify_change = -2; // AudioManager.AUDIOFOCUS_LOSS_TRANSIENT
        } else if (!was_granted && now_granted) {
          self->rset_acquired = true;
          notify_change = 1;  // AudioManager.AUDIOFOCUS_GAIN
        }
      }
      self->cv.notify_all();
    }
    if (notify_change != 0) {
      notify_java_focus_change(notify_change);
    }
  }

  static void on_advice_cb(void *, uint32_t, void *) {}

  static gboolean run_acquire_on_glib(gpointer userdata) {
    auto *self = static_cast<SailfishAudioFocus *>(userdata);
    std::string cls;
    {
      std::lock_guard<std::mutex> lock(self->mutex);
      if (!self->wanted) {
        self->pending_reply = false;
        self->cv.notify_all();
        return G_SOURCE_REMOVE;
      }
      cls = self->current_class;
      if (self->rset && self->rset_class == cls && self->rset_acquired && self->granted) {
        self->pending_reply = false;
        self->cv.notify_all();
        return G_SOURCE_REMOVE;
      }
    }
    if (self->rset && self->rset_class != cls) {
      void *old_rset = self->rset;
      self->rset = nullptr;
      self->rset_class.clear();
      {
        std::lock_guard<std::mutex> lock(self->mutex);
        self->active_rset = nullptr;
        self->granted = false;
        self->rset_acquired = false;
        self->in_flight_releases = 0;
      }
      if (self->fn_release) self->fn_release(old_rset);
      if (self->fn_destroy) self->fn_destroy(old_rset);
    }
    if (!self->rset) {
      self->rset = self->fn_create(
          cls.c_str(), kResourceAudioPlayback, 0, 0, &SailfishAudioFocus::on_grant_cb, self);
      if (self->rset) {
        self->rset_class = cls;
        if (self->fn_advice) {
          self->fn_advice(self->rset, &SailfishAudioFocus::on_advice_cb, self);
        }
        if (self->fn_audio) {
          // Sailfish libresource-glib maps NULL/"" to media.name=="" in
          // module-policy-enforcement, leaving AudioTrack/OpenSLES streams in
          // "othermedia" where ohmd mutes/corks them once the resource set is
          // granted. Pass "*" so every stream from this PID joins the group.
          self->fn_audio(self->rset, cls.c_str(), static_cast<uint32_t>(getpid()), "*");
        }
        std::lock_guard<std::mutex> lock(self->mutex);
        self->active_rset = self->rset;
        self->in_flight_releases = 0;
        self->granted = false;
      }
    }
    if (self->rset) {
      std::lock_guard<std::mutex> lock(self->mutex);
      self->rset_acquired = true;
    }
    if (!self->rset || !self->fn_acquire || self->fn_acquire(self->rset) == 0) {
      std::lock_guard<std::mutex> lock(self->mutex);
      self->rset_acquired = false;
      self->granted = false;
      self->pending_reply = false;
      self->in_flight_releases = 0;
      self->cv.notify_all();
    }
    return G_SOURCE_REMOVE;
  }

  static gboolean run_release_on_glib(gpointer userdata) {
    auto *self = static_cast<SailfishAudioFocus *>(userdata);
    void *target = nullptr;
    {
      std::lock_guard<std::mutex> lock(self->mutex);
      if (self->wanted) return G_SOURCE_REMOVE;
      if (!self->rset || !self->rset_acquired) return G_SOURCE_REMOVE;
      self->rset_acquired = false;
      if (self->granted || self->active_rset == self->rset) {
        ++self->in_flight_releases;
      }
      target = self->rset;
    }
    if (target && self->fn_release) {
      self->fn_release(target);
    }
    return G_SOURCE_REMOVE;
  }

  bool ensure_loaded_locked() {
    if (probed) return available;
    probed = true;
    dl = dlopen("libresource-glib.so.0", RTLD_LAZY | RTLD_LOCAL);
    if (!dl) return false;
    fn_create = reinterpret_cast<CreateFn>(dlsym(dl, "resource_set_create"));
    fn_advice = reinterpret_cast<AdviceFn>(dlsym(dl, "resource_set_configure_advice_callback"));
    fn_audio = reinterpret_cast<AudioCfgFn>(dlsym(dl, "resource_set_configure_audio"));
    fn_acquire = reinterpret_cast<BoolSetFn>(dlsym(dl, "resource_set_acquire"));
    fn_release = reinterpret_cast<BoolSetFn>(dlsym(dl, "resource_set_release"));
    fn_destroy = reinterpret_cast<VoidSetFn>(dlsym(dl, "resource_set_destroy"));
    if (!fn_create || !fn_acquire || !fn_release) return false;
    available = true;
    if (!loop_started) {
      loop_started = true;
      loop = g_main_loop_new(nullptr, FALSE);
      std::thread([this]() {
        g_main_loop_run(this->loop);
      }).detach();
    }
    return true;
  }

 public:
  bool acquire(int usage) {
    std::unique_lock<std::mutex> lock(mutex);
    if (!ensure_loaded_locked()) return false;
    const char *cls = "player";
    if (usage == 2 || usage == 3 || usage == 6) cls = "call";
    else if (usage == 4) cls = "alarm";
    else if (usage == 5 || usage == 12) cls = "event";
    else if (usage == 14) cls = "game";
    if (granted && rset_acquired && current_class == cls) {
      wanted = true;
      pending_reply = false;
      ++pending_seq;
      return true;
    }
    current_class = cls;
    wanted = true;
    pending_reply = true;
    const uint64_t my_seq = ++pending_seq;
    post_async(&SailfishAudioFocus::run_acquire_on_glib);
    const bool settled = cv.wait_for(lock, std::chrono::milliseconds(800), [&] {
      return pending_seq != my_seq || !pending_reply;
    });
    if (pending_seq != my_seq) {
      return wanted && granted && current_class == cls;
    }
    if (!granted) {
      const uint32_t rel = in_flight_releases;
      wanted = false;
      pending_reply = false;
      ++pending_seq;
      if (!settled) {
        in_flight_releases = 0;
        post_async(&SailfishAudioFocus::run_release_on_glib);
      }
      fprintf(stderr, "SDAUDIO=host_focus_denied|class=%s|timed_out=%d|in_flight_rel=%u\n",
              cls, settled ? 0 : 1, rel);
      return false;
    }
    return true;
  }

  void release() {
    std::lock_guard<std::mutex> lock(mutex);
    if (!available) return;
    wanted = false;
    pending_reply = false;
    ++pending_seq;
    cv.notify_all();
    post_async(&SailfishAudioFocus::run_release_on_glib);
  }
};

SailfishAudioFocus &sailfish_audio_focus() {
  static SailfishAudioFocus focus;
  return focus;
}
} // namespace

extern "C" JNIEXPORT jboolean JNICALL
Java_org_saildroid_host_HostApi_audioFocusAcquire(JNIEnv *e, jclass, jint usage) {
  if (!g_audio_jvm && e && e->functions && e->functions->GetJavaVM) e->GetJavaVM(&g_audio_jvm);
  return sailfish_audio_focus().acquire(static_cast<int>(usage)) ? JNI_TRUE : JNI_FALSE;
}

extern "C" JNIEXPORT void JNICALL
Java_org_saildroid_host_HostApi_audioFocusRelease(JNIEnv *, jclass) {
  sailfish_audio_focus().release();
}

extern "C" JNIEXPORT jboolean JNICALL
Java_org_saildroid_host_HostApi_setAudioEarpiece(JNIEnv *, jclass, jboolean earpiece) {
  try {
    return audio_monitor().set_earpiece(earpiece == JNI_TRUE) ? JNI_TRUE : JNI_FALSE;
  } catch (...) {
    return JNI_FALSE;
  }
}
static jint ports(JNIEnv*e,jclass,jobject list,jintArray gen){
 if(!ports_method)ports_method=e->GetStaticMethodID(audio_class,"listPorts","(Ljava/util/ArrayList;[I)I");
 return e->CallStaticIntMethod(audio_class,ports_method,list,gen);
}
static jint patches(JNIEnv*e,jclass,jobject list,jintArray gen){
 if(!patches_method)patches_method=e->GetStaticMethodID(audio_class,"listPatches","(Ljava/util/ArrayList;[I)I");
 return e->CallStaticIntMethod(audio_class,patches_method,list,gen);
}
static std::atomic<jint> next_audio_session_id{1};
static std::atomic<jint> next_audio_player_id{1};
static jint fcc(JNIEnv*,jclass){return 8;}
static jint track_min_buffer(JNIEnv*,jclass,jint rate,jint channels,jint encoding){
 if(rate<4000||rate>192000||channels<1||channels>8)return -2;
 int bytes_per_sample=0;
 switch(encoding){
  case 2: bytes_per_sample=2; break; // AudioFormat.ENCODING_PCM_16BIT
  case 3: bytes_per_sample=1; break; // AudioFormat.ENCODING_PCM_8BIT
  case 4: bytes_per_sample=4; break; // AudioFormat.ENCODING_PCM_FLOAT
  default: return -2;
 }
 uint64_t frames=static_cast<uint64_t>(std::max<jint>(1,rate/25));
 uint64_t bytes=frames*static_cast<uint64_t>(channels)*static_cast<uint64_t>(bytes_per_sample);
 return bytes>static_cast<uint64_t>(INT32_MAX)?-2:static_cast<jint>(bytes);
}
static jboolean stream(JNIEnv*e,jclass,jint id,jint ms){
 if(!stream_method)stream_method=e->GetStaticMethodID(audio_class,"streamActive","(II)Z");
 return e->CallStaticBooleanMethod(audio_class,stream_method,id,ms);
}
static jboolean stream_remotely(JNIEnv*,jclass,jint,jint){return JNI_FALSE;}
static jboolean mic(JNIEnv*e,jclass){
 if(!mic_method)mic_method=e->GetStaticMethodID(audio_class,"microphoneMuted","()Z");
 return e->CallStaticBooleanMethod(audio_class,mic_method);
}
static jint primary_rate(JNIEnv*env,jclass){
 if(!primary_rate_method)primary_rate_method=env->GetStaticMethodID(audio_class,"primaryOutputSamplingRate","()I");
 return env->CallStaticIntMethod(audio_class,primary_rate_method);
}
static jint track_output_sample_rate(JNIEnv*env,jclass cls,jint){
 jint rate=primary_rate(env,cls);
 if(env->ExceptionCheck())return 0;
 return rate>0?rate:48000;
}
static jint primary_frames(JNIEnv*env,jclass){
 if(!primary_frames_method)primary_frames_method=env->GetStaticMethodID(audio_class,"primaryOutputFrameCount","()I");
 return env->CallStaticIntMethod(audio_class,primary_frames_method);
}
static jint output_latency(JNIEnv*,jclass,jint){return 40;}
static jint new_session_id(JNIEnv*,jclass){return next_audio_session_id.fetch_add(1,std::memory_order_relaxed);}
static jint new_player_id(JNIEnv*,jclass){return next_audio_player_id.fetch_add(1,std::memory_order_relaxed);}
static jstring get_parameters(JNIEnv*env,jclass,jstring){return env->NewStringUTF("");}
static jint set_parameters(JNIEnv*,jclass,jstring){return 0;}
static jint devices_for_stream(JNIEnv*,jclass,jint){return 2;} // AudioSystem.DEVICE_OUT_SPEAKER
static void events(JNIEnv*e,jobject,jobject ref){
 if(!events_method)events_method=e->GetStaticMethodID(audio_class,"setupEvents","(Ljava/lang/Object;)V");
 e->CallStaticVoidMethod(audio_class,events_method,ref);
}
static void finalize_events(JNIEnv*,jobject){} // weak-owner polling has no native allocation
extern "C" JNIEXPORT void JNICALL Java_SdAudio_nativeInstall(JNIEnv*e,jclass c,jclass channel_owner){
 if(!g_audio_jvm&&e&&e->functions&&e->functions->GetJavaVM)e->GetJavaVM(&g_audio_jvm);
 audio_class=(jclass)e->NewGlobalRef(c);
 ports_method=patches_method=stream_method=mic_method=primary_rate_method=primary_frames_method=events_method=focus_change_method=nullptr;
 JNINativeMethod channels[]={{(char*)"native_get_FCC_8",(char*)"()I",(void*)fcc}};
 if(e->RegisterNatives(channel_owner,channels,1)<0)return;
 jclass audio_track=e->FindClass("android/media/AudioTrack");
 if(audio_track){
  JNINativeMethod track[]={
   {(char*)"native_get_min_buff_size",(char*)"(III)I",(void*)track_min_buffer},
   {(char*)"native_get_output_sample_rate",(char*)"(I)I",(void*)track_output_sample_rate}};
  if(e->RegisterNatives(audio_track,track,sizeof(track)/sizeof(track[0]))<0)return;
 }else if(e->ExceptionCheck()){
  e->ExceptionClear();
 }
 jclass audio_system=e->FindClass("android/media/AudioSystem");
 if(!audio_system)return;
 JNINativeMethod system[]={
  {(char*)"getDeviceConnectionState",(char*)"(ILjava/lang/String;)I",(void*)connection_state},
  {(char*)"getPrimaryOutputSamplingRate",(char*)"()I",(void*)primary_rate},
  {(char*)"getPrimaryOutputFrameCount",(char*)"()I",(void*)primary_frames},
  {(char*)"getOutputLatency",(char*)"(I)I",(void*)output_latency},
  {(char*)"newAudioSessionId",(char*)"()I",(void*)new_session_id},
  {(char*)"newAudioPlayerId",(char*)"()I",(void*)new_player_id},
  {(char*)"getParameters",(char*)"(Ljava/lang/String;)Ljava/lang/String;",(void*)get_parameters},
  {(char*)"setParameters",(char*)"(Ljava/lang/String;)I",(void*)set_parameters},
  {(char*)"listAudioPorts",(char*)"(Ljava/util/ArrayList;[I)I",(void*)ports},
  {(char*)"listAudioPatches",(char*)"(Ljava/util/ArrayList;[I)I",(void*)patches},
  {(char*)"isStreamActive",(char*)"(II)Z",(void*)stream},
  {(char*)"isStreamActiveRemotely",(char*)"(II)Z",(void*)stream_remotely},
  {(char*)"getDevicesForStream",(char*)"(I)I",(void*)devices_for_stream},
  {(char*)"isMicrophoneMuted",(char*)"()Z",(void*)mic}};
 if(e->RegisterNatives(audio_system,system,sizeof(system)/sizeof(system[0]))<0)return;
 JNINativeMethod handler[]={{(char*)"native_setup",(char*)"(Ljava/lang/Object;)V",(void*)events},{(char*)"native_finalize",(char*)"()V",(void*)finalize_events}};
 e->RegisterNatives(e->FindClass("android/media/AudioPortEventHandler"),handler,2);
 audio_monitor().prewarm_async();
}
