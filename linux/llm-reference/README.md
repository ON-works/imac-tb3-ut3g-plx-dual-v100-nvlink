# Dual-V100 Local LLM Workspace (`/home/<user>/v100-llm`)

Self-contained dual-stack inference environment on `6.8.12-v100either2` (NVIDIA `580.178.04`, CUDA `12.8.93`) preserving host boot, kernel, Xorg/AMD display (`amdgpu`), and Thunderbolt hotplug invariants.

## Directory Layout
- `/home/<user>/v100-llm/bin/` — Shared UUID resolver (`resolve_v100_gpus.py`), TB3 copy benchmark (`tb_transfer_bench`), endpoint evaluator (`eval_openai_endpoint.py`), and audited host helpers (`install_phase1_host_deps.sh`, `install_python312_dev.sh`, `mount_shared_ntfs.sh`).
- `/home/<user>/v100-llm/conservative/` — Pinned `llama.cpp` `b12413` (`sm_70`, CUDA `12.8`) source, `Release` build, and direct-UUID launcher (`bin/run-llamacpp-server.sh`).
- `/home/<user>/v100-llm/1cat/` — Isolated Python `3.12` `.venv` with `1cat_vllm-1.5.3+cu128`, caches (`cache/`), and direct-UUID launcher (`bin/run-1cat-server.sh`).
- `/home/<user>/v100-llm/webui/` — Isolated CPU-only Python `3.12` `.venv` with `open-webui` (`0.13.3`, `torch+cpu`, `CUDA_VISIBLE_DEVICES=""`), persistent `data/` (`.switcher_api_key`, `.webui_secret_key`, `webui.db`), native `provider: llama.cpp` coordinator (`bin/model_switcher.py` on `:8100`), `tests/`, and unified stack launcher (`bin/run-webui-stack.sh`).
- `/home/<user>/v100-llm/models/` — Ext4 compatibility symlinks (`Qwen2.5-7B-Instruct`, `Qwen2.5-7B-Instruct-GGUF`) pointing to `/mnt/shared/v100-llm-models/`.
- `/mnt/shared/v100-llm-models/` — `1.6 TB` shared NTFS volume (`/dev/nvme0n1p3`, `UUID=32A61A3F63CB6EB4`) hosting all verified weights: `Qwen3.8-27B` (`Q4_K_M`, `Q8_0`, `BF16 mmproj`, `NVFP4`, `DFlash2`), `Big-Tiger-Gemma-27B-v3-GGUF` (`Q6_K_L`, `f16 mmproj`), and relocated `Qwen2.5-7B-Instruct` (`BF16` safetensors + `F16`/`Q8_0`/`Q4_K_M` GGUFs).
- `/home/<user>/v100-llm/results/` — Validation logs, `/proc/<pid>/maps`, AER state diffs, [Qwen2.5-7B-Instruct-Baseline-Report.md](results/Qwen2.5-7B-Instruct-Baseline-Report.md), [Qwen3.8-27B-Evaluation-Report.md](results/Qwen3.8-27B-Evaluation-Report.md), and [lmstudio-plan.md](results/lmstudio-plan.md).

## Canonical GPU Mapping
- `GPU_A`: `GPU-fbb0f9b7-c257-3bc5-cd35-04c3d1d09e26`
- `GPU_B`: `GPU-d7c0d9e5-e935-e119-131f-8cec3e84b6d9`

Both launchers validate UUIDs at startup via `resolve_v100_gpus.py --format csv` and fail immediately if either GPU is missing.

## Quick Start / Stop

### Conservative `llama.cpp` Server
```bash
# Single GPU (Q8_0, GPU_A, P2P unset)
/home/<user>/v100-llm/conservative/bin/run-llamacpp-server.sh \
  --gpus A --port 8101 --p2p off \
  --model /home/<user>/v100-llm/models/Qwen2.5-7B-Instruct-GGUF/qwen2.5-7b-instruct-q8_0-00001-of-00003.gguf

# Stop: Ctrl+C (SIGINT/SIGTERM in foreground) or pkill -f llama-server
```

### `1Cat-vLLM v1.5.3` Server
```bash
# Dual-GPU TP2 Graph Mode (--disable-custom-all-reduce enabled automatically for TP>1)
/home/<user>/v100-llm/1cat/bin/run-1cat-server.sh \
  --gpus AB --port 8202 --tp 2 --mode graph \
  --model /home/<user>/v100-llm/models/Qwen2.5-7B-Instruct

# Recommended Qwen3.8-27B TP2 + MTP4 Fast Stack (text-only, NVFP4, ~118-134 tok/s)
/home/<user>/v100-llm/1cat/bin/run-1cat-server.sh \
  --gpus AB --port 8221 --tp 2 --mode graph \
  --model /mnt/shared/v100-llm-models/Qwen3.8-27B-NVFP4 \
  --served-model-name Qwen3.8-27B-NVFP4 \
  --gpu-memory-utilization 0.80 \
  --language-model-only \
  --speculative-config '{"method":"mtp","num_speculative_tokens":4}'

# Stop: Ctrl+C (SIGINT/SIGTERM)
```

