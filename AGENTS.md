# espos-p4-cockpit-wasm

LVGL + JLP `widget_factory.cpp` compiled to WebAssembly via emscripten
+ SDL2, so the
[signalk-hmi-designer](https://github.com/signalk-espOS/signalk-espos-hmi-designer)
canvas can render layouts pixel-identically to what the
[espos-p4-cockpit](https://github.com/dirkwa/espos-p4-cockpit)
firmware draws — no device required.

## Architecture invariants

1. **No source forks.** `CMakeLists.txt` pulls LVGL and
   `widget_factory.cpp` straight out of the firmware's ESP-IDF checkout.
   Any time we edit them in the firmware repo this build picks the
   changes up automatically. Don't copy files in here.
2. **Two files DO need lockstep maintenance** with the firmware:
   - `src/lv_conf.h` mirrors the firmware's
     `components/cockpit_hal/lv_conf.h`. Anything pixel-affecting
     (color depth, theme, fonts, `LV_USE_FLOAT`) must match.
   - `src/wasm_stubs.cpp::color_for_state` must match firmware
     `zone_registry.cpp::color_for_state`. Both take their shades from
     the firmware's header-only `main/jlp/theme.h`, so the palettes
     themselves live in one place.
3. **No Signal K inside.** No websocket, no HTTP. JS feeds values
   through the `jlp_set_*` bridge functions; writes leave through
   `Module.jlpPut` / `Module.jlpAck`, which the page turns into its own
   PUT and ACK delta. `jlp_apply_layout` is the designer's single-screen
   preview; `jlp_run_layout` runs a browser display (signalk-espos-hmi)
   through the firmware's own `LayoutPlayer`, with touch from
   `jlp_pointer`. Never fork the player: it comes from the firmware
   checkout like `widget_factory.cpp`.

## Where to start reading

| File                              | Why                                                  |
|-----------------------------------|------------------------------------------------------|
| [README.md](README.md)            | JS API + build / smoke-test instructions             |
| [src/main.cpp](src/main.cpp)      | JS bridge: `jlp_init`, `jlp_apply_layout`, `jlp_set_value_*`, `jlp_set_path_meta`, `jlp_set_notifications` |
| [src/wasm_stubs.cpp](src/wasm_stubs.cpp) | In-process stand-ins for SubjectRegistry / ZoneRegistry / NotificationsRegistry / sk_put |
| [src/lv_conf.h](src/lv_conf.h)    | LVGL config — must mirror firmware                   |
| [CMakeLists.txt](CMakeLists.txt)  | Source paths into the firmware's ESP-IDF checkout    |

## Build

```bash
source ~/emsdk/emsdk_env.sh
emcmake cmake -B build -S .
cmake --build build -j
```

Build the firmware first (`idf.py build` in
`../espos-p4-cockpit`) so the ESP-IDF component manager
fetches the LVGL + ArduinoJson checkouts this CMakeLists points at into
`managed_components/`.

## Repo conventions

- **Commits**: focused, atomic. Subject ≤ 50 chars, imperative.
- **Never auto-commit, never auto-push.** Only when the user asks.
- **No release-flow work** unless the user says release.
- **Releases**: release-please (`release-please.yml`) keeps a
  `chore: release x.y.z` PR open on main; merging it tags the release
  and attaches the committed bundle. PR titles are the release notes:
  Conventional Commits, subject lower case, at most 50 characters.
  PRs are merged with a merge commit, so release-please works out the
  version from the branch commits: keep those conventional too, and
  mark a breaking change twice: `!` in the PR title (the release-notes
  category) and a `BREAKING CHANGE:` footer in one branch commit (the
  major bump; the title's `!` alone does not reach the version).
  Never bump `version.txt` or push a tag by hand.
- **No AI attribution** anywhere.
- The generated `public/jlp_wasm.{js,wasm}` are committed so the
  designer's `copy-wasm.sh` can pull them without an emscripten
  toolchain — keep them in sync after any firmware widget change.
- CI builds the bundle against `dirkwa/espos-p4-cockpit@main` on every
  pull request, without publishing. A red build means the shims in
  `src/shim` and `src/wasm_stubs.cpp` drifted from what
  `widget_factory.cpp` now includes or calls; fix the shims, never fork
  the firmware source. A pull request that needs an unmerged firmware
  pull request names it in its description (`Needs:
  dirkwa/espos-p4-cockpit#248`); it then builds against that branch and
  its *waits for firmware* check stays red until that one merges.
- Publishing is automatic: `rebuild-wasm.yml` commits the bundle after a
  push to main that touches the build inputs and after every firmware
  push (`cockpit-updated` from the firmware's `notify-wasm.yml`). The
  release PR waits on `bundle-current.yml`, and a release asks the
  designer and the HMI to move their pin. README's "How a change
  travels" has the whole chain; keep it in step with the workflows.
