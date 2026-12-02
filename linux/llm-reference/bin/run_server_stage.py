#!/usr/bin/env python3
"""
Bounded lifecycle, readiness, residency/IO telemetry, disk-floor, and AER-delta runner.
Supports single server or dual simultaneous independent servers (2x1).
"""
import argparse
import concurrent.futures
import json
import os
import re
import shutil
import signal
import subprocess
import sys
import time
import urllib.error
import urllib.request


COLLECT_SH = os.path.expanduser("~/v100-tests/linux/scripts/collect_nvidia_state.sh")
EVAL_PY = os.path.expanduser("~/v100-llm/bin/eval_openai_endpoint.py")
ONE_CAT_CACHE = os.path.expanduser("~/v100-llm/1cat/cache")


def wait_for_ready(port: int, proc: subprocess.Popen, timeout_s: int, log_path: str) -> float:
    t0 = time.perf_counter()
    url_models = f"http://127.0.0.1:{port}/v1/models"
    last_report = t0
    while True:
        rc = proc.poll()
        if rc is not None:
            raise RuntimeError(f"Server on port {port} exited early with code {rc}; see {log_path}")
        elapsed = time.perf_counter() - t0
        if elapsed > timeout_s:
            raise TimeoutError(f"Server on port {port} did not become ready within {timeout_s}s; see {log_path}")
        try:
            with urllib.request.urlopen(url_models, timeout=3.0) as resp:
                if resp.status == 200:
                    body = json.loads(resp.read().decode("utf-8", errors="replace"))
                    if body.get("data") or body.get("object") == "list":
                        return round(time.perf_counter() - t0, 2)
        except Exception:
            pass

        now = time.perf_counter()
        if now - last_report >= 30.0:
            jit_procs = ""
            try:
                out = subprocess.check_output(["pgrep", "-a", "-f", "(nvcc|ptxas|ninja)"], text=True)
                jit_procs = f" active_jit=[{out.strip().replace(chr(10), '; ')}]"
            except subprocess.CalledProcessError:
                pass
            print(f"  [wait port={port}] {elapsed:.0f}s / {timeout_s}s{jit_procs}", flush=True)
            last_report = now
        time.sleep(2.0)


def get_process_tree_pids(root_pid: int) -> list[int]:
    pids = [root_pid]
    try:
        children = subprocess.check_output(["pgrep", "-P", str(root_pid)], text=True).split()
        for cp in children:
            pids.extend(get_process_tree_pids(int(cp)))
    except Exception:
        pass
    return sorted(set(pids))


def probe_proc_mem(root_pid: int) -> dict:
    total_rss = 0.0
    max_hwm = 0.0
    total_swap = 0.0
    per_pid = []
    for pid in get_process_tree_pids(root_pid):
        info = {"pid": pid, "vm_rss_mib": None, "vm_hwm_mib": None, "vm_swap_mib": None}
        try:
            with open(f"/proc/{pid}/status", "r", encoding="utf-8") as f:
                for line in f:
                    if line.startswith("VmRSS:"):
                        v = round(int(line.split()[1]) / 1024.0, 1)
                        info["vm_rss_mib"] = v
                        total_rss += v
                    elif line.startswith("VmHWM:"):
                        v = round(int(line.split()[1]) / 1024.0, 1)
                        info["vm_hwm_mib"] = v
                        max_hwm = max(max_hwm, v)
                    elif line.startswith("VmSwap:"):
                        v = round(int(line.split()[1]) / 1024.0, 2)
                        info["vm_swap_mib"] = v
                        total_swap += v
        except FileNotFoundError:
            pass
        per_pid.append(info)
    return {
        "root_pid": root_pid,
        "tree_vm_rss_mib": round(total_rss, 1),
        "tree_vm_swap_mib": round(total_swap, 2),
        "per_pid": per_pid,
    }


def read_proc_io_tree(root_pid: int) -> dict:
    agg = {"rchar": 0, "wchar": 0, "syscr": 0, "syscw": 0, "read_bytes": 0, "write_bytes": 0}
    unreadable = []
    for pid in get_process_tree_pids(root_pid):
        try:
            with open(f"/proc/{pid}/io", "r", encoding="utf-8") as f:
                for line in f:
                    k, v = line.split(":", 1)
                    k = k.strip()
                    if k in agg:
                        agg[k] += int(v.strip())
        except Exception as exc:
            unreadable.append(f"{pid}:{type(exc).__name__}")
    return {"totals": agg, "unreadable_pids": unreadable}


