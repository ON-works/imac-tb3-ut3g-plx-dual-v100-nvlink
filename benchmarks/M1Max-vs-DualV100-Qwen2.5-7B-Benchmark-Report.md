# Qwen2.5-7B-Instruct Comparative Benchmark Report: Apple M1 Max (macOS) vs. Dual NVIDIA V100 (Intel Linux)

## 1. Executive Summary

An apples-to-apples comparative benchmark was executed on **Apple M1 Max (64 GB Unified Memory, 32-core Metal GPU)** against the **Dual NVIDIA V100 (Intel Linux)** `Qwen2.5-7B-Instruct` baseline (`ctx=4096`, `temp=0`, zero host swap delta).

* **Overall Verdict**: The **Dual V100 Linux** machine is substantially faster for **prompt prefill (~8–13×)**, **single-stream decode (~1.7–2.5×)**, and **2x concurrent aggregate throughput (~2.5–5.4×)**, directly reflecting V100's HBM2 bandwidth (~900 GB/s per GPU vs. ~400 GB/s unified memory on M1 Max) and FP16 Tensor Core compute (~125 TFLOPS vs. M1 Max Metal).
* **Where M1 Max + MLX Excels**: Cold model startup is **~6–10× faster** (`1.11–2.10 s` on MLX vs. `12.03 s` on V100 `llama.cpp` and `38.11–66.13 s` on `1Cat-vLLM`), and using Apple-native **MLX** (`mlx-lm 0.32.2`) instead of `llama.cpp` Metal improves M1 Max `4-bit` single-stream decode by **1.47×** (`68.87` vs. `46.88 tok/s`) and `2x` concurrent aggregate by **1.77×** (`89.69` vs. `50.77 tok/s`).

---

## 2. Hardware & Software Environment Comparison

| Property | Local Workstation (Apple Silicon) | Reference Baseline (Dual V100) |
| :--- | :--- | :--- |
| **Machine / Arch** | `MacBookPro18,2` (`arm64`) | Intel x86_64 Linux |
| **OS** | macOS 27.0.1 (Build `26A434`) | Linux |
| **CPU** | Apple M1 Max — 10 cores (8P + 2E) | Intel Xeon/Core |
| **GPU** | **32-core Apple M1 Max GPU** (Metal) | **2x NVIDIA Tesla V100** (32 GiB HBM2 each) |
| **Memory & Bandwidth** | **64 GB Unified Memory** (~400 GB/s) | 64 GiB total VRAM (~900 GB/s per GPU) + Host RAM |
| **Metal Wired Limit** | `iogpu.wired_limit_mb: 0` (OS default) | N/A (CUDA) |
| **Inference Engines** | LM Studio `0.4.26+4` (`llama.cpp@2.73.0` / `llama-server 0.9.0-dev` `494d0f4`), `mlx-lm 0.32.2` (`mlx 0.32.4`) | `llama.cpp b12413`, `1Cat-vLLM v1.5.3` |
| **Storage** | APFS NVMe SSD (518–519 GiB free) | `/mnt/shared` (`ntfs3`, 1.6T free) |

---

## 3. Benchmark Methodology & Parity Controls

* **Model**: `Qwen2.5-7B-Instruct`
  * **16-bit**: `mlx-community/Qwen2.5-7B-Instruct-bf16` (~14.19 GiB weights)
  * **8-bit**: `mlx-community/Qwen2.5-7B-Instruct-8bit` (~7.54 GiB weights)
  * **4-bit**: `lmstudio-community/Qwen2.5-7B-Instruct-GGUF` (`Q4_K_M`, 4.36 GiB) and `mlx-community/Qwen2.5-7B-Instruct-4bit` (~3.99 GiB)
* **Parameters**: `ctx=4096`, `temp=0` (greedy deterministic), full GPU offload (`--gpu max` / `-ngl 999`).
* **Prompting**:
  * **Cold Prefill**: 750-token prompt (chat-templated) with empty KV cache. For MLX, both **first-call (including Metal shader JIT)** and **post-warmup** cold prefill times are reported.
  * **Warm Cache**: Shared prefix KV-cache hit with a short continuation turn.
  * **Concurrency**: `2x` parallel requests (`--parallel 2` in LM Studio `llama.cpp`; `mlx_lm.batch_generate` `batch=2` in MLX).
  * **Residency**: `sysctl vm.swapusage` delta verified at `0.0 MiB` across all runs.

---

## 4. Category A — 16-bit Reference Comparison (`F16` / `FP16` / `BF16`, `ctx=4096`, `temp=0`)

