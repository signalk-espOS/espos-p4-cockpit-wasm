# LVGL-WASM JLP preview. Builds widget_factory.cpp (from the firmware
# repo) + LVGL via emscripten so the designer can render layouts
# pixel-perfectly against the same code path the device runs.
#
# This spike only compiles a smoke-test main.c with a single arc. Once
# the toolchain is verified we extend it to pull in widget_factory.cpp
# and the JSON apply pipeline.
#
# Build:
#   source ~/emsdk/emsdk_env.sh
#   cmake -B build -S . -DCMAKE_TOOLCHAIN_FILE=$EMSDK/upstream/emscripten/cmake/Modules/Platform/Emscripten.cmake
#   cmake --build build

cmake_minimum_required(VERSION 3.20)
project(jlp_wasm C CXX)

set(CMAKE_C_STANDARD 17)
set(CMAKE_CXX_STANDARD 17)

# Point LVGL at our lv_conf.h (sits in src/).
add_compile_definitions(LV_CONF_INCLUDE_SIMPLE)
include_directories(${CMAKE_SOURCE_DIR}/src)

# The firmware checkout we build against. Overridable so this does not depend
# on a particular directory name next door.
set(FW_CHECKOUT "${CMAKE_SOURCE_DIR}/../espos-p4-cockpit" CACHE PATH
    "espos-p4-cockpit checkout to take LVGL, ArduinoJson and the JLP sources from")

# LVGL source — share with the firmware checkout so we stay in lockstep.
# ESP-IDF's component manager puts it in managed_components/.
set(LVGL_ROOT "${FW_CHECKOUT}/managed_components/lvgl__lvgl")
if(NOT EXISTS "${LVGL_ROOT}/lvgl.h")
  message(FATAL_ERROR
    "LVGL not found at ${LVGL_ROOT}. "
    "Build the firmware once first so the component manager fetches it.")
endif()

file(GLOB_RECURSE LVGL_SOURCES
  "${LVGL_ROOT}/src/*.c"
  "${LVGL_ROOT}/src/*.cpp")

# Drop arch-specific .S asm (helium etc.); emscripten doesn't speak it.
list(FILTER LVGL_SOURCES EXCLUDE REGEX "/helium/")
list(FILTER LVGL_SOURCES EXCLUDE REGEX "_neon\\.c$")

add_library(lvgl STATIC ${LVGL_SOURCES})
target_include_directories(lvgl PUBLIC "${LVGL_ROOT}" "${LVGL_ROOT}/src")

# Firmware sources we reuse verbatim (single source of truth: any
# widget code change must benefit both target and preview).
set(FW_ROOT     "${FW_CHECKOUT}/main/jlp")
set(JSON_ROOT   "${FW_CHECKOUT}/managed_components/bblanchon__arduinojson/src")
if(NOT EXISTS "${FW_ROOT}/widgets/widget_factory.cpp")
  message(FATAL_ERROR "widget_factory.cpp not found at ${FW_ROOT}")
endif()
if(NOT EXISTS "${FW_ROOT}/layout/layout_player.cpp")
  message(FATAL_ERROR
    "layout_player.cpp not found at ${FW_ROOT}/layout: the runtime needs "
    "espos-p4-cockpit with the shared LayoutPlayer (#225).")
endif()
if(NOT EXISTS "${JSON_ROOT}/ArduinoJson.h")
  message(FATAL_ERROR "ArduinoJson not found at ${JSON_ROOT} — build the firmware once.")
endif()

# The firmware's Latin-1 Montserrat fonts (main/jlp/fonts). Globbed, so a
# checkout from before they existed still builds.
file(GLOB FW_FONTS CONFIGURE_DEPENDS "${FW_ROOT}/fonts/*.c")

# `out` is `path` if that file exists, else empty. The build reconfigures
# when the file comes or goes, which a plain EXISTS check would not
# notice. Glob characters in the checkout's path are taken literally.
function(watched_file out path)
  string(REGEX REPLACE "([[*?])" "[\\1]" pattern "${path}")
  file(GLOB found CONFIGURE_DEPENDS "${pattern}")
  set(${out} "${found}" PARENT_SCOPE)
