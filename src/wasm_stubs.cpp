// WASM stubs for the firmware modules that widget_factory.cpp links
// against. Each function satisfies the public interface declared in
// the corresponding firmware header (subject_registry.h,
// zone_registry.h, notifications_registry.h, net/sk_put.h) but
// substitutes in-process behavior for the espOS SignalK plumbing the
// firmware uses.
//
// What's preserved:
//   - The exact LVGL behavior (subjects feed values into lv_subject_*,
//     observers fire when values change, zone colors map via the same
//     color_for_state).
//   - The exact memory model (subjects survive layout swaps via the
//     same get_or_create cache).
//
// What's replaced:
//   - espos_sk_subscribe -> no-op; values come in through the
//     jlp_set_value_* bridge. espos_sk_put -> Module.jlpPut on the page
//     (jlp_emit_put below), when the page has one.
//   - WS notifications.* delta consumer -> in-memory snapshot the JS
//     bridge populates from a JSON blob.
//   - Zone meta delivery -> JS-supplied table per path.

#include "subject_registry.h"
#include "zone_registry.h"
#include "theme.h"
#include "notifications_registry.h"
#include "net/sk_put.h"
#include "audio/voice_control.h"
#include "audio/chime.h"
#include "net/drop_here.h"
#include "cockpit_hal/ui.h"
#include "esp_timer.h"
#include "espos_sk.h"
#include "espos_cfg_keys.h"
#include "espos_config.h"
#include "net/stream_client.h"

#include <emscripten.h>

#include <ArduinoJson.h>

#include "lvgl.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <deque>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <vector>
#include <unordered_map>

