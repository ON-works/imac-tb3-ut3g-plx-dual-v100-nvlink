# `v100_dxgi_fence_proxy` — App-Local Pre-Present Fence `dxgi.dll` for Headless Tesla V100 DX12

## Why This Exists
On the headless Dual Tesla V100 (`10DE:1DF2`) behind TB3 Port #1 (`06:01.0`) -> UT4G -> PLX PEX8749 in Windows 11 Hybrid presentation (`1 WDDM + 1 TCC` or `Dual-WDDM` presenting through `Radeon Pro 575`), native D3D12 applications that pipeline `in-flight DIRECT depth >= 2` into `IDXGISwapChain::Present` hit a deterministic `0x141` TDR (`nvlddmkm+10ae440`) -> `0x101` freeze within ~2 seconds.

This minimal (`173 KB`, static CRT, zero overlay, zero ImGui) app-local `dxgi.dll` passthrough proxy forwards all 20 exports (`@1..@20`) to `C:\Windows\System32\dxgi.dll`, intercepts `CreateSwapChain*` when `pDevice` is an `ID3D12CommandQueue`, and drains a single `ID3D12Fence` (bounded `5000 ms`) immediately before forwarding `Present` / `Present1` (and `ResizeBuffers*` / `SetFullscreenState`).

## Verified Results (`2026-12-01`)
- **Binary SHA256:** `392C3D2EDB9BA5D233F6C7AE2ED82245436A10E7BA7D97320A1782B485391766`
- **Unfenced Mode F1 VSync (`--sync 1`):** `902` frames (`~59.9 FPS`), `0x00000000`
- **Unfenced Mode F1 Uncapped (`--sync 0`):** `2,685` frames (`~175.5 FPS`), `0x00000000`
- **Unfenced Mode F4 Uncapped (`--sync 0`, 3 queues + `3.5 GiB` placed VRAM):** PASS, `0x00000000`
- **`Control_DX12.exe` (`3840x2160`, `DXGI_FORMAT_R10G10B10A2_UNORM`, VSync):** `9,000+` consecutive frames (~6 min gameplay), `0` `nvlddmkm`/`Display 4101`/`WATCHDOG`/`WHEA`/ECC errors.
- **`GravityMark.exe -direct3d12` (`1920x1080`, 200,000 asteroids, TAA, `167.1 s`):** **PASS — `Score 7,559`, `45.2 FPS`** (note: launch from `D:\GravityMark\bin` so `../data.zip` opens; `45.2 FPS` vs `72.7 FPS` DX11 / `70.3 FPS` Vulkan reflects the expected `depth=1` CPU/GPU/Hybrid-blit serialization bubble).

## How to Reuse on Any Offline/Single-Player DX12 App or Benchmark
1. Copy **`dxgi.dll`** into the same folder as the target `.exe` (do **not** place in `System32`; do **not** use with kernel anti-cheat multiplayer titles).
2. Ensure the target `.exe` is set to High Performance (`GpuPreference=2;`) in Windows Graphics Settings.
3. Keep AMD Adrenalin `Radeon Anti-Lag` and `Radeon Enhanced Sync` **Disabled** (good Hybrid presentation hygiene).
4. Run in **Hybrid** (`1 WDDM + 1 TCC`) or **Dual-WDDM** mode, and check `v100_dxgi_proxy.log` created alongside the `.exe` to confirm `ProxyDXGISwapChain created` on the Tesla LUID and `Present #... -> 0x00000000`.
5. **Rollback:** Delete the app-local `dxgi.dll` (and `v100_dxgi_proxy.log`) from the app folder.

## Rebuilding
Mount EWDK ISO (`D:\ewdk\EWDK_ni_release_svc_prod1_22621_230929-1800.iso` on `G:`) and run `build_dxgi_proxy.cmd`.
