// SPDX-License-Identifier: Apache-2.0
//
// The `chart` widget's source in the browser. On the panel, tiles and AIS
// targets come over HTTP from the signalk-espos-charts plugin
// (net/chart_source.cpp); here the page fetches them and hands them in:
//
//   Module.jlpTile(chart, theme, z, x, y)  — asked once per missing tile.
//     The page fetches /plugins/signalk-espos-charts/tiles/<chart>/<theme>/
//     <z>/<x>/<y>, inflates it (zlib, DecompressionStream("deflate")) and
//     calls jlp_map_tile with the 131072 bytes of RGB565, or
//     jlp_map_tile_failed with how long to wait before asking again.
//   Module.jlpTargets(range_m)             — the AIS range a chart wants,
//     0 when none does. The page polls /plugins/signalk-espos-charts/
//     targets?range=<m> and passes each reply to jlp_map_targets.
//
// A page without these callbacks (the designer's preview) gets the plain
// background with the own vessel, as before. These definitions are strong
// and replace the widget's weak defaults, so this file is linked into the
// executable, never into the static library where the weak ones would win.
#include <emscripten.h>

#include <ArduinoJson.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "chart_source.h"
#include "lvgl.h"

// Public in LVGL main, but behind LV_USE_PRIVATE_API in the 9.x releases;
// the function itself has been there since 9.1.
extern "C" void lv_image_cache_drop(const void* src);

// A callback that throws or rejects settles the tile as failed, so it is
// asked for again later instead of staying pending for good; one that has
// already settled it is not touched (jlp_map_tile_failed ignores it).
EM_JS(void, jlp_emit_tile, (const char* chart, const char* theme, int z,
                            int x, int y), {
  if (typeof Module.jlpTile !== "function") return;
  const c = UTF8ToString(chart);
  const t = UTF8ToString(theme);
  const fail = (e) => {
    console.error("jlpTile", e);
    Module.ccall("jlp_map_tile_failed", null,
                 ["string", "string", "number", "number", "number", "number"],
                 [c, t, z, x, y, 5000]);
  };
  setTimeout(() => {
    try {
      Promise.resolve(Module.jlpTile(c, t, z, x, y)).catch(fail);
    } catch (e) {
      fail(e);
    }
  }, 0);
});

EM_JS(int, jlp_has_tile_source, (), {
  return typeof Module.jlpTile === "function" ? 1 : 0;
});

EM_JS(void, jlp_emit_targets, (double range_m), {
  if (typeof Module.jlpTargets !== "function") return;
  setTimeout(() => {
    try { Module.jlpTargets(range_m); } catch (e) { console.error("jlpTargets", e); }
  }, 0);
});

namespace jlp::chart {

namespace {

constexpr size_t kTileBytes = kTileSize * kTileSize * 2;
// A browser has the memory the panel lacks: about three screens of 1080p.
constexpr size_t kCacheTiles = 96;
constexpr int kMaxTargets = 40;
constexpr size_t kMaxFailed = 256;
constexpr int kRetryBadMs = 60000;

struct Slot {
  std::unique_ptr<uint8_t[]> px;
  lv_image_dsc_t dsc{};
  uint32_t used = 0;
};

std::map<std::string, Slot> g_cache;
uint32_t g_use = 0;
std::map<std::string, bool> g_pending;
std::map<std::string, double> g_failed;  // key -> retry after (ms)
std::vector<Target> g_targets;
std::map<const void*, float> g_owners;
float g_range = 0.f;
void (*g_listener)() = nullptr;
lv_timer_t* g_retry_timer = nullptr;

void notify() {
  if (g_listener) g_listener();
}

const char* theme_name(Theme t) {
  switch (t) {
    case Theme::Night: return "night";
    case Theme::Dark: return "dark";
    default: return "day";
  }
}

std::string key_of(const char* chart, const char* theme, int z, long x,
                   long y) {
  char buf[96];
  snprintf(buf, sizeof buf, "%s/%s/%d/%ld/%ld", chart, theme, z, x, y);
  return buf;
}

void mark_failed(const std::string& key, double until) {
  if (g_failed.size() >= kMaxFailed) {
    const double now = emscripten_get_now();
    bool expired = false;
    for (auto it = g_failed.begin(); it != g_failed.end();) {
      if (it->second <= now) {
        it = g_failed.erase(it);
        expired = true;
      } else {
        ++it;
      }
    }
    // The retry timer will not see these any more, and only a redraw asks
    // for them again.
    if (expired) notify();
  }
  // Still full of live waits: give up the one closest to its end, which is
  // asked for again at most that much early. A screen shows a few dozen
  // tiles, so this needs hundreds of failing ones at once.
  if (g_failed.size() >= kMaxFailed) {
    auto soonest = g_failed.begin();
    for (auto it = g_failed.begin(); it != g_failed.end(); ++it) {
      if (it->second < soonest->second) soonest = it;
    }
    g_failed.erase(soonest);
  }
  g_failed[key] = until;
}

void evict_one() {
  auto oldest = g_cache.begin();
  for (auto it = g_cache.begin(); it != g_cache.end(); ++it) {
    if (it->second.used < oldest->second.used) oldest = it;
  }
  if (oldest == g_cache.end()) return;
  lv_image_cache_drop(&oldest->second.dsc);
  g_cache.erase(oldest);
}

}  // namespace

const lv_image_dsc_t* tile(const TileId& id) {
  const char* theme = theme_name(id.theme);
  const std::string key = key_of(id.chart, theme, id.z, (long)id.x, (long)id.y);
  auto hit = g_cache.find(key);
  if (hit != g_cache.end()) {
    hit->second.used = ++g_use;
    return &hit->second.dsc;
  }
  if (!jlp_has_tile_source() || g_pending.count(key)) return nullptr;
  auto failed = g_failed.find(key);
  if (failed != g_failed.end()) {
    if (failed->second > emscripten_get_now()) return nullptr;
    g_failed.erase(failed);
  }
  g_pending[key] = true;
  jlp_emit_tile(id.chart, theme, id.z, (int)id.x, (int)id.y);
  return nullptr;
}

const std::vector<Target>& targets() { return g_targets; }

void want_targets(const void* owner, float range_m) {
  if (range_m > 0.f) g_owners[owner] = range_m;
  else g_owners.erase(owner);
  float range = 0.f;
  for (const auto& [o, r] : g_owners) range = std::max(range, r);
  if (range == g_range) return;
  g_range = range;
  if (range <= 0.f && !g_targets.empty()) {
    g_targets.clear();
    notify();
  }
  jlp_emit_targets(range);
}

void set_change_listener(void (*fn)()) {
  g_listener = fn;
  // A tile that failed is asked for again once its wait is over, which
  // takes a redraw; the widgets redraw on their own only on new data.
  if (!g_retry_timer) {
    g_retry_timer = lv_timer_create(
        [](lv_timer_t*) {
          const double now = emscripten_get_now();
          bool expired = false;
          for (auto it = g_failed.begin(); it != g_failed.end();) {
            if (it->second <= now) {
              it = g_failed.erase(it);
              expired = true;
            } else {
              ++it;
            }
          }
          if (expired) notify();
        },
        5000, nullptr);
  }
}

}  // namespace jlp::chart

