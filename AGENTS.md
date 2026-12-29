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

## Blood

Use the Blood language skill shipped with the toolchain version pinned in
`package.blood`. If skill loading is unavailable, consult the documentation from
that same Blood release; do not assume syntax from another version.

Keep `ffi_tests.blood` ABI size assertions in sync with `c/macos_bridge.h`.

## Non-Obvious Traps (Do Not Regress)

- **Single-threaded, leak-free bridge** — `hemotop_shutdown` must stay idempotent and free all
  handles/buffers (target 0 leaks under `leaks`/ASan).
- **Terminal safety** — preserve control-character sanitization and the closed, license-free
  one-column glyph allowlist in `canvas.blood`; do not embed Unicode data tables.
