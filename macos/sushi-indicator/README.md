# Sushi Indicator (macOS menu bar)

Native macOS menu bar status + control app for the **local Sushi Qwen4 server** on the
M1 Max MacBook Pro (`Qwen4-35B-A3B-Sushi-STQ-8bpw`, Apple `arm64`, macOS 27). This is the
macOS counterpart of the Linux top-bar indicator
(`linux/llm-reference/webui/bin/v100-tray-indicator.py`) and the Windows tray utility
(`windows/scripts/V100ModeTray.cs`).

Zero third-party dependencies: Swift + AppKit + UserNotifications, compiled with the
Command Line Tools `swiftc` into a regular `LSUIElement` `.app` bundle.

## Repository copy vs host install

| Location | Purpose |
| :--- | :--- |
| `macos/sushi-indicator/main.swift` | App source (single-file Swift app, zero third-party deps) |
| `macos/sushi-indicator/build.sh` | Compiles, ad-hoc signs, installs to `~/Applications/Sushi Indicator.app` |
| `~/.local/share/sushi/indicator/` | Host source dir |
| `~/Applications/Sushi Indicator.app` | Installed app (menu bar only, no Dock icon) |
| `~/.local/share/sushi/logs/indicator-actions.log` | Indicator action audit log (ISO-8601 UTC, started/ok/FAILED) |
| `~/Library/LaunchAgents/local.sushi.indicator.plist` | Optional, created/removed by the **Launch Indicator at Login** menu toggle |

## Host prerequisites

The indicator is a thin client over the existing host Sushi stack (not tracked in this repo):

- `~/.local/bin/sushi-use` — one-at-a-time profile switcher over launchd agents kept in
  `~/.local/share/sushi/launchd/` (`ai.sushi.serve-32k`, `ai.sushi.serve-256k`; deliberately not
  in `~/Library/LaunchAgents/`, so they never auto-start and never fight over the GPU ceiling).
- Sushi `1.9.3` binary at `~/.local/opt/sushi/1.9.3/sushi-macos-arm64/sushi` and the STQ 8bpw
  model snapshot at `~/.local/share/sushi/models/Qwen4-35B-A3B-Sushi-STQ-8bpw`.
- OpenCode providers (V2 schema): `sushi-local` → `http://127.0.0.1:18089/v1` (32K fast),
  `sushi-local-256k` → `http://127.0.0.1:18090/v1` (256K default).
- Loopback is exempt from the API key; only the LAN-exposed 256K profile enforces it
  (`~/.local/share/sushi/secrets/api-key-256k`, server-side only, never stored by the indicator).

## Profiles

Only one profile can run at a time (GPU unified-memory ceiling).

| Profile | `sushi-use` arg | Port | Context | Bind | OpenCode model ref |
| :--- | :--- | ---: | ---: | :--- | :--- |
| 256K default | `default` | 18090 | 262,144 | `0.0.0.0` (LAN, Bearer key off-loopback) | `sushi-local-256k/qwen4-sushi-256k` |
| 32K fast | `fast` | 18089 | 32,768 | `127.0.0.1` only | `sushi-local/qwen4-sushi` |

## Status indicator (2 s single-flight background poll, applied on the main thread)

| State | Menu bar | Menu header |
| :--- | :--- | :--- |
| Model loaded & ready (`/health` 200 + `/v1/models` `state=ready`) | green filled chip + `Qwen4 256K` / `Qwen4 32K` | `Loaded: …`, `Profile: …`, `Context: … tokens` |
| Starting / loading / switching (launchd loaded, not yet ready) | orange chip + `Qwen4 …` | `Loading: Qwen4 256K… (Ns)` |
| Stopped | gray chip + `Qwen4 off` | `Sushi server: Stopped` |

The menu also shows `Memory: pressure <normal|warning|critical> · swap <n>` (`sysctl
vm.swapusage kern.memorystatus_vm_pressure_level`), the macOS analogue of the Linux indicator's
GPU temp/power/VRAM telemetry.

## Menu controls

- **Load / Switch Profile** — starts/switches `256K (default)` or `32K (fast)` via `sushi-use`;
  checkmark on the active profile, items disabled while an action is in flight.
- **Stop Server** — destructive action gated behind a native confirmation dialog (Cancel is the
  default); calls `sushi-use stop`.
- **Copy Model Reference** — copies either OpenCode model ref.
- **Open Log** — opens the 256K or 32K server log, or `indicator-actions.log`.
- **Open OpenCode** — launches `/Applications/OpenCode.app`.
- **Launch Indicator at Login** — toggles `~/Library/LaunchAgents/local.sushi.indicator.plist`.
- **Quit Sushi Indicator** (⌘Q).

Every action result is surfaced: success/failure notification + audit log line; failures also
raise an alert with the tail of `sushi-use` output.

## Build, launch, test

```zsh
~/.local/share/sushi/indicator/build.sh            # build + install to ~/Applications
open -a "$HOME/Applications/Sushi Indicator.app"   # launch (status item appears top-right)
pkill -x SushiIndicator                            # quit

# Diagnostics
"$HOME/Applications/Sushi Indicator.app/Contents/MacOS/SushiIndicator" --probe
"$HOME/Applications/Sushi Indicator.app/Contents/MacOS/SushiIndicator" --menu-test
```

`--probe` prints phase/profile/model/context/loaded state + memory line and exits.
`--menu-test` builds the menu once and prints items/states/enabled flags.

## Design notes & parity with the Linux indicator

Already aligned: single-flight background polling (no main-thread blocking, no overlapping
polls), main-thread UI apply, native checkmark toggle states, busy guard against duplicate clicks,
live model/context from the server API, descriptive tooltip, blocking wait on `sushi-use`'s own
bounded readiness wait (no premature client timeout).

Adopted from the 2026-12-21 Linux indicator hardening sync (`622c78c0`):
- native confirmation dialog before the destructive stop/unload step;
- action audit log + desktop notifications for every result (never swallow);
- native checkmark menu state; live model info from `/v1/models`.

Deliberately not adopted (Linux switcher features with no Sushi equivalent):
- **Pin active model / 📌 marker** — Sushi profiles are always manual and serve one model at a time.
- **Live catalog as source of truth / category grouping / GPU_B gating / "awaiting switcher restart"**
  — Sushi has one model with two exclusive profiles; the menu stays profile-based.
- **SNI watcher registration retry** — Linux `ubuntu-appindicators` boot-order issue; `NSStatusItem`
  has no equivalent.
- **Skip telemetry while menu is open** — `nvidia-smi` over TB3 takes seconds; `sysctl` is negligible.
- **Prefix-cache telemetry module** — lives in the Linux proxy; Sushi logs its own `[prefix]` /
  `[disk-cache]` stats to the server log (reachable via **Open Log**).