def read_partition_diskstats(dev_name: str = "nvme0n1p3") -> dict:
    try:
        with open("/proc/diskstats", "r", encoding="utf-8") as f:
            for line in f:
                parts = line.split()
                if len(parts) >= 14 and parts[2] == dev_name:
                    return {
                        "device": dev_name,
                        "reads_completed": int(parts[3]),
                        "sectors_read": int(parts[5]),
                        "read_mib": round(int(parts[5]) * 512 / (1024 ** 2), 3),
                        "writes_completed": int(parts[7]),
                        "sectors_written": int(parts[9]),
                    }
    except Exception:
        pass
    return {"device": dev_name, "error": "not_found"}


def dir_size_mib(path: str) -> float:
    if not os.path.exists(path):
        return 0.0
    total = 0
    for root, _, files in os.walk(path):
        for fn in files:
            fp = os.path.join(root, fn)
            try:
                total += os.path.getsize(fp)
            except OSError:
                pass
    return round(total / (1024 ** 2), 2)


def parse_server_log_telemetry(log_path: str) -> dict:
    extracted = {
        "llamacpp_offload_lines": [],
        "llamacpp_buffer_lines": [],
        "vllm_memory_lines": [],
        "vllm_sm70_or_collective_lines": [],
    }
    try:
        with open(log_path, "r", encoding="utf-8", errors="replace") as f:
            for line in f:
                s = line.strip()
                if "offloaded" in s and "layers to GPU" in s:
                    extracted["llamacpp_offload_lines"].append(s)
                elif any(tok in s for tok in ("CUDA0", "CUDA1", "CUDA_Host", "RS buffer", "KV buffer size", "compute buffer size", "Flash Attention enabled", "common_memory_breakdown_print")):
                    extracted["llamacpp_buffer_lines"].append(s)
                elif any(tok in s for tok in ("Model loading took", "Memory profiling takes", "Available KV cache memory", "GPU KV cache size", "Mamba cache", "maximum concurrency")):
                    extracted["vllm_memory_lines"].append(s)
                elif any(tok in s for tok in ("all-reduce", "PYNCCL", "sm70_", "DFlash", "MTP", "Graph capturing", "Using ", "custom all-reduce")):
                    extracted["vllm_sm70_or_collective_lines"].append(s)
    except FileNotFoundError:
        pass
    for k in extracted:
        extracted[k] = extracted[k][-40:]
    return extracted


def try_get_json(url: str):
    try:
        with urllib.request.urlopen(url, timeout=5.0) as resp:
            return json.loads(resp.read().decode("utf-8", errors="replace"))
    except Exception:
        return None


def terminate_proc(proc: subprocess.Popen):
    if proc.poll() is not None:
        return
    try:
        pgid = os.getpgid(proc.pid)
        os.killpg(pgid, signal.SIGTERM)
    except Exception:
        proc.terminate()
    try:
        proc.wait(timeout=25)
    except subprocess.TimeoutExpired:
        try:
            pgid = os.getpgid(proc.pid)
            os.killpg(pgid, signal.SIGKILL)
        except Exception:
            proc.kill()
        proc.wait(timeout=10)


