# Dual Tesla V100 SXM2 (TB3 → UT3G → PLX PEX8749) — Comprehensive Benchmark Suite

Verified cross-OS performance measurements across **Ubuntu 24.04.4 LTS** (`6.8.12-v100either2`, NVIDIA `580.178.04`, CUDA `12.8.93`) and **Windows 11 Pro** (Native Boot Camp, `V100BridgeRequirements 0.1.5.4` + Stock WHQL NVIDIA `539.41`, CUDA `12.2`), all collected on an **Apple `iMac18,3`** with **2× NVIDIA Tesla V100 SXM2 32GB (`PG503-216`, `10de:1df2`, `64 GiB` HBM2 total, 6× NVLink 2.0)** behind an **ADT-Link UT3G V1.4 (`T3G`, ASM2464PD)** and **PLX PEX8749** switch.

> For the detailed Apple Silicon comparison (`MacBook Pro M1 Max 64 GB` vs. Dual V100 on `Qwen2.5-7B-Instruct`), see [`M1Max-vs-DualV100-Qwen2.5-7B-Benchmark-Report.md`](M1Max-vs-DualV100-Qwen2.5-7B-Benchmark-Report.md).

---

## 1. Interconnect, PCIe DMA & NVLink 2.0 (`NV6`) Bandwidth

| Metric / Path | Ubuntu 24.04 (`6.8.12-v100either2`, CUDA 12.8) | Windows 11 Pro (`0.1.5.4` + `539.41`, CUDA 12.2) | Notes |
| :--- | :---: | :---: | :--- |
| **Host → GPU Pinned DMA (TB3 / UT3G)** | `1.585–1.588 GB/s` | `1.508 GB/s` | Physical TB3 / ASM2464PD tunnel limit (`0` mismatches) |
| **GPU → Host Pinned DMA (TB3 / UT3G)** | `1.687–1.690 GB/s` | `1.643 GB/s` | `0` mismatches, `0` AER deltas |
| **NVLink 2.0 (`NV6`) Unidirectional P2P** | `108.93–112.46 GB/s` | `143.85–145.02 GB/s` | Verified across both TB3 ports (`06:01.0` & `06:04.0`), cold boot, and live hot-swap |
| **NVLink 2.0 (`NV6`) Simultaneous Bidirectional P2P** | — | **`289.86–289.94 GB/s`** | `256 MiB` concurrent dual-stream `NV6` (`6 × 25.781 GB/s` lanes), `0` mismatches |
| **Concurrent Dual-GPU `sm_70` PTX FMA Stress** | `262,960` / `259,776` iters (`10.0s`, `max_abs_err = 0.0`) | `6.16–6.24 ms` (`max_abs_err = 0.0`) | `40°C/42°C`, `66W/73W`, `0` ECC errors |

**Key Architectural Takeaway:** Once model weights and KV cache reside in the `64 GiB` HBM2 pool (`proc_io.read_bytes = 0` during generation), steady-state LLM inference is governed by **HBM2 (~900 GB/s/GPU)** and **NVLink (`112–290 GB/s`)**—eliminating the `~1.6 GB/s` Thunderbolt 3 bottleneck completely.

---

## 2. Linux LLM Inference Benchmarks (`llama.cpp` + `1Cat-vLLM` `SM_70`)

### A. `Qwen/Qwen3.8-27B` (`ctx=4096`, `6/6` Quality Suite Pass, `0` PCIe AER Deltas)

