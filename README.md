# hemotop

My own system monitor for Apple Silicon Macs: the parts of [mactop](https://github.com/metaspartan/mactop) I like, and nothing else.

<img width="1166" height="784" alt="Hex Screenshot 2026-12-29 at 19 13 48" src="https://github.com/user-attachments/assets/c48149cc-eec3-482e-8a0d-6378250654b7" />

## Why

I made hemotop for myself. I'm a happy mactop user, but I only ever used a small part of it, and I keep it running 24/7. So I took the part I liked and made it its own app. What's in and what's out is just my taste, and I don't expect it to work for anyone else. If it does, that's nice.

Two things mattered to me:

- **Minimal overhead** — on my M6 Mac it uses about 1% of one CPU core and 6 MB of memory.
- **Leaves nothing behind** — a single arm64 binary linking only Apple system libraries (`CoreFoundation`, `IOKit`, `libSystem.B.dylib`). No config, state, cache or log files, no `sudo`, no CLI flags. Delete the binary and it's gone.

If you want more than this, use mactop. It's great.

## Keybindings

Read-only process list navigation (all other keys are ignored):

| Key | Action |
| --- | --- |
| `↑` / `↓`, `k` / `j` | Move selection |
| `g` / `G`, `Home` / `End` | Jump to first / last process |
| `Page Up` / `Page Down` | Move by one page |
| `←` / `→` | Change sort column |
| `Enter` / `Space` | Toggle sort direction |
| `/` | Filter by command (`Enter` keeps, `Esc` clears) |
| `Esc` | Clear filter, then release selection |
| `f` | Freeze / unfreeze the process list |
| `q` / `Ctrl+C` | Quit |

## Build & Run

Requires an Apple Silicon Mac, Apple Command Line Tools (`clang`), and the [Blood](https://github.com/anomalyco/blood) toolchain (version pinned in `package.blood`).

```sh
blood build hemotop.main --release -o hemotop
./hemotop
```

Tests:

```sh
blood check
blood lint
blood test --release
```

On Macs other than the reference M6 desktop, pass `--skip-tag m6`; in restricted sessions, pass `--skip-tag hardware`.

## Credits & License

Inspired by [metaspartan/mactop](https://github.com/metaspartan/mactop), built with [anomalyco/blood](https://github.com/anomalyco/blood).

MIT — see [LICENSE](LICENSE).