def run_eval_worker(
    port: int,
    model: str,
    out_json: str,
    warm_runs: int,
    cache_hit_runs: int,
    suite: str,
    temperature: float,
    top_p: float | None,
    thinking_check: bool,
    extra_body: str | None,
) -> dict:
    cmd = [
        sys.executable,
        EVAL_PY,
        "--base-url",
        f"http://127.0.0.1:{port}",
        "--model",
        model,
        "--suite",
        suite,
        "--warm-runs",
        str(warm_runs),
        "--cache-hit-runs",
        str(cache_hit_runs),
        "--temperature",
        str(temperature),
        "--out-json",
        out_json,
    ]
    if top_p is not None:
        cmd.extend(["--top-p", str(top_p)])
    if thinking_check:
        cmd.append("--thinking-check")
    if extra_body:
        cmd.extend(["--extra-body", extra_body])
    res = subprocess.run(cmd, capture_output=True, text=True)
    with open(out_json + ".runner.log", "w", encoding="utf-8") as lf:
        lf.write(f"rc={res.returncode}\n---STDOUT---\n{res.stdout}\n---STDERR---\n{res.stderr}\n")
    if res.returncode != 0:
        raise RuntimeError(f"Eval failed on port {port}: rc={res.returncode}\n{res.stdout}\n{res.stderr}")
    with open(out_json, "r", encoding="utf-8") as f:
        return json.load(f)


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--stage", required=True)
    ap.add_argument("--out-dir", required=True)
    ap.add_argument("--model-name", required=True)
    ap.add_argument("--startup-timeout", type=int, default=600)
    ap.add_argument("--warm-runs", type=int, default=3)
    ap.add_argument("--cache-hit-runs", type=int, default=2)
    ap.add_argument("--suite", choices=["legacy", "qwen38"], default="qwen38")
    ap.add_argument("--temperature", type=float, default=0.0)
    ap.add_argument("--top-p", type=float, default=None)
    ap.add_argument("--thinking-check", action="store_true")
    ap.add_argument("--extra-body", default=None)
    ap.add_argument("--min-root-free-gib", type=float, default=75.0)
    ap.add_argument("--cmd", required=True, action="append", help="Server command as shell string; pass twice for 2x1")
    ap.add_argument("--port", required=True, type=int, action="append", help="Matching port per --cmd")
    ap.add_argument("--sm70-probe", action="store_true")
    args = ap.parse_args()

    if len(args.cmd) != len(args.port):
        ap.error("--cmd and --port must be specified the same number of times")

    root_free_pre_gib = round(shutil.disk_usage("/").free / (1024 ** 3), 2)
    cache_pre_mib = dir_size_mib(ONE_CAT_CACHE)
    if root_free_pre_gib < args.min_root_free_gib:
        raise RuntimeError(f"Root / free space {root_free_pre_gib} GiB < floor {args.min_root_free_gib} GiB before stage")

    os.makedirs(args.out_dir, exist_ok=True)
    preflight_json = os.path.join(args.out_dir, f"{args.stage}-preflight.json")
    subprocess.run(
        [
            sys.executable,
            os.path.expanduser("~/v100-llm/bin/resolve_v100_gpus.py"),
            "--select",
            "AB",
            "--check-only",
            "--record-out",
            preflight_json,
        ],
        check=True,
    )
    pre_dir = os.path.join(args.out_dir, f"{args.stage}-state-pre")
    post_dir = os.path.join(args.out_dir, f"{args.stage}-state-post")

    subprocess.run([COLLECT_SH, "--out-dir", pre_dir], check=True, stdout=subprocess.DEVNULL)

    procs = []
    log_handles = []
    startup_times = {}
    proc_mem_loaded = {}
    sm70_accel = {}
    io_pre = {}
    io_post = {}
    disk_pre = {}
    disk_post = {}
    eval_reports = {}
    proc_mem_post_eval = {}

    try:
        for cmd_str, port in zip(args.cmd, args.port):
            log_path = os.path.join(args.out_dir, f"{args.stage}-server-{port}.log")
            lh = open(log_path, "w", encoding="utf-8")
            log_handles.append(lh)
            print(f"[{args.stage}] Starting server on port {port} -> {log_path}", flush=True)
            p = subprocess.Popen(
                ["bash", "-lc", cmd_str],
                stdout=lh,
                stderr=subprocess.STDOUT,
                preexec_fn=os.setsid,
            )
            procs.append((port, log_path, p))

        for port, log_path, p in procs:
            ready_s = wait_for_ready(port, p, args.startup_timeout, log_path)
            startup_times[port] = ready_s
            proc_mem_loaded[port] = probe_proc_mem(p.pid)
            maps_out = os.path.join(args.out_dir, f"{args.stage}-proc-maps-{port}.txt")
            with open(maps_out, "w", encoding="utf-8") as mf:
                for tpid in get_process_tree_pids(p.pid):
                    mf.write(f"=== PID {tpid} (.so + model mmap paths) ===\n")
                    try:
                        with open(f"/proc/{tpid}/maps", "r", encoding="utf-8", errors="replace") as pm:
                            seen = set()
                            for line in pm:
                                if any(ext in line for ext in (".so", ".gguf", ".safetensors")):
                                    path_part = line.strip().split()[-1]
                                    if path_part not in seen:
                                        seen.add(path_part)
                                        mf.write(path_part + "\n")
                    except Exception:
                        pass
            if args.sm70_probe:
                sm70_accel[port] = try_get_json(f"http://127.0.0.1:{port}/v1/sm70/acceleration")
            io_pre[port] = read_proc_io_tree(p.pid)
            print(f"[{args.stage}] Server port {port} ready in {ready_s}s", flush=True)

        disk_pre = read_partition_diskstats("nvme0n1p3")

        with concurrent.futures.ThreadPoolExecutor(max_workers=len(procs)) as ex:
            futs = {}
            for port, _, _ in procs:
                out_json = os.path.join(args.out_dir, f"{args.stage}-eval-{port}.json")
                futs[port] = ex.submit(
                    run_eval_worker,
                    port,
                    args.model_name,
                    out_json,
                    args.warm_runs,
                    args.cache_hit_runs,
                    args.suite,
                    args.temperature,
                    args.top_p,
                    args.thinking_check,
                    args.extra_body,
                )
            for port, fut in futs.items():
                eval_reports[port] = fut.result()

        disk_post = read_partition_diskstats("nvme0n1p3")
        for port, _, p in procs:
            io_post[port] = read_proc_io_tree(p.pid)
            proc_mem_post_eval[port] = probe_proc_mem(p.pid)
    finally:
        for _, _, p in procs:
            terminate_proc(p)
        for lh in log_handles:
            lh.close()

    aer_res = subprocess.run(
        [COLLECT_SH, "--out-dir", post_dir, "--baseline-dir", pre_dir],
        check=True,
        capture_output=True,
        text=True,
    )
    aer_out_path = os.path.join(args.out_dir, f"{args.stage}-aer-check.txt")
    with open(aer_out_path, "w", encoding="utf-8") as f:
        f.write(aer_res.stdout)

    root_free_post_gib = round(shutil.disk_usage("/").free / (1024 ** 3), 2)
    cache_post_mib = dir_size_mib(ONE_CAT_CACHE)

    io_deltas = {}
    for port in io_pre:
        if port in io_post:
            t0 = io_pre[port]["totals"]
            t1 = io_post[port]["totals"]
            io_deltas[str(port)] = {
                k: t1[k] - t0[k] for k in t0
            }

    disk_delta = {}
    if "sectors_read" in disk_pre and "sectors_read" in disk_post:
        disk_delta = {
            "device": "nvme0n1p3",
            "note": "Supporting OS partition counter only; includes background activity and excludes page-cache hits",
            "reads_completed_delta": disk_post["reads_completed"] - disk_pre["reads_completed"],
            "read_mib_delta": round(disk_post["read_mib"] - disk_pre["read_mib"], 3),
        }

    log_telemetry = {str(port): parse_server_log_telemetry(lp) for port, lp, _ in procs}

    summary = {
        "stage": args.stage,
        "startup_times_s": startup_times,
        "proc_mem_loaded": proc_mem_loaded,
        "proc_mem_post_eval": proc_mem_post_eval,
        "proc_io_eval_deltas": io_deltas,
        "partition_diskstats_eval_delta": disk_delta,
        "disk_root_free_pre_gib": root_free_pre_gib,
        "disk_root_free_post_gib": root_free_post_gib,
        "one_cat_cache_pre_mib": cache_pre_mib,
        "one_cat_cache_post_mib": cache_post_mib,
        "one_cat_cache_delta_mib": round(cache_post_mib - cache_pre_mib, 2),
        "log_telemetry": log_telemetry,
        "sm70_acceleration": sm70_accel,
        "eval_summaries": {str(port): rep["summary"] for port, rep in eval_reports.items()},
        "all_correctness_passed": all(rep["all_correctness_passed"] for rep in eval_reports.values()),
        "aer_zero_deltas": ("Uncorrectable (nonfatal/fatal) deltas : NONE (0)" in aer_res.stdout and
                            "Correctable deltas                    : NONE (0)" in aer_res.stdout),
    }
    sum_path = os.path.join(args.out_dir, f"{args.stage}-summary.json")
    with open(sum_path, "w", encoding="utf-8") as f:
        json.dump(summary, f, indent=2)
    print(f"=== {args.stage} SUMMARY ===", flush=True)
    print(json.dumps(summary, indent=2), flush=True)

    if root_free_post_gib < args.min_root_free_gib:
        print(f"ERROR: Root / free space {root_free_post_gib} GiB dropped below {args.min_root_free_gib} GiB", file=sys.stderr)
        return 1
    if not summary["all_correctness_passed"]:
        print(f"ERROR: Correctness failure in {args.stage}", file=sys.stderr)
        return 1
    if not summary["aer_zero_deltas"]:
        print(f"ERROR: Non-zero AER delta detected in {args.stage}!", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