using namespace jlp::chart;

extern "C" {

// One inflated tile: 256 x 256 RGB565 little endian, row by row.
EMSCRIPTEN_KEEPALIVE
int jlp_map_tile(const char* chart, const char* theme, int z, int x, int y,
                 const uint8_t* px, int len) {
  const std::string key = key_of(chart, theme, z, x, y);
  g_pending.erase(key);
  if (!px || len != (int)kTileBytes) {
    mark_failed(key, emscripten_get_now() + kRetryBadMs);
    return -1;
  }
  auto existing = g_cache.find(key);
  if (existing != g_cache.end()) {
    lv_image_cache_drop(&existing->second.dsc);
    g_cache.erase(existing);
  }
  while (g_cache.size() >= kCacheTiles) evict_one();
  Slot& s = g_cache[key];
  s.px.reset(new uint8_t[kTileBytes]);
  memcpy(s.px.get(), px, kTileBytes);
  s.used = ++g_use;
  s.dsc.header.magic = LV_IMAGE_HEADER_MAGIC;
  s.dsc.header.cf = LV_COLOR_FORMAT_RGB565;
  s.dsc.header.w = kTileSize;
  s.dsc.header.h = kTileSize;
  s.dsc.header.stride = kTileSize * 2;
  s.dsc.data_size = kTileBytes;
  s.dsc.data = s.px.get();
  notify();
  return 0;
}

// The tile could not be had: asked for again after `retry_ms`. A tile
// that is not pending any more (delivered, or already failed) is left as
// it is.
EMSCRIPTEN_KEEPALIVE
void jlp_map_tile_failed(const char* chart, const char* theme, int z, int x,
                         int y, int retry_ms) {
  const std::string key = key_of(chart, theme, z, x, y);
  if (!g_pending.erase(key)) return;
  mark_failed(key, emscripten_get_now() + std::max(retry_ms, 1000));
}

// The plugin's /targets reply as it came, or "" to drop the targets.
EMSCRIPTEN_KEEPALIVE
void jlp_map_targets(const char* json) {
  std::vector<Target> list;
  if (json && *json) {
    JsonDocument filter;
    JsonObject f = filter["targets"][0].to<JsonObject>();
    for (const char* k : {"latitude", "longitude", "cog", "sog", "heading",
                          "danger", "lost", "name"}) {
      f[k] = true;
    }
    JsonDocument doc;
    if (deserializeJson(doc, json, DeserializationOption::Filter(filter))) {
      return;
    }
    auto num = [](JsonVariantConst v) {
      return v.is<float>() ? v.as<float>() : NAN;
    };
    for (JsonObjectConst t : doc["targets"].as<JsonArrayConst>()) {
      if (!t["latitude"].is<float>() || !t["longitude"].is<float>()) continue;
      Target x{};
      x.latitude = t["latitude"];
      x.longitude = t["longitude"];
      x.cog = num(t["cog"]);
      x.sog = num(t["sog"]);
      x.heading = num(t["heading"]);
      const char* danger = t["danger"] | "none";
      x.danger = !strcmp(danger, "alarm")  ? Danger::Alarm
                 : !strcmp(danger, "warn") ? Danger::Warn
                                           : Danger::None;
      x.lost = t["lost"] | false;
      snprintf(x.name, sizeof x.name, "%s", t["name"] | "");
      list.push_back(x);
      if ((int)list.size() >= kMaxTargets) break;
    }
  }
  if (g_range <= 0.f) list.clear();
  g_targets.swap(list);
  notify();
}

}  // extern "C"
