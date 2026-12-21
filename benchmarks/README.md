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

### B. `Inkling-2-Mini-NVFP4` (`1Cat-vLLM` `TP=2`, v1.5.5, validated 2026-12-06 vs saved benchmark JSONs)

**B-1. Single-stream + DSpark7, FP16 `256K` ctx** — `results_v155_256k_fp16_dspark7.json`

| Workload | Throughput | Health |
| :--- | :---: | :--- |
| **`T=0.0` prose / code / math / long_prefill** | **`153.06` / `165.81` / `213.72` / `234.37 tok/s`** | `45°C / 48°C`, `0` ECC, `0` AER |
| **`T=1.0` prose / code / math** | `139.00` / `163.17` / `198.87 tok/s` | same |
| **20-prompt quality** | `20/20` PASS | `0` AER / `0` swap |
| **Needle recall (`16K` / `131K` / `240K`)** | `192.83` / `114.39` / `60.32 tok/s` · `3/3` each | `0` preemptions |

**B-2. Mixed FP8 `1M` ctx + DSpark7 (960K `3f23aa95`)** — `results_v155_1m_fp8_76d298e2_dspark7_diag.json` + `results_v155_960k_fp8_3f23aa95_dspark7_948k.json`

| Workload | Throughput | Health |
| :--- | :---: | :--- |
| **`T=0.0` prose / code / math** | **`156.92` / `160.06` / `199.45 tok/s`** | `45°C / 48°C`, `0` ECC |
| **20-prompt quality** | `20/20` PASS | `0` AER / `0` swap |
| **Needle recall (`16K` / `240K`)** | `199.42` / `61.26 tok/s` · `3/3` each | `0` preemptions |
| **948,502-token needle** | `942.31 prefill tok/s` / `25.01 tok/s` decode · `3/3` | `0` AER / `0` swap |

**B-3. Plain mixed FP8 `1M` ctx (108/432 split-KV), long-context** — `results_v155_split_pass1_S108_C432.json` + `results_v155_1m_fp8_a1_hardened_S108_C432_948k.json` + `results_v155_split_pass3_c4warm240k_S108_C432.json`

| Workload | Throughput | Health |
| :--- | :---: | :--- |
| **Plain `1M`, `T=0.0` `prose`/`code`/`math` (`64/256`, `a1_hardened`)** | `107.59` / `107.18` / `107.13 tok/s` | `0` AER |
| **240K needle (`108/432`)** | `73.80 tok/s` decode · `2,634.28 prefill tok/s` · `3/3` | `0` preemptions |
| **480K needle (`108/432`)** | `55.59–56.60 tok/s` decode · `1,646.23 prefill tok/s` | `0` preemptions |
| **948,502-token needle (`108/432`)** | `40.95 tok/s` decode · `951.95 prefill tok/s` · `3/3` | `0` AER |
| **4 concurrent distinct 240K contexts (`108/432`, overlap)** | **`120.67 tok/s` aggregate** (`91.83` client agg) | `0` preemptions |

(Baseline plain FP8 `64/256` numbers for reference: `240K 64.9`, `480K 45.07`, `950K 29.44 tok/s`, `20/20` — see `results_v155_1m_fp8_a1_hardened.json`.)

**Stale (pre-v1.5.5 256K baseline):** `42.60 tok/s` single-stream via switcher + `83.34–85.87 tok/s` aggregate `c=4` — replaced by the v1.5.5 numbers above.

### C. `Qwen4-35B-A3B-NVFP4` — `1Cat-vLLM` `main` `a040bf6a` (`TP=2`, `SM70`) — validated 2026-12-06

**C-1. "Qwen4 Fast"** — `results_4A_winner_fast_dflash2_gpu.json`

`DFlash2-7` (`block=8`) + 100% GPU-VRAM Engram/PLE + `NV6` custom AR · `253,952` max ctx · `305,452` KV tokens (`FP16` KV) · `gpu=0.92` · `max-num-seqs 8` · `--default-chat-template-kwargs '{"enable_thinking": true}'`

| Workload | Throughput | Health |
| :--- | :---: | :--- |
| **`T=0.0` prose / code / math** | **`163.1` / `327.5` / `382.9 tok/s`** | `54–57°C`, `0` ECC |
| **`T=1.0` prose / code / math** | `110.5` / `232.5` / `298.5 tok/s` | same |
| **Concurrency `C=4` / `C=8`** | `389.2` / `464.3 tok/s` aggregate | `0` AER / `0` swap |
| **240K 3-needle** | `195.3 tok/s` decode · `8,564 tok/s` prefill · `3/3` | `0` preemptions |
| **20-prompt quality + vision/tools/reasoning** | `20/20` PASS, 4/4 images, qwen3_coder tools, qwen3 reasoning | `0` AER / `0` swap |

**C-2. "Qwen4 1M Long"** — `results_4B_winner_1m_mtp4_int8kv.json` + `results_2D_main_mtp4_int8kv_1m.json`

Native `MTP4` + `#1720`/`#1721` (`PROMPT_LOOKUP=1`) + `--ple-offload disk` + `int8_per_token_head` KV · `1,048,576` max ctx · `2,213,660` KV tokens (`INT8`) · `gpu=0.92` · `max-num-seqs 8` · same thinking default as Fast

| Workload | Throughput | Health |
| :--- | :---: | :--- |
| **`T=0.0` prose / code / math / code_rewrite** | **`131.5` / `186.7` / `177.3` / `277.4 tok/s`** | `49–52°C`, `0` ECC |
| **`T=1.0` prose / code / math / code_rewrite** | `125.8` / `177.6` / `168.1` / `216.9 tok/s` | same |
| **Concurrency `C=4` / `C=8`** | `292.7` / `379.1 tok/s` aggregate | `0` AER / `0` swap |
| **950K 3-needle** | `97.6 tok/s` decode · `5,256 prefill tok/s` · `3/3` | `0` AER / `0` swap |
| **20-prompt quality + vision/tools/reasoning** | `20/20` PASS, 4/4 images, qwen3_coder tools, qwen3 reasoning | `0` AER |

(Alternate long profile `2E` = `DFlash2-7` + `--ple-offload disk` + `int8` KV · `1,654,875` KV · 950K `83.25 tok/s` decode — not promoted; see `results_2E_main_dflash2_int8kv_1m.json`.)

### D. `Qwen2.5-7B-Instruct` — Dual V100 vs. Apple MacBook Pro M1 Max (`64 GB`)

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
