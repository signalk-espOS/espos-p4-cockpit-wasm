# espos-p4-cockpit-wasm

LVGL + JLP widget factory compiled to WebAssembly. Renders the
**same `widget_factory.cpp`** the device runs, byte-for-byte, into
an HTML `<canvas>` via SDL2 (emscripten port).

Purpose: pixel-perfect designer preview without a connected device.
The designer drops layout JSON in and gets back the same pixels the
P4 panel would draw — no SVG approximation, no font drift, no
LVGL-version skew.

This is the default preview mode in
[signalk-hmi-designer](https://github.com/signalk-espOS/signalk-espos-hmi-designer);
the live-mirror mode (HTTP-polled `/screenshot?fmt=jpeg` from a real
device) is the fallback when a panel happens to be connected.

## Layout

- `src/main.cpp` — JS bridge: `jlp_init(w, h)`, `jlp_resize(w, h)`,
  `jlp_apply_layout(json)`, `jlp_set_value_float/int/bool(path, v)`,
  `jlp_set_path_meta(path, meta_json)` (zones, description, and `updateContract`/`timeout` for the stale check),
  `jlp_set_notifications(snapshot_json)`, `jlp_set_theme(mode)`
  (`auto`, `day`, `dark` or `night`, as the panel's own setting would
  pick it; rebuilds the last layout). Disables SDL's
  global keyboard / mouse capture so the canvas doesn't fight the
  designer page for input.
- `src/wasm_chart.cpp` — the `chart` widget's tiles and AIS targets,
  handed in by the page (`jlp_map_tile`, `jlp_map_tile_failed`,
  `jlp_map_targets`; asked for through `Module.jlpTile` and
  `Module.jlpTargets`). Linked into the executable so it replaces the
  widget's weak defaults.
- `src/wasm_stubs.cpp` — in-process implementations of the firmware's
  `SubjectRegistry`, `ZoneRegistry`,
  `net/sk_put.h`. Identical interfaces, no espOS / SignalK
  plumbing — values come from JS via `jlp_set_value_*`.
- `src/lv_conf.h` — LVGL config mirroring the firmware's
  `components/cockpit_hal/lv_conf.h`. Anything pixel-affecting
  (color depth, theme, fonts, `LV_USE_FLOAT`) must stay in lockstep.
- `public/` — build output (`jlp_wasm.js`, `jlp_wasm.wasm`) + a
  standalone `index.html` smoke test.
- `CMakeLists.txt` — pulls LVGL + `widget_factory.cpp` from the
  firmware's ESP-IDF checkout (`managed_components/`, `main/jlp/`),
  so versions never drift.

## Build

```bash
source ~/emsdk/emsdk_env.sh
emcmake cmake -B build -S .
cmake --build build -j
```

Outputs `public/jlp_wasm.js` (175 KB) + `public/jlp_wasm.wasm`
(~1.6 MB).

## Running a display

A browser display (signalk-espos-hmi) runs the layout instead of
previewing it, through the firmware's own `LayoutPlayer`: every screen,
the tab strip and page swipes, touch in and writes out.

```js
const mod = await createJlpWasm({
  canvas,
  jlpPut: (path, valueJson) => { /* PUT to Signal K */ },
  // The alert overlay's ACK (see _jlp_set_alerts below).
  jlpAck: (pathAfterPrefix) => { /* state: normal delta */ },
  // REST of the v2 APIs (the autopilot): send as the signed-in user,
  // answer true for a 2xx. One at a time; the next waits for the answer.
  // After 3 s the call counts as failed and `signal` aborts: pass it to
  // fetch, so the page cancels a slow call before the next one goes out.
  jlpApi: async (method, path, json, signal) => {
    const r = await fetch(path, { method, body: json || undefined, signal })
    return r.ok
  },
})
mod._jlp_init(1920, 1080)
mod._jlp_run_layout(ptr)          // "" or why not; replaces any preview
mod._jlp_pointer(x, y, 1)         // touch, in display pixels; 0 on release
mod._jlp_select_screen(idPtr)     // 1 when shown
mod._jlp_set_read_only(1)         // values only: tabs and swipes, no writes; 1 when set
mod._jlp_set_value_string(pathPtr, textPtr)  // string values, e.g. steering.autopilot.state
mod._jlp_set_value_null(pathPtr)  // the server set it to null: a bool reads false, a string empty, a decimal number a dash, a whole number no reading (a toggle or lamp greys out)
mod.UTF8ToString(mod._jlp_widget_catalog())  // the firmware's /hello widgets;
                                             // drop the kinds a page cannot feed
mod.UTF8ToString(mod._jlp_icons())  // the tab icons: { icons: [{ name, codepoint,
                                    // source, license, viewBox, d }] }; "" without
```

The `chart` widget draws tiles and AIS targets from the
signalk-espos-charts plugin, which the page fetches for it. Without
these callbacks (the designer's preview) a chart shows the own vessel on
a plain background:

```js
const mod = await createJlpWasm({
  canvas,
  // Asked once per missing tile; theme is day, dark or night.
  // A throw or a rejected promise counts as a failure, retried in 5 s.
  jlpTile: async (chart, theme, z, x, y) => {
    const failed = (retryMs) =>
      mod.ccall('jlp_map_tile_failed', null,
                ['string', 'string', 'number', 'number', 'number', 'number'],
                [chart, theme, z, x, y, retryMs])
    try {
      const url = `/plugins/signalk-espos-charts/tiles/${chart}/${theme}/${z}/${x}/${y}`
      const res = await fetch(url)
      if (!res.ok) {                       // 503 busy: soon, else in a minute
        return failed(res.status === 503 || res.status === 429 ? 5000 : 60000)
      }
      const raw = new Uint8Array(await new Response(
        res.body.pipeThrough(new DecompressionStream('deflate'))).arrayBuffer())
      // 131072 bytes of RGB565 LE: copy into the heap and call
      // mod._jlp_map_tile(chartPtr, themePtr, z, x, y, pxPtr, raw.length)
    } catch (e) {
      failed(5000)                         // network or inflate error
    }
  },
  // The AIS range in metres a chart wants, 0 when none does. Poll
  // /plugins/signalk-espos-charts/targets?range=<m> every 2 s while it is
  // above 0 and pass each reply (or "" to drop the targets) to
  // mod._jlp_map_targets(jsonPtr).
  jlpTargets: (rangeM) => { /* start, retarget or stop the poll */ },
})
```

Pages start below the panel's 28 px status strip when the layout keeps
`status_overlay`, so positions mean the same as on the panel; the strip
itself is not drawn yet.

`mod._jlp_set_alerts(1)` adds the firmware's alert overlay: an alarm from
`jlp_set_notifications` covers the lower half of the running layout, for the
levels its `notifications` block names, until it clears or its ACK is
tapped. With `_jlp_set_read_only(1)` the ACK stays on this display and
`jlpAck` is not called. It makes no sound. Off by default, so a designer
preview and a chart tile never pop one. The overlay is sized when it is
first needed: set the display's size and scale before.

## Smoke test

```bash
cd public && python3 -m http.server 8090
# open http://localhost:8090
```

The page calls `jlp_init(1024, 600)`, then `jlp_apply_layout(...)`
with a tiny multi-widget layout covering each supported kind
(`label`, `value`, `toggle`, `arc`, `bar`, `bargroup`, `button`,
`notifications`).

## JS API

```js
import createJlpWasm from './jlp_wasm.js'

const mod = await createJlpWasm({ canvas: document.querySelector('#mycanvas') })

mod._jlp_init(1024, 600)

// later, when the device turns out to be another size
mod._jlp_resize(320, 240)  // 0 on success, -1 before jlp_init, -2 for a size
                           // that is not positive, -3 if the last layout cannot
                           // be rebuilt (the old size stays)

// allocate UTF-8 for a C string
const layout = JSON.stringify({ schema: 1, name: 'x', screens: [{ ... }] })
const len = mod.lengthBytesUTF8(layout) + 1
const ptr = mod._malloc(len)
mod.stringToUTF8(layout, ptr, len)

const errPtr = mod._jlp_apply_layout(ptr)
const err = mod.UTF8ToString(errPtr)
mod._free(ptr)
if (err) console.error('apply failed:', err)
```

Feed simulated SignalK values:

```js
const path = 'tanks.fuel'
const p = mod._malloc(mod.lengthBytesUTF8(path) + 1)
mod.stringToUTF8(path, p, mod.lengthBytesUTF8(path) + 1)
mod._jlp_set_value_float(p, 0.73)  // 73 %
mod._free(p)
```

A widget that reads one member of an object-valued path (the `heel`
widget's roll and pitch in `navigation.attitude`) takes it under
`<path>#<field>`: `navigation.attitude#roll`, in radians like the stream.

## Dependencies

The build pulls source from the firmware checkout next door:
- LVGL → `../espos-p4-cockpit/managed_components/lvgl__lvgl`
- widget_factory.cpp and the widget families beside it → `../espos-p4-cockpit/main/jlp/widgets/*.cpp`
- ArduinoJson → `../espos-p4-cockpit/managed_components/bblanchon__arduinojson`

So **build the firmware once first** before building this:

```bash
cd ../espos-p4-cockpit && idf.py build
```

## What this is not

- **Not a runtime.** No SK websocket, no PUTs of its own: values,
  metadata and notifications come from the page, writes go back to it.
- **Not pixel-perfect against arbitrary browsers.** Anti-aliasing,
  GPU compositor, and sub-pixel rounding can shift a pixel or two
  across Chrome/Firefox/Safari. But the LVGL output is identical to
  the device.
- **Not the only preview path.** The designer also has a "live
  mirror" mode that polls the actual device's `/screenshot?fmt=jpeg`
  for true WYSIWYG when a panel is connected. WASM is the
  offline-pixel-perfect fallback.

## Keeping in sync with firmware

When `widget_factory.cpp` changes upstream, this repo's build picks
it up automatically (same source path). But two things must be kept
in lockstep manually:

1. **`src/lv_conf.h`** vs **firmware `lv_conf.h`** —
   any pixel-affecting LVGL knob (color depth, theme, fonts,
   `LV_USE_FLOAT`) must match. Check whenever the firmware's
   `lv_conf.h` changes.
2. **`src/wasm_stubs.cpp::color_for_state`** must match firmware
   `zone_registry.cpp::color_for_state` — the maritime palette
   lives in two places.

Pixel-perfect parity depends on both.

## How a change travels

The bundle sits between the firmware and two consumers, and each step
is automatic; a person only merges:

1. **Firmware** (`dirkwa/espos-p4-cockpit`): every push to its main sends
   `cockpit-updated` here (its `notify-wasm.yml`).
2. **This repo**: `rebuild-wasm.yml` rebuilds the bundle against firmware
   main on that dispatch and on every push to main that touches `src/`,
   `cmake/` or `CMakeLists.txt`, and commits it when it changed. A failed
   rebuild of main opens the issue "The WASM bundle does not build on
   main", which closes itself on the next success.
3. **Release**: the rebuild refreshes the release PR. Its *bundle is
   current* check stays yellow while a rebuild of main runs, starts one
   when main's bundle is older than main's source or firmware main or is
   not the one the last rebuild built, and is restarted whenever main
   moves, so a release never ships a stale bundle.
4. **Consumers**: once the release has its bundle attached,
   `signalk-espos-hmi-designer` and `signalk-espos-hmi` are asked to move
   the pin in their `scripts/copy-wasm.sh`; their `track-wasm.yml` opens
   a `build(deps): bump the renderer to wasm x.y.z` pull request (and
   checks daily, should the request be lost).

### A pull request that needs a firmware change

A pull request here is built against firmware main. When it needs a
firmware pull request that is not merged yet, say so on a line of its
description:

```text
Needs: dirkwa/espos-p4-cockpit#248
```

The build then runs against that pull request's branch, so the shims are
proven before either side merges, and the *waits for firmware* check
stays red, naming the pull request it waits for. When the firmware's main
moves, the failed runs of open pull requests are re-run
(`rerun-on-firmware.yml`), so this one turns green on its own once the
firmware pull request is merged. Merge the firmware first.

## Releases

release-please keeps a `chore: release x.y.z` pull request open on main
with `CHANGELOG.md` and the `version.txt` bump. It refreshes on a merged
`feat`, `fix`, `perf`, `refactor` or `revert` pull request, a breaking
change, a `Release-As:` footer, or a bundle the rebuild
(`rebuild-wasm.yml`) committed to main from firmware
`dirkwa/espos-p4-cockpit@main` or `signalk-espOS/espos-p4-cockpit@main`
(a trial build against another branch or a fork does not count). Merging it tags the release and
attaches that commit's `public/jlp_wasm.js` and `public/jlp_wasm.wasm`
to it. Pull request titles are the release notes, so they follow
Conventional Commits (`pr-title.yml` checks them). Pull requests are
merged with a merge commit, and release-please does not read a `!` in a
merge commit's title, so mark a breaking change twice: a `!` in the PR
title, which files it under Breaking in the release notes, and a
`BREAKING CHANGE:` footer in one of the branch commits, which makes
the major bump.

## License

espos-p4-cockpit-wasm (sensesp-p4-cockpit-wasm before the espOS port)
1.0.0 and later is **source available, not open source**. See [LICENSE.md](LICENSE.md).

**You may**, free of charge: run it on your own boat or fleet, private or
commercial; use it for internal company operations; modify it for your own use;
use it in education and research; and provide professional services around it.

**You may not**: redistribute it, or publish a modified version of it — as
source, wasm bundle or otherwise. Verbatim copies of official releases may be
mirrored and cached.

Earlier commits carried no license file. Third-party code linked into the
prebuilt wasm (LVGL, SDL2, Emscripten) keeps its own license — see
[THIRD-PARTY-NOTICES.md](THIRD-PARTY-NOTICES.md).

## Contributing

See [CONTRIBUTING.md](CONTRIBUTING.md).
