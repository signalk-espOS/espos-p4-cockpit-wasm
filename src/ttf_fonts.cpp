// SPDX-License-Identifier: Apache-2.0
//
// TrueType text for a scaled layout. The panel has Montserrat at five
// compiled sizes; a layout drawn at twice its size on a Retina screen needs
// 28 to 72 px, which no bitmap set covers. The same face (LVGL's
// Montserrat Medium, the one fonts/jlp_fonts.h is generated from) is
// rendered by Tiny TTF at the exact size instead, one font per size.
// At scale 1 the player keeps the compiled bitmaps, so the designer's
// preview stays the panel's pixels.

#include "ttf_fonts.h"

#include <map>

#include "lvgl.h"
#include "scale.h"

extern "C" const unsigned char jlp_montserrat_medium_ttf[];
extern "C" const unsigned int jlp_montserrat_medium_ttf_len;
#ifdef JLP_HAS_ICONS
extern "C" const unsigned char jlp_icons_ttf[];
extern "C" const unsigned int jlp_icons_ttf_len;
#endif

namespace {

// Sizes a page has asked for. A screen moved between two densities
// collects a handful; each holds only its glyph cache.
std::map<int32_t, lv_font_t*>& fonts() {
  static std::map<int32_t, lv_font_t*> m;
  return m;
}

const lv_font_t* ttf_font(int32_t screen_px) {
  // jlp_set_scale allows 0.25 to 8, so every size the factor produces is
  // drawn as asked; only nonsense below a pixel is lifted.
  if (screen_px < 1) screen_px = 1;
  auto it = fonts().find(screen_px);
  if (it != fonts().end()) return it->second;
  lv_font_t* f = lv_tiny_ttf_create_data(jlp_montserrat_medium_ttf,
                                         jlp_montserrat_medium_ttf_len,
                                         screen_px);
  if (!f) return nullptr;
  // Montserrat has no LV_SYMBOL_* icons; the compiled font of the nearest
  // size has them, from LVGL's built-in symbol font.
  f->fallback = jlp::compiled_font(screen_px);
  fonts()[screen_px] = f;
  return f;
}

#ifdef JLP_HAS_ICONS
// The tab icons at the exact size, as ttf_font does for text: the
// compiled icon fonts stop at 36 px.
const lv_font_t* icon_font(int32_t screen_px) {
  static std::map<int32_t, lv_font_t*> m;
  if (screen_px < 1) screen_px = 1;
  auto it = m.find(screen_px);
  if (it != m.end()) return it->second;
  lv_font_t* f = lv_tiny_ttf_create_data(jlp_icons_ttf, jlp_icons_ttf_len, screen_px);
  if (!f) return nullptr;
  m[screen_px] = f;
  return f;
}
#endif

}  // namespace

void jlp_ttf_install() {
  jlp::scale::g_font_source = ttf_font;
#ifdef JLP_HAS_ICONS
  jlp::scale::g_icon_source = icon_font;
#endif
}