namespace jlp {

// ----- SubjectRegistry --------------------------------------------------

std::optional<SubjectKind> SubjectRegistry::kind_of(
    const std::string& path) const {
  auto it = map_.find(path);
  if (it == map_.end()) return std::nullopt;
  return it->second.entry->kind;
}

lv_subject_t* SubjectRegistry::get_or_create(const std::string& path,
                                             SubjectKind kind) {
  auto it = map_.find(path);
  if (it != map_.end()) {
    if (it->second.entry->kind != kind) return nullptr;
    return it->second.entry->subject;
  }
  auto entry = std::make_unique<SubjectEntry>();
  entry->path = path;
  entry->kind = kind;
  std::memset(entry->str_buf,  0, sizeof(entry->str_buf));
  std::memset(entry->str_prev, 0, sizeof(entry->str_prev));
  // Mirrors the firmware: LVGL owns the subject, the entry keeps the string
  // buffers a STRING subject is handed.
  switch (kind) {
    case SubjectKind::Float:
      entry->subject = lv_subject_create(LV_SUBJECT_TYPE_FLOAT);
      break;
    case SubjectKind::Int:
    case SubjectKind::Bool:
      entry->subject = lv_subject_create(LV_SUBJECT_TYPE_INT);
      break;
    case SubjectKind::String:
      entry->subject = lv_subject_create(LV_SUBJECT_TYPE_STRING);
      if (entry->subject != nullptr) {
        lv_subject_set_string_buffer_static(entry->subject, entry->str_buf,
                                            entry->str_prev,
                                            sizeof(entry->str_buf));
      }
      break;
  }
  if (entry->subject == nullptr) return nullptr;
  // Mirrors the firmware: no reading until the page sends one.
  if (kind == SubjectKind::Float) lv_subject_set_float(entry->subject, kNoReading);
  lv_subject_t* out = entry->subject;
  map_.emplace(path, Slot{std::move(entry)});
  return out;
}

// The page feeds a field subject under its full name
// ("navigation.attitude#roll"), so it is a plain float subject here.
lv_subject_t* SubjectRegistry::get_or_create_field(const std::string& path,
                                                   const std::string& field) {
  return get_or_create(field_key(path, field), SubjectKind::Float);
}

lv_subject_t* SubjectRegistry::lookup(const std::string& path) const {
  auto it = map_.find(path);
  if (it == map_.end()) return nullptr;
  return it->second.entry->subject;
}

std::vector<std::string> SubjectRegistry::paths() const {
  std::vector<std::string> out;
  out.reserve(map_.size());
  for (const auto& kv : map_) out.push_back(kv.first);
  return out;
}

// When the page last sent a value for each path: the firmware's stream
// receipt time. A repeated equal value notifies no observer, and the trend
// widget reads this to tell a steady sensor from a quiet one.
std::unordered_map<std::string, int64_t>& value_rx_us() {
  static std::unordered_map<std::string, int64_t> m;
  return m;
}

void note_value_rx(const char* path) {
  value_rx_us()[path] = esp_timer_get_time();
}

int64_t SubjectRegistry::stream_rx_us(const std::string& path) const {
  auto it = value_rx_us().find(path);
  return it == value_rx_us().end() ? 0 : it->second;
}

// Like the firmware, subjects outlive layouts: widgets of the previous
// layout may still observe one during the swap, and a STRING subject points
// into its entry's buffers. The firmware only drops subscriptions here, and
// WASM has none.
void SubjectRegistry::garbage_collect(const std::set<std::string>&) {}

SubjectRegistry& registry() {
  static SubjectRegistry r;
  return r;
}

// ----- ZoneRegistry -----------------------------------------------------

void ZoneRegistry::hook_sk_ws() { /* no SK in WASM */ }

const Zone* ZoneRegistry::match(const std::string& path,
                                float raw_value) const {
  auto it = map_.find(path);
  if (it == map_.end()) return nullptr;
  const auto& zs = it->second;
  // Mirror firmware semantics: half-open [lower, upper) for all zones
  // except the topmost, which is inclusive so a value sitting exactly
  // on the upper boundary (e.g. full tank 1.0) still tints.
  float top_edge = -1e30f;
  for (const auto& z : zs) if (z.upper > top_edge) top_edge = z.upper;
  for (const auto& z : zs) {
    if (z.lower == z.upper) {
      if (raw_value == z.lower) return &z;
    } else if (raw_value >= z.lower && raw_value < z.upper) {
      return &z;
    } else if (raw_value == z.upper && z.upper == top_edge) {
      return &z;
    }
  }
  return nullptr;
}

const std::string& ZoneRegistry::description(const std::string& path) const {
  static const std::string empty;
  auto it = descriptions_.find(path);
  return it == descriptions_.end() ? empty : it->second;
}

void ZoneRegistry::apply_meta(const std::string& path,
                              const JsonObjectConst& meta) {
  std::vector<Zone> zones;
  JsonArrayConst arr = meta["zones"];
  if (!arr.isNull()) {
    for (JsonObjectConst z : arr) {
      Zone zone;
      zone.lower = z["lower"] | -1e30f;
      zone.upper = z["upper"] |  1e30f;
      const char* s = z["state"] | "nominal";
      if      (!std::strcmp(s, "alert"))     zone.state = ZoneState::Alert;
      else if (!std::strcmp(s, "warn"))      zone.state = ZoneState::Warn;
      else if (!std::strcmp(s, "warning"))   zone.state = ZoneState::Warn;
      else if (!std::strcmp(s, "alarm"))     zone.state = ZoneState::Alarm;
      else if (!std::strcmp(s, "emergency")) zone.state = ZoneState::Emergency;
      else if (!std::strcmp(s, "normal"))    zone.state = ZoneState::Normal;
      else                                   zone.state = ZoneState::Nominal;
      zones.push_back(zone);
    }
  }
  map_[path] = std::move(zones);
  const char* desc = meta["description"] | (const char*)nullptr;
  if (desc) descriptions_[path] = desc;
  // Match firmware: notify the bound subject so observers re-fire
  // and pick up the just-loaded description/zones. build_label
  // pre-seeds its text from description() at construction time,
  // so observer-fire-on-meta no longer overwrites a stale-but-
  // correct rendering with a stale zero — the worry behind the
  // earlier revert.
  lv_subject_t* sub = registry().lookup(path);
  if (sub) lv_subject_notify(sub);
}

ZoneRegistry& zones() {
  static ZoneRegistry r;
  return r;
}

uint32_t color_for_state(ZoneState s) {
  // KEEP IN LOCKSTEP with firmware zone_registry.cpp:color_for_state.
  // The shades come from the theme header both builds share.
  switch (s) {
    case ZoneState::Nominal:
    case ZoneState::Normal:    return theme::state_color(0);
    case ZoneState::Alert:     return theme::state_color(1);
    case ZoneState::Warn:      return theme::state_color(2);
    case ZoneState::Alarm:     return theme::state_color(3);
    case ZoneState::Emergency: return theme::state_color(4);
  }
  return theme::state_color(1);
}

// ----- NotificationsRegistry --------------------------------------------

void NotificationsRegistry::hook_sk_ws() { /* no SK in WASM */ }

void NotificationsRegistry::apply(const std::string& path_after_prefix,
                                  const JsonVariantConst& value) {
  if (value.isNull()) {
    map_.erase(path_after_prefix);
  } else {
    Notification n;
    n.path = path_after_prefix;
    n.message = (const char*)(value["message"] | "");
    n.state = parse_not_state(value["state"] | "normal");
    map_[path_after_prefix] = std::move(n);
  }
  fire_observers();
}

const Notification* NotificationsRegistry::most_severe() const {
  const Notification* best = nullptr;
  uint8_t best_sev = 0;
  for (const auto& kv : map_) {
    if (acked_.count(kv.first)) continue;
    uint8_t sev = (uint8_t)kv.second.state;
    if (sev > best_sev) { best_sev = sev; best = &kv.second; }
  }
  return best;
}

std::vector<Notification>
NotificationsRegistry::snapshot(bool include_cleared) const {
  std::vector<Notification> out;
  out.reserve(map_.size());
  for (const auto& kv : map_) {
    // Match firmware: ack suppresses the alert-overlay popup only,
    // not the list. The bus condition is still live.
    if (!include_cleared) {
      if (kv.second.state == NotState::Normal ||
          kv.second.state == NotState::Nominal) continue;
    }
    out.push_back(kv.second);
  }
  // Sort by severity descending so the worst floats to the top —
  // mirrors firmware behaviour.
  std::sort(out.begin(), out.end(),
            [](const Notification& a, const Notification& b) {
              return (uint8_t)a.state > (uint8_t)b.state;
            });
  return out;
}

bool NotificationsRegistry::acknowledge(const std::string& path_after_prefix) {
  auto it = map_.find(path_after_prefix);
  if (it == map_.end()) return false;
  acked_[path_after_prefix] = it->second.state;
  fire_observers();
  // The firmware answers whether the caller should also send the SK
  // ack delta, and says no for a path it has seen re-assert from the
  // bus. Nothing re-asserts in the preview, so a known path always
  // gets the ack.
  return true;
}

bool NotificationsRegistry::is_acknowledged(
    const std::string& path_after_prefix) const {
  return acked_.count(path_after_prefix) > 0;
}

void NotificationsRegistry::fire_observers() {
  for (auto& s : observers_) {
    if (s.cb) s.cb();
  }
}

NotificationsRegistry& notifications() {
  static NotificationsRegistry r;
  return r;
}

// ----- voice ------------------------------------------------------------
// The voice widgets (voice/PTT, mute_mic, mute_speaker, volume) are
// panel-local: on the device they drive the Wyoming satellite and the audio
// codec. Neither exists here, so the preview keeps the state the widgets read
// back and does nothing else -- enough for the designer to render a tile in
// its correct on/off position and move a slider.

void VoiceControl::set_ptt_held(bool /*held*/) {
  // Forwards to the Wyoming satellite on the device; there is nothing to
  // stream to here, and VoiceControl keeps no PTT state of its own.
}

int VoiceControl::state_code() const {
  // 0 = no orchestrator. The preview has none, and the PTT caption renders
  // its disconnected form, which is the honest thing to show.
  return 0;
}

void VoiceControl::set_speaker_muted(bool muted) { speaker_muted_.store(muted); }
void VoiceControl::set_mic_muted(bool muted) { mic_muted_.store(muted); }

void VoiceControl::set_volume(uint8_t pct, bool /*persist*/) {
  volume_.store(pct > 100 ? 100 : pct);
}

VoiceControl& voice() {
  static VoiceControl v;
  return v;
}

// ----- chime / drop_here ------------------------------------------------
// Both are device actions with no meaning in a preview: there is no speaker
// to chime and no SignalK server to drop an anchor on. The mute state is kept
// because a widget reads it back to draw itself.

void Chime::set_muted(bool muted) { muted_ = muted; }

Chime& chime() {
  static Chime c;
  return c;
}

void drop_anchor_here() {}

// ----- sk_put -----------------------------------------------------------
// In firmware these PUT to the SignalK server. Here they go to the page
// as Module.jlpPut(path, valueJson) and Module.jlpAck(pathAfterPrefix),
// which a browser display turns into its own PUT and ACK delta. A page
// without them (the designer's preview) writes nothing.

}  // namespace jlp