| Runtime & Configuration | Startup (s) | Fresh / Warm TTFT (ms) | Decode (tok/s) | Peak VRAM GPU0 / GPU1 (MiB) | `1Cat` KV Budget | Spec Acceptance (Tok/Step) |
| :--- | :---: | :---: | :---: | :---: | :---: | :---: |
| `llama.cpp` `Q4_K_M` (1 GPU `A`) | `14.04` | `1307.0 / 291.2` | `34.09` | `18,940 / 4` | — | — |
| `llama.cpp` `Q4_K_M` (2-GPU split, `p2p=off/on`) | `14.03` | `1226.5–1236.5 / 288.7–291.5` | `34.05–34.14` | `9,538 / 10,208` | — | — |
| `llama.cpp` `Q8_0` (2-GPU split, `p2p=off/on`) | `22.04–38.08` | `1142.0–1154.1 / 292.7–307.9` | `26.71–26.72` | `13,746 / 14,160` | — | — |
| `1Cat-vLLM TP=2 NVFP4` (`eager`) | `112.15` | `371.5 / 170.1` | `8.72` | `26,866 / 26,866` | `9.39 GiB` (`76,800` tok) | — |
| `1Cat-vLLM TP=2 NVFP4` (`graph`) | `190.24` | `362.5 / 194.1` | **`47.55`** | `26,676 / 26,676` | `9.16 GiB` (`74,752` tok) | — |
| `1Cat-vLLM TP=2 NVFP4 + MTP4` (`temp=0.0`) | `150.19` | `372.2 / 125.8` | **`133.72`** | `26,936 / 26,930` | `6.65 GiB` (`51,200` tok) | `0.612` (`3.45`) |
| `1Cat-vLLM TP=2 NVFP4 + MTP4` (`temp=0.6`) | `74.13` | `370.3 / 118.2` | **`118.25`** | `26,938 / 26,930` | `6.65 GiB` (`51,200` tok) | — |
| `1Cat-vLLM TP=2 NVFP4 + DFlash2` (`temp=0.0`) | `164.19` | `347.0 / 129.8` | **`135.72`** | `27,682 / 27,676` | `6.08 GiB` (`13,026` tok) | `0.458` (`4.20`) |
| `1Cat-vLLM TP=2 NVFP4 + DFlash2` (`temp=0.6`) | `84.12` | `342.8 / 113.8` | `108.68` | `27,682 / 27,676` | `6.08 GiB` (`13,026` tok) | `0.374` (`3.62`) |
| `1Cat-vLLM TP=2 NVFP4 + DFlash2 + fp8_e4m3 KV` (`temp=0.0`) | `144.17` | `358.9 / 117.7` | **`143.56`** | `27,874 / 27,868` | `6.07 GiB` (`26,053` tok) | `0.456` (`4.19`) |

- **Multimodal Vision (`Qwen3.8-27B`):**
  - `llama.cpp` + `mmproj-Qwen3.8-27B-BF16.gguf`: `264 ms` image encode, `3407.3 ms` E2E, `34.01 tok/s`, `4/4` visual checks PASS.
  - `1Cat-vLLM` (`--mm-processor-cache-gb 0` workaround for `transformers 5.23.0`): `2511.7 ms` E2E, `4/4` visual checks PASS.
- **Production Takeaway:** `MTP4` is the best default `TP=2` choice—within `1.5%` of `DFlash2` greedy (`133.72` vs. `135.72 tok/s`), faster at `temp=0.6` (`118.25` vs. `108.68 tok/s`), and retains **`4×` larger FP16 KV capacity** (`51,200` vs. `13,026` tokens).

### B. `Inkling-2-Mini-NVFP4-256K` (`1Cat-vLLM` `TP=2`, Post-`either2` Stress Test)

| Workload | Throughput | Temps / Health |
| :--- | :---: | :--- |
| **Single-stream via Open WebUI switcher (`:8100`)** | **`42.60 tok/s`** | `45°C / 48°C`, `0` ECC errors |
| **`c=4` Parallel Concurrent Stress (`TP=2`)** | **`83.34–85.87 tok/s` aggregate** | `45°C / 48°C`, `0` ECC errors, `0` AER deltas |

### C. `Qwen2.5-7B-Instruct` — Dual V100 vs. Apple MacBook Pro M1 Max (`64 GB`)

| Workload (`ctx=4096, temp=0`) | M1 Max (`Metal` GGUF) | M1 Max (`mlx-lm`) | Dual V100 (`llama.cpp` / `1Cat-vLLM`) | Speedup vs. M1 Max |
| :--- | :---: | :---: | :--- | :---: |
| **Q4_K_M / 4-bit (1 req)** | `46.88 tok/s` | `68.87 tok/s` | **`116.07 tok/s`** (`1-GPU`, `12.8 ms` warm TTFT) | **`2.48×` Metal / `1.69×` MLX** |
| **Q8_0 / 8-bit (1 req)** | — | `40.04 tok/s` | **`90.27 tok/s`** (`1-GPU`, `14.8 ms` warm TTFT) | **`2.25×` MLX** |
| **FP16 / BF16 (1 req)** | — | `22.63 tok/s` | `53.56 tok/s` (`1-GPU llama.cpp`), **`73.57 tok/s`** (`2-GPU 1Cat TP=2 graph`) | **`3.25×` MLX** |
| **2× Concurrent Aggregate** | `58.50 tok/s` | `89.69 tok/s` (4-bit) / `58.33 tok/s` (8-bit) | **`220.26 tok/s`** (`2×1 Q4_K_M`), **`176.00 tok/s`** (`2×1 Q8_0`), **`91.69 tok/s`** (`2×1 1Cat FP16`) | **`2.46–3.77×` aggregate** |

---