endfunction()

# The TrueType face a scaled layout draws its text in: Montserrat Medium
# (SIL OFL 1.1), the file the firmware's bitmap fonts come from. The
# firmware keeps it in main/jlp/fonts since LVGL 9.6.1 stopped shipping
# it; an older checkout still has LVGL's copy.
watched_file(TTF_SOURCE "${FW_ROOT}/fonts/Montserrat-Medium.ttf")
if(NOT TTF_SOURCE)
  watched_file(TTF_SOURCE
    "${LVGL_ROOT}/scripts/generators/built_in_font/Montserrat-Medium.ttf")
endif()
if(NOT TTF_SOURCE)
  message(FATAL_ERROR "Montserrat-Medium.ttf not found in ${FW_ROOT}/fonts or LVGL's scripts")
endif()
set(TTF_C "${CMAKE_BINARY_DIR}/montserrat_medium_ttf.c")
add_custom_command(
  OUTPUT "${TTF_C}"
  COMMAND "${CMAKE_COMMAND}" -DINPUT=${TTF_SOURCE} -DOUTPUT=${TTF_C}
          -DNAME=jlp_montserrat_medium_ttf -P "${CMAKE_SOURCE_DIR}/cmake/embed.cmake"
  DEPENDS "${TTF_SOURCE}" "${CMAKE_SOURCE_DIR}/cmake/embed.cmake"
  VERBATIM)

# The tab icons (main/jlp/icons): their TrueType font for a scaled layout,
# as Montserrat above is for text, and their list with each outline, which
# jlp_icons() hands the designer for its picker. A checkout from before
# the icons builds without both.
watched_file(ICON_TTF "${FW_ROOT}/icons/jlp_icons.ttf")
watched_file(ICON_JSON "${FW_ROOT}/icons/jlp_icons.json")
set(ICON_SRCS "")
if(ICON_TTF AND ICON_JSON)
  set(ICON_TTF_C "${CMAKE_BINARY_DIR}/jlp_icons_ttf.c")
  set(ICON_JSON_C "${CMAKE_BINARY_DIR}/jlp_icons_json.c")
  add_custom_command(
    OUTPUT "${ICON_TTF_C}"
    COMMAND "${CMAKE_COMMAND}" -DINPUT=${ICON_TTF} -DOUTPUT=${ICON_TTF_C}
            -DNAME=jlp_icons_ttf -P "${CMAKE_SOURCE_DIR}/cmake/embed.cmake"
    DEPENDS "${ICON_TTF}" "${CMAKE_SOURCE_DIR}/cmake/embed.cmake"
    VERBATIM)
  add_custom_command(
    OUTPUT "${ICON_JSON_C}"
    COMMAND "${CMAKE_COMMAND}" -DINPUT=${ICON_JSON} -DOUTPUT=${ICON_JSON_C}
            -DNAME=jlp_icons_json -DTERMINATE=1 -P "${CMAKE_SOURCE_DIR}/cmake/embed.cmake"
    DEPENDS "${ICON_JSON}" "${CMAKE_SOURCE_DIR}/cmake/embed.cmake"
    VERBATIM)
  set(ICON_SRCS "${ICON_TTF_C}" "${ICON_JSON_C}")
endif()

# Every widget source: widget_factory.cpp and the families beside it
# (sail_widgets.cpp, ...). Globbed, so a checkout from before a family
# existed still builds.
file(GLOB FW_WIDGETS CONFIGURE_DEPENDS "${FW_ROOT}/widgets/*.cpp")

add_library(jlp_widgets STATIC
  ${FW_WIDGETS}
  "${FW_ROOT}/layout/layout_player.cpp"
  "${FW_ROOT}/notifications_registry.cpp"
  "${FW_ROOT}/alert_overlay.cpp"
  ${FW_FONTS}
  "${CMAKE_SOURCE_DIR}/src/wasm_stubs.cpp"
  "${CMAKE_SOURCE_DIR}/src/ttf_fonts.cpp"
  "${TTF_C}"
  ${ICON_SRCS})