// The callbacks run after the LVGL event that caused them: a page that
// throws, or applies another layout from inside them, must not unwind
// through lv_timer_handler or delete the widget still handling the tap.
EM_JS(void, jlp_emit_put, (const char* path, const char* json), {
  if (typeof Module.jlpPut !== "function") return;
  const p = UTF8ToString(path);
  const v = UTF8ToString(json);
  setTimeout(() => {
    try { Module.jlpPut(p, v); } catch (e) { console.error("jlpPut", e); }
  }, 0);
});

EM_JS(int, jlp_emit_ack, (const char* path), {
  if (typeof Module.jlpAck !== "function") return 0;
  const p = UTF8ToString(path);
  setTimeout(() => {
    try { Module.jlpAck(p); } catch (e) { console.error("jlpAck", e); }
  }, 0);
  return 1;
});

// Module.jlpApi answers whether the server took the request, as a boolean
// or a promise of one; the answer comes back through jlp_api_done. After
// 3 s, as on the panel, the request counts as failed and its AbortSignal
// fires, so the page cancels it before the next one is sent: a slow mode
// change must not land after a later request.
EM_JS(int, jlp_emit_api, (const char* method, const char* path,
                          const char* json, int id), {
  if (typeof Module.jlpApi !== "function") return 0;
  const m = UTF8ToString(method);
  const p = UTF8ToString(path);
  const j = UTF8ToString(json);
  setTimeout(() => {
    let settled = false;
    const abort = new AbortController();
    const done = (ok) => {
      if (settled) return;
      settled = true;
      clearTimeout(deadline);
      Module._jlp_api_done(id, ok ? 1 : 0);
    };
    const deadline = setTimeout(() => {
      console.error("jlpApi: no answer for", m, p);
      abort.abort(new DOMException("jlpApi timed out", "TimeoutError"));
      done(false);
    }, 3000);
    try {
      Promise.resolve(Module.jlpApi(m, p, j, abort.signal)).then(done, (e) => {
        console.error("jlpApi", e);
        done(false);
      });
    } catch (e) {
      console.error("jlpApi", e);
      done(false);
    }
  }, 0);
  return 1;
});