## 3. Windows 11 3D Graphics & Gaming Benchmarks (`539.41` WDDM / Hybrid & Dual-WDDM)

### A. GravityMark (`200,000` Asteroids, TAA, `167 s` Full Benchmark Runs)

| API & GPU Topology | Resolution | Result (FPS / Score) | Temps / Stability | Notes |
| :--- | :---: | :---: | :---: | :--- |
| **Direct3D 11 (`1× V100` Hybrid)** | `1920×1080` | **`73.1 FPS` (`12,212`)** | `35°C`, `0` errors | Silky smooth (prior baseline `72.7 FPS / 12,140`) |
| **Vulkan (`1× V100` Hybrid)** | `1920×1080` | **`71.2 FPS` (`11,899`)** | `36°C`, `0` errors | Smooth API switching (prior baseline `70.3 FPS / 11,751`) |
| **Vulkan (`1× V100` Hybrid)** | `4K` (`3840×2160`) & `5K` (`5120×2880`) | Smooth pass | `0` `WATCHDOG` / `0` ECC | Verified with live FPS/sensor telemetry |
| **Vulkan 2-Way SFR (`2× V100` Dual-WDDM)** | `1920×1080` | **`64.6 FPS` (`10,800`)** | `40°C/41°C`, `0` errors | Strictly `V100 + V100` (`-split 2`); GravityMark caps secondary multi-GPU at `60 FPS` |
| **Vulkan 2-Way AFR (`2× V100` Dual-WDDM)** | `1920×1080` | **`54.1 FPS` (`9,033`)** | `0` errors | Strictly `V100 + V100` (`-alternate 2`) |
| **Direct3D 12 (`1× V100` + `dxgi.dll` `depth=0` proxy)** | `1920×1080` | **`45.2 FPS` (`7,559`)** | `0` errors (2× full runs) | `~8 ms/frame` delta from `depth=0` pre-present fence serialization; `depth=1` A/B crashed in `1–2 s` |

### B. *Control* (`Control_DX11.exe` & `Control_DX12.exe`)

| API & Settings | Resolution | Result / Observation | Notes |
| :--- | :---: | :--- | :--- |
| **DirectX 12 + `dxgi.dll` (`depth=0` proxy), RT OFF** | **`4K` (`3840×2160`)** (`R10G10B10A2`) | **PASS — `9,000+` consecutive frames (~6 min smooth gameplay)** | `36°C/44°C`, `0` `nvlddmkm`, `0` `Display 4101`, `0` `WATCHDOG`, `0` `WHEA`, `0` ECC |
| **DirectX 12 + `dxgi.dll` (`depth=0` proxy), RT Medium** | **`4K` (`3840×2160`)** | `1,800+` frames (**`~40 FPS`**, ~45–60s), then `0x141` TDR | Boundary finding: Volta (`sm_70`) lacks hardware RT Cores; shader-emulated DXR/async BVH compute can exceed default 2s `TdrDelay`. **Keep RT OFF** for rock-solid 4K DX12. |
| **DirectX 12 (unfenced, no proxy)** | `1080p` | **FAIL** (~10s → `0x141 nvlddmkm+10ae440` → `0x101`) | Reproduced before `dxgi.dll` fence proxy breakthrough |

### C. Synthetic D3D12 Offscreen & Hybrid Present Stress (`F1` / `F4` Probes)

| Probe | Result | Notes |
| :--- | :---: | :--- |
| **Offscreen D3D12 Clear/Readback (`500` iters)** | `1,147 MB/s` | PASS on both V100s |
| **Offscreen `F1` Heavy Shader Stress** | **`356.6 FPS` (`207.5 W`)** | Proves V100 D3D12 compute/raster engine is healthy |
| **Staged D3D12 `heavy` (`512 MiB` VRAM, `100k` instanced tris/frame)** | **`182.5 FPS`** (`2,738` frames, `273.8M` tris) | Saturates `~1.51 GB/s` TB3 Hybrid presentation copy |
| **Unfenced `F1` via `dxgi.dll` (`depth=0`) — VSync (`--sync 1`)** | **`~59.9 FPS`** (`902` frames, `hr=0x0`) | PASS |
| **Unfenced `F1` via `dxgi.dll` (`depth=0`) — Uncapped (`--sync 0`)** | **`~175.5 FPS`** (`2,685` frames, `hr=0x0`) | PASS |
| **Unfenced `F4` via `dxgi.dll` (`depth=0`) — 3 queues + `3.5 GiB` placed VRAM** | **PASS (`hr=0x0`)** | `DIRECT + COMPUTE + 21.11 GiB COPY + 3.47 GiB` placed VRAM |
