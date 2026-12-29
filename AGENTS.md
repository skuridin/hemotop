# AGENTS.md — hemotop engineering reference

`hemotop` is a small, strictly read-only Apple Silicon system monitor written in Blood v0.0.25 +
pure C11, built as a single standalone arm64 binary. It is inspired by
[mactop](https://github.com/metaspartan/mactop): it keeps the small part of mactop its author
uses and drops the rest. Two goals drive every decision:

1. **Minimal resource use.** It runs 24/7, so its own CPU, memory and wakeups matter more than
   extra features.
2. **Leaves nothing behind.** It is one portable binary that writes no files. Deleting the binary
   removes the app completely.

mactop is the inspiration, not a spec to keep up with. Comments that cite it and the `Layout5*` /
`layout5_*` names only record where a behavior or the panel arrangement came from.

## 1. Project Identity & Hard Invariants

These are non-negotiable. Do not add features that violate them:

- **Strictly read-only.** Zero CLI flags, zero config/settings files, zero process management
  (never kill or signal other processes), zero SMC writes (only `READ_KEYINFO` / `READ_BYTES`
  / `READ_INDEX`), no sudo. Keyboard handling is read-only process-list navigation only
  (`q` quit, arrows/`j`/`k`/`g`/`G`/Page Up/Page Down move, Left/Right sort column, Enter/Space
  sort direction, `/` search, Esc clear filter then selection, `f` freeze); every other key is
  intentionally ignored (`state.blood::process_event`).
- **Leaves no trace.** Never write to disk: no config, state, cache, history or log files, and no
  installer, launch agent or helper process. Everything lives in memory and ends with the process.
- **Fixed UI.** One two-column layout only, terminal default colors with reverse video
  for highlights. `Color.Default` must never emit a background-fill SGR (`canvas.blood::color_sgr`
  returns `""` for `.Default`). Refresh cadence is fixed at 1000 ms (`main.blood` loop;
  back-to-back SoC sample windows, so each reading covers the whole time since the previous
  one, after a 50 ms initial seed). No layout/color/interval/theme/settings controls.
- **Single standalone arm64 binary.** Pure C11 + Blood only. Linkage must be exactly
  `CoreFoundation`, `IOKit`, and `libSystem.B.dylib`. No ObjC/Foundation/CoreWLAN/third-party
  dependencies. Private Apple APIs are reached without link-time deps: IOReport via
  `dlopen("/usr/lib/libIOReport.dylib")`/`dlsym`, private IOHID client APIs via
  `dlsym(RTLD_DEFAULT, ...)`.
- **Full Apple Silicon M1–M6 compatibility.** Support 2-tier (E/P) and 3-tier (E/P/S) clusters,
  desktops and MacBooks (optional fans/battery), and macOS 15–27 telemetry fallbacks (e.g.
  AppleCLPC synthetic energy channels on macOS 27, SMC temperature-key selection/fallbacks,
  HID per-core temperature fallback).
- **Simplicity and elegance matter.** Prefer minimal, clear code over speculative abstractions;
  keep modules focused and boundaries explicit.

## 2. Repository Layout & Module Boundaries

| File | Namespace | Responsibility |
|---|---|---|
| `package.blood` | — | Manifest: package `hemotop`, pinned `toolchain: "0.0.25"`, entry `hemotop.main`, `ffi.symbols: ["hemotop_*"]`, C sources `c/bridge_core.c`, `c/ioreport_channels.c`, `c/ioreport_init.c`, `c/ioreport_sample.c`, `c/sensors.c`, `c/hid.c`, `c/power.c`, `c/sysmetrics.c`, `c/procs.c`, `c/tty.c` with include dir `c`, macOS frameworks `CoreFoundation`, `IOKit`. |
| `model.blood` | `hemotop.model` | Pure data/view model types: `StaticInfo`, `SocSample`, `MemSample` (`Copy`), `VolumeInfo`, `NetDiskSample`, `ProcEntry`, `TtyEvent`, `HeaderCol`, `ProcRowView`, `Layout5View`. Zero FFI. |
| `ffi.blood` | `hemotop.ffi` | The only Blood↔C boundary. `@repr(C)` C-ABI mirrors, `pub extern service MacBridge`, and safe wrappers (`init`, `shutdown`, `sample_*`, `tty_*`, `now_ms`, ...). Holds `SocSampleC` (176 B) as non-`Copy`. |
| `format.blood` | `hemotop.format` | Pure total formatters (`fmt_f0/f1/f2`, `format_temp`, `format_time`, byte/mem/link-speed, padding, ellipsis, ASCII search helpers). NaN/Inf/negative zero are sanitized. Zero FFI. |
| `state.blood` | `hemotop.state` | `AppState`, metric normalization/latching, sparkline history, process sort/search/freeze/filtering, read-only `process_event`. Zero FFI. |
| `view.blood` | `hemotop.state` | `build_view` producing `Layout5View`, power statistics over the whole stored history, responsive labels and process columns. Zero FFI. |
| `canvas.blood` | `hemotop.canvas` | `Color` palette, 8-byte `Copy` `Cell`, `Canvas` grid, control/allowlist glyph sanitization, `render_ansi` and single-pass span-diff `render_ansi_diff`. Zero FFI. |
| `widgets.blood` | `hemotop.widgets` | `Rect`, borders, title offsets, gauges, wrapped paragraphs, sparkline group, sticky-header process list. Zero FFI. |
| `layout.blood` | `hemotop.layout` | Panel geometry (`Layout5Rects`, `layout5_rects`), `draw_layout5`/`draw_layout5_into`, persistent double-buffered `Renderer`. Zero FFI. |
| `main.blood` | `hemotop` | Entry point `main.blood::main -> u8`. Owns the single `provide { hemotop.ffi.MacBridge }` in production, init/shutdown, raw TTY, frame loop, `refresh_metrics`, `draw_frame`. |
| `c/macos_bridge.h` | — | Public C ABI (`hemotop_*` symbols, structs, `HEMOTOP_TTY_EVENT_*` codes). |
| `c/bridge_internal.h` | — | Internal shared declarations (`hb_*` cross-TU helpers/state, IOReport tables); not part of the public ABI. |
| `c/bridge_core.c` | — | Shared helpers (`hb_cf_to_cstr`, `hb_monotonic_ns`, `hb_sysctl_*`, `hb_host_port`), static hardware/session info, `hemotop_now_ms`, `hemotop_init`/`hemotop_shutdown`. |
| `c/ioreport_channels.c` | — | IOReport channel classification/filtering, targeted `IOReportCopyChannelsInGroup` discovery, AppleCLPC synthetic energy channels, pmgr frequency tables. |
| `c/ioreport_init.c` | — | IOReport `dlopen`/`dlsym`, ANE service discovery, subscription setup, static channel/state table construction, cleanup. |
| `c/ioreport_sample.c` | — | IOReport raw `uint64_t` diffing, main/PMP sampling, power/bandwidth/frequency computation, `hemotop_sample_soc`. |
| `c/sensors.c` | — | Read-only SMC keys/temps/power/fans. |
| `c/hid.c` | — | HID temperature service discovery and fallback readings via `dlsym`. |
| `c/power.c` | — | Thermal pressure notify, cached battery/AC power info. |
| `c/sysmetrics.c` | — | Mach CPU average, unified memory/swap/uptime, network rates, pure-C Wi-Fi/Ethernet link speed, cached disk I/O and volumes. |
| `c/procs.c` | — | Process sampler: `KERN_PROC_ALL`, `proc_pid_rusage(RUSAGE_INFO_V2)`, EPERM negative cache, idle-GPU-aware AGX attribution. Each row carries its own history; the previous tick's rows are the baseline. |
| `c/tty.c` | — | Raw termios, `kqueue`/`kevent64` polling (`EVFILT_READ`/`EVFILT_SIGNAL`/`EVFILT_TIMER`), escape decoding, terminal restoration. |

Rule: `model`, `format`, `state`, `canvas`, `widgets`, `layout` are pure Blood with zero FFI and
no `needs`; only `ffi.blood` calls C; `main.blood` wires the service via
`provide { hemotop.ffi.MacBridge }`. The C bridge is split across `c/*.c` sharing only
`c/macos_bridge.h` (public ABI) and `c/bridge_internal.h` (internal `hb_*` declarations); all
other C symbols are file-local `static`. Tests live in sibling `*_tests.blood` files sharing the
module namespace (`canvas_tests.blood`, `ffi_tests.blood`, `format_tests.blood`,
`layout_tests.blood`, `state_tests.blood`, `widgets_tests.blood`), never inline in production
files. `ffi_tests.blood` holds ABI size checks plus live integration assertions tied to this
M6 / 32 GiB / 12-core machine.

## 3. Build, Lint, Test & Verification Commands

The pinned toolchain is Blood v0.0.25 (`~/.blood/toolchains/v0.0.25/blood`; use that path if
`blood` is not on `PATH`). Run all of these before finishing; `blood-lint.json` suppressions
are forbidden.

```sh
# C bridge strict syntax check — must produce 0 warnings
clang -Wall -Wextra -Wpedantic -Wshadow -Wconversion -std=c11 -fsyntax-only \
  -Ic c/*.c

# Blood checks — check clean, lint 0 findings, tests pass
blood check
blood lint
blood test --release

# Release build + linkage verification
blood build hemotop.main --release -o hemotop
otool -L hemotop
```

`otool -L hemotop` must list only `CoreFoundation`, `IOKit`, and `libSystem.B.dylib`; `file
hemotop` must report Mach-O 64-bit arm64.

## 4. Blood Language Rules & Gotchas (v0.0.25)

- No `let mut`: locals are mutable with `let` (`let mut` is rejected). Mutable parameters use
  `mut x: T`; ownership transfer at call sites uses `move`. One statement per line; no trailing
  semicolons.
- `//` / `///` comments only — `/* */` block comments are refused. No `as` casts; use
  `.to_i32()` / `.to_u32()` / `.to_u64()` / etc.
- Visibility is explicit: `pub` or `priv` on items; bare `fn` is public and exports when only
  tests use it. `@derive(Copy)` (not `copy struct`). `str` has no `+`; use `"$x"` interpolation
  or `std.bytes.Bytes.push_str`.
- `extern service` functions cannot take or return bare `str` / `view str`; return
  `std.ffi.CStr` (convert with `.to_str() ?? ""`) or use `[u8]`. Flat struct params lower to
  `const S *` (borrow), `S *` (`mut`), or by-value (`move`).
- `ffi.symbols` (`["hemotop_*"]` in `package.blood`) is enforced by `blood build` and
  `blood test`, not by `blood check`. Every imported C symbol must carry the `hemotop_` prefix.
- `blood lint` checks include `unwired_export` (make test-only helpers `priv fn`),
  `large_copy_struct` (>64 B; keep `SocSampleC` non-`Copy`), and `bool_param_flag`. Target is
  zero findings with no suppression file.
- Sibling `*_tests.blood` files share the module namespace and can call free `priv fn` helpers
  by short name; `priv fn Type.method` is visible only inside its own file.
- Whenever a C struct in `c/macos_bridge.h` changes, keep the compile-time ABI assertions in
  `ffi_tests.blood` in sync: `StaticInfoC`=32, `SocSampleC`=176, `MemSampleC`=40,
  `NetDiskSampleC`=40, `VolumeBytesC`=24, `ProcEntryC`=40 bytes.

## 5. C Bridge & Performance/Memory Rules (do not regress)

Baseline on the M6 reference machine (2026-12-29, 90 s in a 200x120 terminal): about 1.1% of one
core and a 6.3 MB physical footprint.

- **Memory**
  - `hb_ir_copy_all_raw` must use targeted `IOReportCopyChannelsInGroup` calls (groups
    `CPU Stats`, `GPU Stats`, `Energy Model`, `Energy Counters`, `AMC Stats`, plus
    `PMP`/`PMP0..7` die groups). NEVER use `IOReportCopyAllChannels`: it allocates every channel
    dictionary (~7,320 on M6) and leaves ~2.2 MiB of permanent malloc fragmentation.
  - `hemotop_shutdown` must stay idempotent and free everything: `hb_ir_cleanup_state`,
    `hb_smc_cleanup`, `hb_hid_cleanup` (`CFRelease` of `g_hid.services`, `g_hid.matching`,
    `g_hid.client`), `hb_thermal_cleanup`, `hb_proc_cleanup_state`, `hb_net_cleanup_state`, and
    `mach_port_deallocate(mach_task_self(), g_host_port)`. Target 0 leaks under `leaks` / ASan.
  - The bridge is single-threaded: caches and CF handles are unsynchronized and touched only on
    the TUI main thread, bracketed by `hemotop_init` / `hemotop_shutdown`.
- **CPU & Wakeups**
  - Skip process sampling while the list is frozen (`main.blood::refresh_metrics`).
  - Keep PMP on its own 2 s sub-cadence (refresh every second tick, hold values on odd ticks)
    separate from the 1 s main `CPU+GPU+CLPC` subscription.
  - Keep pre-parsed static IOReport channel/state tables with raw `uint64_t` diffing: no
    per-tick `IOReportCreateSamplesDelta` and no per-tick `CFStringGetCString` parsing.
  - Keep the `kevent64` wait blocking for the full remaining tick with `NOTE_LEEWAY` (25 ms
    tolerance when timeout >= 200 ms). Do NOT add `NOTE_BACKGROUND` — it stretches cadence to
    ~1.2 s on macOS 27.
  - Keep cached `IOBlockStorageDriver` handles with single-key `"Statistics"` property reads
    (re-matched every 60 s or on error), cached `mach_host_self()` via `g_host_port` /
    `hb_host_port()`, idle-GPU AGX skip (skip `AGXDeviceUserClient` scan when system GPU <= 0.01%,
    with 5 s rebaseline), `proc_pid_rusage(RUSAGE_INFO_V2)` with EPERM/EACCES negative cache,
    persistent growable sysctl buffers, SMC temperature-key cap (6 CPU + 4 GPU keys), and HID
    temperature-service classification refresh only every 30 s.
- **TUI & Safety**
  - Keep the 8-byte `Copy` `Cell` (`glyph: u32` + fg/bg/bold) and persistent double-buffered
    `Renderer` (`front`/`back` reused; full frame on first frame/resize/degenerate grids,
    otherwise single-pass ANSI span diff, zero bytes when unchanged).
  - Preserve control-character sanitization (C0, DEL, C1 replaced with space) at every canvas
    write boundary and again in `push_utf8`, plus the one-column glyph contract (one `Cell` is
    always one terminal column: zero-width scalars skipped/space, everything outside the
    explicit narrow allowlist—printable ASCII, Latin-1 and hemotop's UI glyphs—becomes `?`)
    to prevent terminal escape injection or cursor drift. Keep the allowlist closed and
    license-free; do not embed Unicode data tables.
  - `Color.Default` emits no SGR for foreground or background; never add a background fill.
    Keep minimal SGR span transitions and only reset when clearing an active attribute.
  - Draw the sparkline with the border line glyphs, not block glyphs (`▁`–`█`): Terminal.app does
    not stretch those over extra line spacing, which split filled bars into stripes.
  - Keep `proc_panel_inner_w(term_w)` matching `layout5_rects(term_w, ...).process_list.w - 2`
    (guarded by `state_tests.blood`), sticky process header, centered selection scrolling, and the
    hint row appearing only when `term_w >= HINT_MIN_WIDTH` (64).