namespace jlp {

namespace {
template <typename T>
void emit_put(const std::string& path, T value) {
  JsonDocument doc;
  doc.set(value);
  std::string json;
  serializeJson(doc, json);
  jlp_emit_put(path.c_str(), json.c_str());
}
}  // namespace

void put_bool(const std::string& p, bool v) { emit_put(p, v); }
void put_int(const std::string& p, int v) { emit_put(p, v); }
void put_float(const std::string& p, float v) { emit_put(p, v); }
void put_string(const std::string& p, const std::string& v) {
  emit_put(p, v.c_str());
}
void put_null(const std::string& p) { jlp_emit_put(p.c_str(), "null"); }
// The REST call itself is the page's: Module.jlpApi(method, path, json,
// signal) sends it as the signed-in user. The page has no queue of its
// own, so a request waits here until the one before it is answered, and
// its steps go one after the other: a mode change then still lands before
// the engage that follows it. An urgent call (Standby) goes out at once,
// as on the panel, under a negative id, and cancels what waits or is
// between steps; a request made after it waits for its answer, so a later
// mode change cannot overtake Standby.
// The page cannot read an answer's body, so `_default` stays unresolved.
namespace {
struct ApiCall {
  std::vector<ApiStep> steps;
  size_t next = 0;
  std::function<void(bool)> done;
  ApiOpts opts;
  double queued_ms;
};
std::deque<ApiCall> g_api_queue;
bool g_api_busy = false;
bool g_api_cancelled = false;  // the call in flight was cancelled
int g_api_id = 0;
int g_urgent_id = 0;
std::map<int, std::function<void(bool)>> g_urgent_done;

bool api_step(ApiCall& c) {
  const ApiStep& st = c.steps[c.next++];
  return jlp_emit_api(st.method, st.path.c_str(), st.json.c_str(),
                      ++g_api_id) != 0;
}

void api_next() {
  while (!g_api_busy && g_urgent_done.empty() && !g_api_queue.empty()) {
    ApiCall& c = g_api_queue.front();
    const double waited = emscripten_get_now() - c.queued_ms;
    if (c.steps.empty() ||
        (c.opts.max_age_ms != 0 && waited > c.opts.max_age_ms)) {
      auto done = std::move(c.done);
      g_api_queue.pop_front();
      if (done) done(false);
      continue;
    }
    g_api_busy = true;
    g_api_cancelled = false;
    if (!api_step(c)) {
      // No page to send it: the designer's preview. Each caller still
      // hears that its request failed.
      g_api_busy = false;
      std::deque<ApiCall> failed;
      failed.swap(g_api_queue);
      for (ApiCall& f : failed) {
        if (f.done) f.done(false);
      }
    }
    return;
  }
}
}  // namespace

void api_request(std::vector<ApiStep> steps, std::function<void(bool)> done,
                 ApiOpts opts) {
  if (opts.urgent) {
    // Keep the call in flight, but let it take no further step; drop what
    // waits behind it. Dropped and cancelled calls never answer, as
    // sk_put.h promises the firmware's callers: Standby overrode them, and
    // a false would tell the helm the autopilot did not answer.
    std::deque<ApiCall> keep;
    if (g_api_busy && !g_api_queue.empty()) {
      keep.push_back(std::move(g_api_queue.front()));
      g_api_cancelled = true;
    }
    g_api_queue.swap(keep);
    for (const ApiStep& st : steps) {
      const int id = --g_urgent_id;
      if (!jlp_emit_api(st.method, st.path.c_str(), st.json.c_str(), id)) {
        if (done) done(false);
        return;
      }
      // Urgent calls are single steps; only the last one answers.
      g_urgent_done[id] = nullptr;
      if (&st == &steps.back()) g_urgent_done[id] = std::move(done);
    }
    return;
  }
  g_api_queue.push_back(
      ApiCall{std::move(steps), 0, std::move(done), opts, emscripten_get_now()});
  api_next();
}

void api_answered(int id, bool ok) {
  if (id < 0) {
    auto it = g_urgent_done.find(id);
    if (it == g_urgent_done.end()) return;
    auto done = std::move(it->second);
    g_urgent_done.erase(it);
    if (done) done(ok);
    api_next();
    return;
  }
  if (!g_api_busy || id != g_api_id || g_api_queue.empty()) return;
  ApiCall& c = g_api_queue.front();
  if (g_api_cancelled) {
    // Cancelled by an urgent call: no answer, see api_request().
    g_api_queue.pop_front();
    g_api_busy = false;
    api_next();
    return;
  }
  if (ok && c.next < c.steps.size()) {
    if (api_step(c)) return;
    ok = false;
  }
  auto done = std::move(c.done);
  g_api_queue.pop_front();
  g_api_busy = false;
  if (done) done(ok);
  api_next();
}
// As on the panel, the caller acks locally first; this only tells the
// server, and answers false when no page is there to do it.
bool put_notification_ack(const std::string& path_after_prefix) {
  return jlp_emit_ack(path_after_prefix.c_str()) != 0;
}

// ----- stream client ----------------------------------------------------
// The MJPEG stream widget's transport. The designer previews stream
// widgets as static labels, so nothing ever starts a stream here; the
// stubs exist so widget_factory.cpp links.

bool stream_client_start(const char* /*host*/, uint16_t /*port*/,
                         uint32_t /*width*/, uint32_t /*height*/,
                         StreamFrameCb /*cb*/) {
  return false;
}
void stream_client_stop() {}
void stream_client_set_paused(bool /*paused*/) {}
bool stream_client_stop_diagnostic() { return false; }
bool stream_client_peer(uint32_t* /*addr_be*/) { return false; }
StreamStats stream_client_stats() { return StreamStats{}; }

}  // namespace jlp