| Engine & Stage | Configuration | Startup (s) | Cold Prefill TTFT (ms / tok/s) | Warm Cache TTFT (ms) | Warm Decode (tok/s) | Aggregate (tok/s) | Memory / VRAM | Swap Delta |
| :--- | :--- | :---: | :---: | :---: | :---: | :---: | :--- | :---: |
| **V100** `llama.cpp b12413 (2h)` | GPU_A solo, F16, P2P unset | 12.03 | 125.58 / 3,838 | 22.24 | 53.56 | 53.56 | 14,218 MiB | 0.0 MiB |
| **V100** `llama.cpp b12413 (2i)` | GPU_A,B layer split, F16 | 12.03 | 131.28 / 3,671 | 22.22 | 53.57 | 53.57 | [7,392, 7,460] MiB | 0.0 MiB |
| **V100** `1Cat-vLLM v1.5.3 (5a)` | GPU_A TP1 eager, FP16 | 38.11 | 111.47 / 4,324 | 110.94 | 32.27 | 32.27 | 24,640 MiB | 0.0 MiB |
| **V100** `1Cat-vLLM v1.5.3 (5b)` | GPU_A,B TP2 eager | 50.11 | 103.79 / 4,644 | 81.72 | 25.33 | 25.33 | [25,124, 25,124] MiB | 0.0 MiB |
| **V100** `1Cat-vLLM v1.5.3 (5c)` | GPU_A,B TP2 Graph/AOT | 66.13 | **78.01 / 6,179** | 71.46 | **73.57** | 73.57 | [25,106, 25,106] MiB | 0.0 MiB |
| **V100** `1Cat-vLLM v1.5.3 (5d)` | 2x1 concurrent TP1 Graph | 60.12 | 125.92, 125.80 | 67.82, 67.51 | 45.84, 45.85 | **91.69** | [24,562, 24,562] MiB | 0.0 MiB |
| **M1 Max** `mlx-lm 0.32.2` | Metal Unified, BF16, 1-stream | **1.30** | 1,588.34 / 472.75 *(2,749.07 ms w/ JIT)* | 263.00 | 22.63 *(22.10 warm)* | 22.63 | 14,893–15,991 MiB | 0.0 MiB |
| **M1 Max** `mlx-lm 0.32.2` | Metal Unified, BF16, `batch=2` | — | — / 458.17 | — | 8.48 / stream | 16.95 | 16,221 MiB | 0.0 MiB |

---

## 5. Category B — Quantized Baseline (`8-bit` & `4-bit`, `ctx=4096`, `temp=0`)

| Platform & Engine | Quantization | Startup (s) | Cold Prefill TTFT (ms / tok/s) | Warm Cache TTFT (ms) | Warm Decode (tok/s) | 2x Concurrent Aggregate (tok/s) | Memory / VRAM | Swap Delta |
| :--- | :--- | :---: | :---: | :---: | :---: | :---: | :--- | :---: |
| **V100** `llama.cpp b12413` | `Q8_0` (8.03 GiB) | — | — | — | **90.27** | **176.00** (`88.02 + 87.98`) | 8.03 GiB | 0.0 MiB |
| **M1 Max** `mlx-lm 0.32.2` | `8-bit` (~7.54 GiB) | **2.10** | 1,681.90 / 446.63 *(2,064.65 ms w/ JIT)* | 146.55 | **40.04** | **58.33** (`batch=2`) | 8,297–12,680 MiB | 0.0 MiB |
| **V100** `llama.cpp b12413` | `Q4_K_M` (5.03 GiB) | — | — | — | **116.07** | **220.26** (`110.13 + 110.13`) | 5.03 GiB | 0.0 MiB |
| **M1 Max** `LM Studio llama.cpp@2.73.0` | `Q4_K_M` (4.68 GB) | 7.45 | 1,902.73 / 394.17 *(750 tok)* | **104.47** | **46.88** | **50.77** (`25.39 + 25.38`) | 4.68 GB | 0.0 MiB |
| **M1 Max** `mlx-lm 0.32.2` | `4-bit` (~4.0–5.0 GB) | **1.11** | 1,514.07 / 495.94 *(3,012.23 ms w/ JIT)* | 134.23 | **68.87** | **89.69** (`batch=2`) | 4,682–5,283 MiB | 0.0 MiB |

---

## 6. Key Engineering Takeaways for the V100 Project

1. **Bandwidth Scaling Holds**: M1 Max (~400 GB/s) achieves ~83–86% theoretical memory bandwidth efficiency under MLX (`22.63 tok/s` BF16, `40.04 tok/s` 8-bit, `68.87 tok/s` 4-bit), trailing a single V100 (~900 GB/s) by **1.69×–2.37×** on single-stream decode.
2. **Prefill Compute Gap**: V100's FP16 Tensor Cores deliver **~8–13×** higher prompt prefill throughput (`3,671–6,179 tok/s` vs. `394–496 tok/s` on M1 Max).
3. **2x Concurrency Architecture Difference**: Dual V100 (`2x1` independent instances) scales nearly linearly (`176.00` / `220.26 tok/s`) because each card has an independent 900 GB/s HBM2 bus. M1 Max shares one 400 GB/s bus across concurrent streams (`89.69 tok/s` MLX 4-bit, `58.33 tok/s` MLX 8-bit, `16.95 tok/s` MLX BF16).
4. **MLX vs. `llama.cpp` on Apple Silicon**: On M1 Max, native MLX outperforms LM Studio's `llama.cpp@2.73.0` Metal backend on `4-bit` by **1.47×** (single-stream decode), **1.77×** (`2x` concurrent), and **6.7×** (cold load time).