if(ICON_SRCS)
  target_compile_definitions(jlp_widgets PUBLIC JLP_HAS_ICONS=1)
endif()
target_include_directories(jlp_widgets PUBLIC
  # Shim dir first: satisfies notifications_registry.h's vestigial
  # freertos/*.h includes and the esp_log / espos_sk ones of the firmware
  # sources compiled above, without forking them.
  "${CMAKE_SOURCE_DIR}/src/shim"
  "${FW_ROOT}"
  "${FW_ROOT}/widgets"
  "${FW_ROOT}/audio"
  # chime.h pulls espos_audio/audio_driver.h since the espOS port. Only the
  # header is needed here -- the driver itself belongs to the device.
  "${FW_CHECKOUT}/espos/components/espos_audio/include"
  "${JSON_ROOT}")
target_link_libraries(jlp_widgets PUBLIC lvgl)
# ArduinoJson uses some Arduino macros around String which we don't
# need; the header is otherwise pure C++17.
target_compile_definitions(jlp_widgets PRIVATE
  ARDUINOJSON_ENABLE_STD_STRING=1
  ARDUINOJSON_ENABLE_ARDUINO_STRING=0)

# JLP-WASM entry: layout JSON in, LVGL pixels out.
# wasm_chart.cpp replaces the chart widget's weak defaults, so it goes into
# the executable: from the static library the weak ones would win.
add_executable(jlp_wasm src/main.cpp src/wasm_chart.cpp)
target_link_libraries(jlp_wasm PRIVATE lvgl jlp_widgets)
target_compile_definitions(jlp_wasm PRIVATE
  ARDUINOJSON_ENABLE_STD_STRING=1
  ARDUINOJSON_ENABLE_ARDUINO_STRING=0)

# Emscripten link flags:
#  - USE_SDL=2          : pull in SDL2 (emscripten port; talks to <canvas>)
#  - INITIAL_MEMORY     : LVGL + our buffers fit in 32 MB
#  - EXPORTED_RUNTIME   : ccall/cwrap so JS can drive us
#  - MODULARIZE         : emit a factory function we can import as a module
#  - EXPORT_ES6 / ENVIRONMENT=web : ES module suitable for Vite import
target_link_options(jlp_wasm PRIVATE
  "-sUSE_SDL=2"
  "-sINITIAL_MEMORY=33554432"
  "-sALLOW_MEMORY_GROWTH=1"
  "-sEXPORTED_RUNTIME_METHODS=['ccall','cwrap','HEAPU8','UTF8ToString','stringToUTF8','lengthBytesUTF8','allocateUTF8']"
  "-sEXPORTED_FUNCTIONS=['_jlp_init','_jlp_resize','_jlp_apply_layout','_jlp_set_value_float','_jlp_set_value_int','_jlp_set_value_bool','_jlp_set_value_string','_jlp_set_value_null','_jlp_api_done','_jlp_set_path_meta','_jlp_set_notifications','_jlp_set_alerts','_jlp_set_theme','_jlp_run_layout','_jlp_select_screen','_jlp_set_read_only','_jlp_pointer','_jlp_set_scale','_jlp_set_see_through','_jlp_set_glass','_jlp_widget_catalog','_jlp_icons','_jlp_map_tile','_jlp_map_tile_failed','_jlp_map_targets','_malloc','_free']"
  "-sNO_EXIT_RUNTIME=1"
  "-sINVOKE_RUN=0"
  "-sMODULARIZE=1"
  "-sEXPORT_ES6=1"
  "-sENVIRONMENT=web"
  "-sEXPORT_NAME=createJlpWasm"
  "-O2")
target_compile_options(jlp_wasm PRIVATE -sUSE_SDL=2)
target_compile_options(lvgl PRIVATE -sUSE_SDL=2)

set_target_properties(jlp_wasm PROPERTIES
  SUFFIX ".js"
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_SOURCE_DIR}/public")