// ----- ESP-IDF / espOS ---------------------------------------------------

extern "C" int64_t esp_timer_get_time(void) {
  return static_cast<int64_t>(emscripten_get_now() * 1000.0);
}

extern "C" esp_err_t espos_sk_get_server(espos_sk_server_t* /*out*/) {
  return ESP_ERR_NOT_FOUND;  // no SignalK client in the preview
}

// The settings store behind the @brightness slider: answer with the
// descriptor default, accept writes, never fire a change. The designer
// feeds the real panel's level through the "@brightness" subject.
extern "C" esp_err_t espos_config_get_i32(const char* /*ns*/, const char* /*key*/,
                                          int32_t* out) {
  if (out) *out = 95;
  return ESP_OK;
}
extern "C" esp_err_t espos_config_set_i32(const char* /*ns*/, const char* /*key*/,
                                          int32_t /*v*/) {
  return ESP_OK;
}
extern "C" esp_err_t espos_config_subscribe(espos_config_change_cb_t /*cb*/,
                                            void* /*arg*/) {
  return ESP_OK;
}

// ----- cockpit_hal::ui --------------------------------------------------
// The firmware marshals work onto its UI task; the preview has one
// thread and LVGL's own timers, so a periodic callback is an lv_timer
// keyed by a handle the caller can cancel.

namespace cockpit_hal {
namespace ui {

namespace {
struct Periodic {
  lv_timer_t* timer;
  std::function<void()> fn;
};
std::map<uint32_t, Periodic>& periodics() {
  static std::map<uint32_t, Periodic> m;
  return m;
}
uint32_t next_handle = 1;
}  // namespace

void post(std::function<void()> fn) {
  if (fn) fn();  // one thread: this is the UI thread
}

DisplayDriver* display() { return nullptr; }  // no backlight to preview on

uint32_t every(uint32_t ms, std::function<void()> fn) {
  const uint32_t h = next_handle++;
  auto& slot = periodics()[h];
  slot.fn = std::move(fn);
  slot.timer = lv_timer_create(
      [](lv_timer_t* t) {
        auto* p = static_cast<Periodic*>(lv_timer_get_user_data(t));
        if (p && p->fn) p->fn();
      },
      ms, &slot);
  return h;
}

void cancel(uint32_t handle) {
  auto& m = periodics();
  auto it = m.find(handle);
  if (it == m.end()) return;
  lv_timer_delete(it->second.timer);
  m.erase(it);
}

}  // namespace ui
}  // namespace cockpit_hal
