# hemotop

My own system monitor for Apple Silicon Macs: the parts of [mactop](https://github.com/metaspartan/mactop) I like, and nothing else. Written in [Blood](https://github.com/anomalyco/blood).

## Why

I made hemotop for myself. I'm a happy mactop user, but I only ever used a small part of it, and I keep it running 24/7. So I took the part I liked and made it its own app. What's in and what's out is just my taste, and I don't expect it to work for anyone else. If it does, that's nice.

I cared about two things:

- **Use as little as possible.** A monitor that is always on should barely show up in its own process list. On my M6 Mac, hemotop takes about 1% of one CPU core and 6 MB of memory.
- **Leave nothing behind.** hemotop is a single portable binary. It writes no config, state, cache or log files, and there is nothing to install. Delete the binary and it is completely gone.

If you want more than this, use mactop. It's great.

## Design

- **Single binary** — one arm64 executable of under 500 KB that links only Apple system libraries: `CoreFoundation`, `IOKit`, and `libSystem.B.dylib`.
- **Read-only** — it never changes system settings, never signals or kills other processes, and does not need `sudo`.
- **Nothing to configure** — no flags and no settings. There is one layout, it uses your terminal's own colors, and it refreshes once a second.
- **Apple Silicon only** — built for M1–M6, MacBooks and desktops, with two core types (E/P) or three (E/P/S). I've run it on my M6 Mac and an M5 MacBook Air; the rest should work, but I haven't tried them.
- **Little work per frame** — only the parts of the screen that changed are redrawn, and an unchanged frame writes nothing to the terminal. Sampling and input share one event loop.

The first frame uses a 50 ms SoC sample. Every later frame measures the whole time since the previous one. Keyboard and resize events stay active during sampling. The separate PMP subscription refreshes every other tick.

## Panels & Metrics

The left column holds four gauges, Network & Disk, and Apple Silicon. The right column holds the Process List above Power Usage and the Power sparkline.

- **CPU gauge** — total cores with cluster breakdown, average utilization, per-cluster frequencies (`E`/`P`/`S` GHz), and CPU temperature.
- **GPU gauge** — GPU usage %, frequency (MHz), and GPU temperature.
- **ANE gauge** — Neural Engine utilization % with power (W) or bandwidth (GB/s) depending on available counters.
- **Memory gauge** — Unified Memory used/total, Swap used/total, and DRAM bandwidth (GB/s).
- **Network & Disk** — upload/download rates with detected link type/speed (e.g. `1GbE`, `Wi-Fi`), disk read/write I/O, and up to 3 mounted volumes.
- **Apple Silicon** — model name, CPU core counts (E/P/S), and GPU core count.
- **Power Usage** — CPU|GPU, ANE|DRAM, System, Total, Thermals, Uptime, plus Fan, Battery, and Power Supply lines when available.
- **Power sparkline** — current power and thermal state, with peak and average watts over at least the last 8 minutes. The line shows one reading per second and runs from zero to that peak, so it keeps its scale after a spike scrolls off. A taller window shows finer steps. Missing readings leave a gap and are omitted from both statistics.
- **Process List** — up to seven columns, `PID | USER | MEM | CPU | GPU | TIME | CMD`. `MEM` is Activity Monitor's physical footprint (`ri_phys_footprint`), and `GPU` is GPU time per second shown as a percentage.

## Keybindings

| Key | Action |
| --- | --- |
| `↑` / `k` | Move selection up |
| `↓` / `j` | Move selection down |
| `g` / `Home` | Jump to first process |
| `G` / `End` | Jump to last process |
| `Page Up` / `Page Down` | Move selection by one page |
| `←` / `→` | Select previous / next sort column (PID, USER, MEM, CPU, GPU, TIME, CMD) |
| `Enter` / `Space` | Toggle sort direction |
| `/` | Search by command (case-insensitive). Type to filter, `↑`/`↓`, `Home`/`End`, and `Page Up`/`Page Down` move through the matches, `Backspace` deletes, `Enter` keeps the filter, `Esc` clears and exits |
| `Esc` | Clear an active search filter, then release the selection (outside search mode) |
| `f` | Freeze / unfreeze the process list (system metrics keep updating) |
| `q` / `Ctrl+C` | Quit |

The default sort is CPU descending. Narrow terminals keep space for the command and prioritize the active sort column. The selection stays on its row as processes change order; use `/` to keep one process in view or `f` to hold the list still. The title distinguishes active search, an applied filter and a frozen list. During search, printable shortcuts such as `q` enter text. Other keys are intentionally ignored.

## Partial telemetry

IOReport and SMC start independently. If both are unavailable, hemotop can still display basic Mach metrics. A dash marks missing readings, including restricted process usage or a CPU rate that needs a second sample. Network and disk rates need two comparable snapshots. Each disk is tracked by registry ID so attaching a drive cannot add its lifetime traffic to the current interval. The process panel shows **Unavailable** when macOS returns no process snapshot.

## Requirements & Build

- Apple Silicon Mac running macOS
- Apple Command Line Tools (`clang`)
- The [Blood](https://github.com/anomalyco/blood) toolchain (`0.0.25`, pinned in `package.blood`)

Build and run (from the repository root, in a terminal):

```sh
blood build hemotop.main --release -o hemotop
./hemotop
```

Validation commands:

```sh
blood check
blood lint
blood test --release
```

The full suite includes live hardware checks. On other Apple Silicon models, use `blood test --release --skip-tag m6` to omit the reference machine checks. In a restricted session, use `blood test --release --skip-tag hardware` for the portable suite.

## Project Structure

```text
.
├── .gitignore             # Ignores .blood/, hemotop, .DS_Store, *.o, *.a
├── LICENSE                # MIT License
├── AGENTS.md              # Architecture invariants, Blood rules, and bridge notes
├── package.blood          # Package manifest: toolchain 0.0.25, entry, C sources + frameworks
├── main.blood             # Entry point, fixed 1s loop, kqueue polling, frame drawing
├── model.blood            # Data types and the view model
├── state.blood            # Metric history, normalization, ANE logic, input handling, process order
├── view.blood             # Pure view builder, responsive labels and process columns
├── format.blood           # Pure formatting helpers (numbers, bytes, times, padding, truncation)
├── layout.blood           # Panel geometry and double-buffered diff Renderer
├── widgets.blood          # Pure-Blood widgets: borders, gauges, paragraphs, sparkline, process list
├── canvas.blood           # Cell canvas, glyph allowlist and ANSI / ANSI-diff serializer
├── ffi.blood              # Blood FFI wrappers over the C bridge
├── c/
│   ├── macos_bridge.h     # Public C bridge API (all symbols prefixed hemotop_)
│   ├── bridge_internal.h  # Internal shared declarations (hb_* helpers, state, IOReport tables)
│   ├── bridge_core.c      # Shared helpers, static hardware info, clock, lifecycle
│   ├── ioreport_channels.c # IOReport channel classification/filtering, CLPC channels, freq tables
│   ├── ioreport_init.c    # IOReport dlopen/dlsym, ANE discovery, subscriptions, tables, cleanup
│   ├── ioreport_sample.c  # IOReport raw uint64 diffing, main/PMP sampling, hemotop_sample_soc
│   ├── sensors.c          # SMC power, fans and temperature fallback selection
│   ├── hid.c              # HID temperature services and classified sensor cache
│   ├── power.c            # Thermal pressure and battery/AC power
│   ├── sysmetrics.c       # CPU avg, memory/swap/uptime, network/Wi-Fi link, disk I/O, volumes
│   ├── procs.c            # Process sampler (KERN_PROC_ALL, rusage, GPU attribution, PID maps)
│   └── tty.c              # Raw termios, kqueue/kevent64 polling, escape decoding
└── *_tests.blood          # Unit tests for canvas, ffi, format, layout, state, widgets
```

## Credits

- [metaspartan/mactop](https://github.com/metaspartan/mactop) — the inspiration for hemotop, and where its layout and metrics come from.
- [anomalyco/blood](https://github.com/anomalyco/blood) — language and toolchain.

## License

MIT — see [LICENSE](LICENSE).
