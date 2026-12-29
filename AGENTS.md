# AGENTS.md

`hemotop` is a minimal, strictly read-only Apple Silicon system monitor in Blood + pure C11,
inspired by [mactop](https://github.com/metaspartan/mactop) (not a spec to track). Two goals
drive every decision: minimal 24/7 resource use and leaving zero files behind.

## Hard Invariants

Do not add features that violate these:

- **Strictly read-only.** No CLI flags, no disk writes (no config/state/cache/log files), no
  process signaling/killing, no SMC writes, no `sudo`. Keyboard input is read-only process-list
  navigation only; unknown keys are ignored.
- **Fixed UI.** One layout, terminal default colors (never emit a background-fill SGR for
  `Color.Default`), fixed 1 s refresh, no themes/settings/interval toggles.
- **Single standalone arm64 binary.** Pure C11 + Blood only. Link strictly against
  `CoreFoundation`, `IOKit`, and `libSystem.B.dylib`. Reach private Apple APIs only via
  `dlopen`/`dlsym`.
- **Apple Silicon M1–M6 compatibility.** Support 2-tier (E/P) and 3-tier (E/P/S) clusters,
  desktops and MacBooks (optional fans/battery), and macOS telemetry fallbacks.
- **Keep it simple.** Prefer minimal, clear code over speculative abstractions.

## Module Boundaries

- Pure Blood modules (`model`, `format`, `state`, `view`, `canvas`, `widgets`, `layout`) have
  zero FFI and no `needs`.
- `ffi.blood` is the only Blood↔C boundary; `main.blood` owns the single
  `provide { hemotop.ffi.MacBridge }`.
- The C bridge (`c/`) shares only `c/macos_bridge.h` (public `hemotop_*` ABI) and
  `c/bridge_internal.h` (`hb_*` internal helpers); all other C symbols are `static`.
- Tests live in sibling `*_tests.blood` files, never inline in production files.

## Verification

Toolchain version is pinned in `package.blood` (use `~/.blood/toolchains/v<ver>/blood` if
`blood` is not on `PATH`). Run all checks before finishing; `blood-lint.json` suppressions are
forbidden.

```sh
clang -Wall -Wextra -Wpedantic -Wshadow -Wconversion -std=c11 -fsyntax-only -Ic c/*.c
blood check
blood lint
blood test --release
blood build hemotop.main --release -o hemotop
otool -L hemotop
```

Requirements: 0 clang warnings, 0 lint findings, `otool -L hemotop` lists only
`CoreFoundation`, `IOKit`, and `libSystem.B.dylib`.

## Blood Gotchas

- Locals are mutable with `let` (`let mut` is rejected). Use `mut x: T` for mutable params and
  `move` for ownership transfer. One statement per line; no trailing semicolons.
- `//` / `///` comments only (`/* */` is refused). No `as` casts; use `.to_i32()`, `.to_u64()`,
  etc.
- Explicit `pub` / `priv` visibility (bare `fn` is public and trips `unwired_export`). Use
  `@derive(Copy)`, not `copy struct`. `str` has no `+`; use `"$x"` interpolation or `Bytes`.
- `extern service` cannot take/return bare `str`; use `std.ffi.CStr` or `[u8]`. All imported C
  symbols must match `ffi.symbols` (`hemotop_*`), enforced by `build`/`test` (not `check`).
- Keep `large_copy_struct` (>64 B) clean and keep `ffi_tests.blood` ABI size assertions in sync
  with `c/macos_bridge.h`.
- Sibling `*_tests.blood` files share the namespace and can call free `priv fn`, but not
  `priv fn Type.method`.

## Non-Obvious Traps (Do Not Regress)

- **Never use `IOReportCopyAllChannels`** — it allocates thousands of channel dicts and leaves
  ~2 MiB of permanent malloc fragmentation. Keep targeted `IOReportCopyChannelsInGroup` calls.
- **Do not add `NOTE_BACKGROUND` to `kevent64`** — it stretches the 1 s cadence to ~1.2 s on
  macOS 27.
- **Single-threaded, leak-free bridge** — `hemotop_shutdown` must stay idempotent and free all
  handles/buffers (target 0 leaks under `leaks`/ASan).
- **Terminal safety** — preserve control-character sanitization and the closed, license-free
  one-column glyph allowlist in `canvas.blood`; do not embed Unicode data tables.
- **Sparkline glyphs** — draw with border line glyphs, not block glyphs (`▁`–`█`), which split
  into stripes under Terminal.app line spacing.