### Open WebUI (Localhost + Wi-Fi LAN Web GUI)
Serves a ChatGPT-style web interface on `http://127.0.0.1:8080` and your LAN IP (`http://<LAN_IP>:8080`) with vision uploads, PDF/file RAG (CPU-only, 0 MiB V100 VRAM), and authentication enabled by default:
```bash
# Default unified switcher preset: boots cold (0 MiB VRAM), exposes all configured models in Open WebUI, swaps automatically on demand with Bearer auth (.switcher_api_key)
/home/<user>/v100-llm/webui/bin/run-webui-stack.sh --preset auto-switch --preload none

# Dedicated 1Cat preset: 1Cat TP=2 NVFP4 + MTP4 (~133 tok/s) + Vision + Tool Calling
/home/<user>/v100-llm/webui/bin/run-webui-stack.sh --preset 1cat-unified

# Dedicated copywriting preset: Big-Tiger-Gemma-27B-v3 Q6_K_L + F16 mmproj (64K ctx, Dual V100)
/home/<user>/v100-llm/webui/bin/run-webui-stack.sh --preset tiger-copywriting

# Dual-specialist preset: GPU_A runs Qwen3.8-27B Q4_K_M + Vision, GPU_B runs Qwen2.5-7B Q8_0
/home/<user>/v100-llm/webui/bin/run-webui-stack.sh --preset dual-split

# Optional: also expose raw OpenAI /v1 API ports on 0.0.0.0
/home/<user>/v100-llm/webui/bin/run-webui-stack.sh --preset 1cat-unified --lan-api
```

## Catalog ↔ OpenCode Model Sync

`webui/conf/switcher_models.json` is the single source of truth for the exposed catalog; each spec can carry `short_name`, `eta_seconds`, `max_concurrency`, `requires_gpu_b`, and an `opencode` metadata block (all optional — see `webui/conf/switcher_models.example.json`). `bin/check_v100_catalog_sync.py` validates catalog↔OpenCode agreement (read-only drift check by default) and `--sync` regenerates the `providers.v100-local.models` block of `~/.config/opencode/opencode.json` from the catalog file (backups under `~/.config/opencode/backups/`). Remote LAN engines are sibling OpenCode providers and are deliberately NOT part of this catalog — the catalog owns locally-managed GPU backends only.

## Top-Bar Indicator & systemd `--user` Units

`webui/bin/v100-tray-indicator.py` is a zero-dependency GNOME top-bar item (StatusNotifierItem +
dbusmenu, hosted by `ubuntu-appindicators`) showing the live loaded model, GPU temps/power, and
one-click Load / Switch / Unload / Pin controls. The top-bar label carries a 📌 marker while the
model pin is active (`pin_active_model`, manual-switch-only mode) and `[Sim] ` while `GPU_B` is
reserved. Refresh is a 3 s single-flight background poll dispatched via `MainContext.invoke_full`
(never cross-thread `GLib.idle_add` — that spun the main thread to ~100% CPU, fixed 2026-12-06).

The stack runs as three systemd `--user` units (mirrored in [`systemd-user/`](systemd-user/)):

| Unit | Runs |
|---|---|
| `v100-tray-indicator.service` | the top-bar indicator |
| `v100-switcher.service` | `model_switcher.py` on `:8100` |
| `v100-open-webui.service` | Open WebUI on `:8080` |

Lifecycle helpers live in `linux/scripts/`: `v100-stack-ctl.sh` (status, telemetry pause/resume
via `$XDG_RUNTIME_DIR/v100-eject-in-progress`, workload stop), `v100-safe-eject-desktop.sh`, and
the `v100-pre-shutdown` hook (`setup_v100_pre_shutdown.sh` installs it system-wide).

## Uninstall (Confined to `/home/<user>/v100-llm/`)
Because all user-space runtimes, caches, binaries, and 7B models live strictly inside `/home/<user>/v100-llm/`:
1. Stop any running `llama-server` or `vllm` processes.
2. Remove `/home/<user>/v100-llm/` (`rm -rf /home/<user>/v100-llm`).
3. System packages (`cuda-toolkit-12-8`, `cmake`, `ninja-build`, `ccache`, `python3.12-venv`, `python3.12-dev`, plus `/etc/apt/preferences.d/99-lock-ubuntu-nvidia-driver`) can remain safely without affecting the kernel, driver `580.178.04`, or boot configuration.
