#!/usr/bin/env python3
"""Bounded-batching Dual-V100 model switcher and OpenAI/llama.cpp proxy.

Scheduling policy:
- FIFO selection of the next model residency, with bounded same-model cohort
  batching and bounded hot-model overtaking.
- Model residency states: unloaded / loading / ready / stopping / failed.
- Per-request states: queued / admitted / executing / completed / cancelled / failed.
- Execution concurrency per loaded residency obeys ModelSpec.max_concurrency
  independently of cohort size (conservative default = 1).
- Single shared contention latch + overtake budget across fast-path, cohort,
  and hot-grace paths: overtaking stops once either the fixed contention deadline
  expires or the admission-count budget reaches zero; already-committed
  conflicting-model loads are never reversed.
"""

from __future__ import annotations

import argparse
import asyncio
import fcntl
import hmac
import json
import logging
import os
import re
import signal
import subprocess
import sys
import time
import uuid
from collections import deque
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any

from prefix_cache_telemetry import PrefixCacheTelemetry, SSEUsageTap
from urllib.parse import urlparse

import aiohttp
from aiohttp import web

RESOLVE_GPUS_SCRIPT = f"{Path.home()}/v100-llm/bin/resolve_v100_gpus.py"
LOG_DIR = Path(f"{Path.home()}/v100-llm/webui/logs")
DEFAULT_HOST = "127.0.0.1"
DEFAULT_PORT = 8100
DEFAULT_MAX_QUEUE_DEPTH = 32
DEFAULT_MAX_CLIENT_QUEUE = 24
DEFAULT_MAX_SSE_CLIENTS = 8
DEFAULT_QUEUE_WAIT_TIMEOUT = 600.0
DEFAULT_FAILURE_COOLDOWN = 10.0
DEFAULT_COHORT_BATCH_LIMIT = 8
DEFAULT_OVERTAKE_MAX_REQUESTS = 4
DEFAULT_OVERTAKE_GRACE_SECONDS = 3.0
DEFAULT_RESERVATION_TTL_SECONDS = 180.0
DEFAULT_MAX_CONCURRENCY = 1
GPU_B_SIM_LOCK_FILE = os.environ.get(
    "V100_GPU_B_LOCK_FILE",
    f"{os.environ.get('XDG_RUNTIME_DIR', '/run/user/1000')}/v100-gpu-b-sim.lock",
)


def _spec_uses_gpu_b(spec: "ModelSpec") -> bool:
    # Explicit config field wins; the command-string sniff below is a legacy
    # fallback for entries that don't declare it (it misses flags buried inside
    # launch scripts, e.g. "--tp 2" passed by the script rather than the command).
    explicit = getattr(spec, "requires_gpu_b", None)
    if explicit is not None:
        return bool(explicit)
    cmd = list(getattr(spec, "command", []) or [])
    for i, tok in enumerate(cmd):
        if tok == "--gpus" and i + 1 < len(cmd):
            if "B" in str(cmd[i + 1]).upper():
                return True
        if tok == "--tp" and i + 1 < len(cmd):
            try:
                if int(cmd[i + 1]) >= 2:
                    return True
            except ValueError:
                pass
    return False


def _is_gpu_b_reserved(lock_path: str | None = None) -> bool:
    path = lock_path or os.environ.get("V100_GPU_B_LOCK_FILE", GPU_B_SIM_LOCK_FILE)
    if not os.path.exists(path):
        return False
    fd: int | None = None
    try:
        fd = os.open(path, os.O_RDONLY)
        fcntl.flock(fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
        fcntl.flock(fd, fcntl.LOCK_UN)
        return False
    except BlockingIOError:
        return True
    except OSError:
        return False
    finally:
        if fd is not None:
            try:
                os.close(fd)
            except OSError:
                pass

_SAFE_ID_RE = re.compile(r"[^A-Za-z0-9_.:-]")

logging.basicConfig(
    level=logging.INFO,
    format="%(asctime)s [switcher] %(levelname)s %(message)s",
    datefmt="%Y-%m-%d %H:%M:%S",
)
log = logging.getLogger("model_switcher")


class QueueFullError(Exception):
    """Raised when scheduler queue depth or per-client limit is exceeded."""


class BackendBusyError(Exception):
    """Raised when an unload is requested while work is queued, loading, or active."""


class StartupCooldownError(Exception):
    """Raised when a model failed repeatedly and is within cooldown."""


class StartupAbortedError(Exception):
    """Raised when a backend startup is aborted after all waiters disconnect."""


class ReservationError(Exception):
    """Raised when a single-use execution reservation cannot be consumed."""


class ReservationExpiredError(ReservationError):
    """Raised when a reservation expires before execution starts."""


class BackendFailedError(RuntimeError):
    """Raised when a residency fails before a queued/admitted request executes."""


@dataclass(frozen=True)
class ModelSpec:
    model_id: str
    description: str
    owned_by: str
    backend_type: str
    port: int
    cwd: str
    health_url: str
    startup_timeout_seconds: int
    eta_seconds: int
    vram_mode: str
    command: list[str]
    max_concurrency: int = DEFAULT_MAX_CONCURRENCY
    meta: dict[str, Any] = field(default_factory=dict)
    # Explicit catalog metadata (optional; additive — omitting preserves old behaviour).
    short_name: str = ""
    # None => fall back to the legacy command-string heuristic in _spec_uses_gpu_b.
    requires_gpu_b: bool | None = None


@dataclass(frozen=True)
class RequestContext:
    request_id: str
    client_key: str
    task_type: str = "unspecified"
    chat_id: str = ""
    message_id: str = ""
    parent_message_id: str = ""


@dataclass
class ExecutionReservation:
    token: str
    ticket_id: str
    request_id: str
    model_id: str
    epoch_id: str
    residency_generation: int
    client_key: str
    task_type: str
    chat_id: str
    message_id: str
    parent_message_id: str
    admission_mode: str
    enqueued_ts: float
    admitted_ts: float
    expires_at: float
    request_state: str = "admitted"  # admitted | executing | completed | cancelled | failed
    exec_start_ts: float | None = None
    completed_ts: float | None = None
    consumed: bool = False
    cancelled: bool = False


@dataclass
class QueueTicket:
    ticket_id: str
    request_id: str
    kind: str  # "infer" | "load" | "unload" | "idle_unload"
    model_id: str | None
    client_key: str
    enqueued_ts: float
    future: asyncio.Future[Any]
    task_type: str = "unspecified"
    chat_id: str = ""
    message_id: str = ""
    parent_message_id: str = ""
    request_state: str = "queued"
    admission_mode: str = ""
    admitted_ts: float | None = None
    reservation_token: str | None = None
    cancelled: bool = False


def sanitize_header_id(value: str | None, default: str = "") -> str:
    if not value:
        return default
    cleaned = _SAFE_ID_RE.sub("", value.strip())
    return cleaned[:64] if cleaned else default


def load_catalog(config_path: Path, api_host: str) -> tuple[dict[str, ModelSpec], int, int, str]:
    raw = json.loads(config_path.read_text(encoding="utf-8"))
    ttl_seconds = int(raw.get("ttl_seconds", 0))
    shutdown_timeout = int(raw.get("shutdown_timeout_seconds", 15))
    gpu_select = str(raw.get("gpu_select", "AB"))
    specs: dict[str, ModelSpec] = {}
    for model_id, cfg in raw.get("models", {}).items():
        try:
            cmd = [str(part).replace("{api_host}", api_host) for part in cfg["command"]]
            port = int(cfg["port"])
            health_url = str(cfg["health_url"])
        except KeyError as exc:
            raise ValueError(f"Model '{model_id}': missing required field {exc}") from exc
        startup_timeout = int(cfg.get("startup_timeout_seconds", 300))
        max_concurrency = max(1, int(cfg.get("max_concurrency", DEFAULT_MAX_CONCURRENCY)))
        requires_gpu_b = cfg.get("requires_gpu_b")
        specs[model_id] = ModelSpec(
            model_id=model_id,
            description=str(cfg.get("description", model_id)),
            owned_by=str(cfg.get("owned_by", "v100-local")),
            backend_type=str(cfg.get("backend_type", "llamacpp")),
            port=port,
            cwd=str(cfg.get("cwd", f"{Path.home()}/v100-llm")),
            health_url=health_url,
            startup_timeout_seconds=startup_timeout,
            eta_seconds=int(cfg.get("eta_seconds", max(10, startup_timeout // 3))),
            vram_mode=str(cfg.get("vram_mode", "exclusive_ab")),
            command=cmd,
            max_concurrency=max_concurrency,
            meta=dict(cfg.get("meta", {})),
            short_name=str(cfg.get("short_name", "")),
            requires_gpu_b=None if requires_gpu_b is None else bool(requires_gpu_b),
        )
    return specs, ttl_seconds, shutdown_timeout, gpu_select


def collect_descendant_pids(root_pid: int) -> set[int]:
    """Snapshot all descendant PIDs of root_pid from /proc before signaling."""
    children_map: dict[int, list[int]] = {}
    try:
        entries = os.listdir("/proc")
    except OSError:
        return {root_pid}
    for entry in entries:
        if not entry.isdigit():
            continue
        pid = int(entry)
        try:
            stat = Path(f"/proc/{pid}/stat").read_text(encoding="utf-8", errors="ignore")
            rparen = stat.rfind(")")
            if rparen == -1:
                continue
            fields = stat[rparen + 2 :].split()
            ppid = int(fields[1])
            children_map.setdefault(ppid, []).append(pid)
        except OSError:
            continue

    found: set[int] = set()
    stack = [root_pid]
    while stack:
        cur = stack.pop()
        if cur in found:
            continue
        found.add(cur)
        stack.extend(children_map.get(cur, []))
    return found


def query_gpu_compute_pids() -> list[int]:
    """Return active CUDA compute PIDs reported by nvidia-smi."""
    try:
        out = subprocess.check_output(
            ["nvidia-smi", "--query-compute-apps=pid", "--format=csv,noheader,nounits"],
            text=True,
            stderr=subprocess.DEVNULL,
            timeout=5,
        )
    except (subprocess.SubprocessError, FileNotFoundError):
        return []
    return [int(line.strip()) for line in out.splitlines() if line.strip().isdigit()]


def pid_alive(pid: int) -> bool:
    try:
        os.kill(pid, 0)
        return True
    except OSError:
        return False


def tail_file(path: Path, max_lines: int = 30) -> str:
    if not path.exists():
        return "<no log file>"
    lines = path.read_text(encoding="utf-8", errors="replace").splitlines()
    return "\n".join(lines[-max_lines:])


class SwitcherManager:
    """Single-scheduler manager with FIFO residency, bounded cohorting, and bounded overtake grace."""

    def __init__(
        self,
        specs: dict[str, ModelSpec],
        ttl_seconds: int = 0,
        shutdown_timeout: int = 15,
        gpu_select: str = "AB",
        *,
        skip_gpu_preflight: bool = False,
        max_queue_depth: int = DEFAULT_MAX_QUEUE_DEPTH,
        max_client_queue: int = DEFAULT_MAX_CLIENT_QUEUE,
        queue_wait_timeout: float = DEFAULT_QUEUE_WAIT_TIMEOUT,
        failure_cooldown_seconds: float = DEFAULT_FAILURE_COOLDOWN,
        ttl_check_interval: float = 10.0,
        cohort_batch_limit: int = DEFAULT_COHORT_BATCH_LIMIT,
        overtake_max_requests: int = DEFAULT_OVERTAKE_MAX_REQUESTS,
        overtake_grace_seconds: float = DEFAULT_OVERTAKE_GRACE_SECONDS,
        reservation_ttl_seconds: float = DEFAULT_RESERVATION_TTL_SECONDS,
        default_max_concurrency: int | None = None,
        log_dir: Path = LOG_DIR,
    ) -> None:
        self.specs = specs
        self.ttl_seconds = ttl_seconds
        self.shutdown_timeout = shutdown_timeout
        self.gpu_select = gpu_select
        self.skip_gpu_preflight = skip_gpu_preflight
        self._workload_lock_fd: int | None = None
        self._workload_lock_path = "/run/v100-workload.lock"
        self.max_queue_depth = max_queue_depth
        self.max_client_queue = max_client_queue
        self.queue_wait_timeout = queue_wait_timeout
        self.failure_cooldown_seconds = failure_cooldown_seconds
        self.ttl_check_interval = ttl_check_interval
        self.cohort_batch_limit = max(1, int(cohort_batch_limit))
        self.overtake_max_requests = max(0, int(overtake_max_requests))
        self.overtake_grace_seconds = max(0.0, float(overtake_grace_seconds))
        self.reservation_ttl_seconds = max(1.0, float(reservation_ttl_seconds))
        self.default_max_concurrency = (
            max(1, int(default_max_concurrency)) if default_max_concurrency is not None else None
        )
        self.log_dir = log_dir

        self.epoch_id = str(uuid.uuid4())[:8]
        self.created_ts = int(time.time())

        self.state_cond = asyncio.Condition()
        self.queue: deque[QueueTicket] = deque()

        # Residency state: unloaded | loading | ready | stopping | failed
        self.state: str = "unloaded"
        self.active_model: str | None = None
        self.target_model: str | None = None
        self.proc: asyncio.subprocess.Process | None = None
        self.pgid: int | None = None
        self.log_handle: Any = None
        self.log_path: Path | None = None
        self.state_started_ts: float = time.monotonic()
        self.last_used_ts: float = time.monotonic()
        self.client_session: aiohttp.ClientSession | None = None

        # Residency & transition metrics
        self.residency_generation: int = 0
        self.last_loaded_model: str | None = None
        self.initial_cold_loads: int = 0
        self.model_transitions: int = 0
        self.backend_starts: int = 0

        # Reservation and execution-slot accounting (separate from residency state)
        self.reservations: dict[str, ExecutionReservation] = {}
        self.exec_waiters: deque[str] = deque()
        self.executing_tokens: set[str] = set()
        self.active_requests: int = 0
        self.recent_traces: deque[dict[str, Any]] = deque(maxlen=60)

        # Single shared contention latch + overtake budget per residency
        self._contention_latched: bool = False
        self._contention_latched_ts: float = 0.0
        self._contention_deadline: float = 0.0
        self._overtake_remaining: int = 0
        self._overtake_closed: bool = False

        self._consecutive_failures: dict[str, int] = {}
        self._failure_cooldowns: dict[str, tuple[float, str]] = {}
        self._sse_subscribers: set[asyncio.Queue[dict[str, Any]]] = set()
        self._worker_task: asyncio.Task[None] | None = None
        self._ttl_task: asyncio.Task[None] | None = None
        self._closing: bool = False

        # Pin active model (default True): prevent automatic inference-triggered swaps;
        # require explicit manual switch (/models/load) or unload (/models/unload).
        self.pin_state_file: Path = Path(
            os.environ.get("V100_SWITCHER_PIN_FILE", f"{Path.home()}/v100-llm/webui/data/.switcher_pin_active")
        )
        self.pin_active_model: bool = self._load_pin_state()
        self.pin_reroute_count: int = 0
        self.last_rerouted_from: str | None = None
        self.last_rerouted_to: str | None = None

    def _load_pin_state(self) -> bool:
        try:
            if self.pin_state_file.exists():
                data = json.loads(self.pin_state_file.read_text(encoding="utf-8"))
                if isinstance(data, dict) and "pin_active_model" in data:
                    return bool(data["pin_active_model"])
        except Exception as exc:
            log.warning("Failed reading pin state file %s: %s", self.pin_state_file, exc)
        return True

    def set_pin_active_model(self, pinned: bool) -> bool:
        self.pin_active_model = bool(pinned)
        try:
            self.pin_state_file.parent.mkdir(parents=True, exist_ok=True)
            self.pin_state_file.write_text(
                json.dumps({"pin_active_model": self.pin_active_model}) + "\n",
                encoding="utf-8",
            )
        except Exception as exc:
            log.warning("Failed persisting pin state file %s: %s", self.pin_state_file, exc)
        log.info("Pin active model set to %s", self.pin_active_model)
        return self.pin_active_model

    def pinned_resident_model(self) -> str | None:
        if not self.pin_active_model:
            return None
        if self.state == "loading" and self.target_model and self.target_model in self.specs:
            return self.target_model
        if self.active_model and self._backend_alive() and self.active_model in self.specs:
            return self.active_model
        return None

    def _effective_max_concurrency(self, spec: ModelSpec) -> int:
        if self.default_max_concurrency is not None:
            return self.default_max_concurrency
        return max(1, spec.max_concurrency)

    async def startup(self) -> None:
        self.log_dir.mkdir(parents=True, exist_ok=True)
        timeout = aiohttp.ClientTimeout(total=None, connect=10, sock_read=None)
        self.client_session = aiohttp.ClientSession(timeout=timeout)
        self._worker_task = asyncio.create_task(self._scheduler_loop())
        if self.ttl_seconds > 0:
            self._ttl_task = asyncio.create_task(self._ttl_reaper_loop())

    async def shutdown(self) -> None:
        self._closing = True
        async with self.state_cond:
            while self.queue:
                ticket = self.queue.popleft()
                ticket.cancelled = True
                ticket.request_state = "cancelled"
                if not ticket.future.done():
                    ticket.future.set_exception(RuntimeError("Model switcher is shutting down"))
            for token, res in list(self.reservations.items()):
                res.cancelled = True
                if res.request_state in ("admitted", "executing"):
                    res.request_state = "cancelled"
                    res.completed_ts = time.monotonic()
                    self._record_trace_locked(res)
                self.reservations.pop(token, None)
            self.exec_waiters.clear()
            self.executing_tokens.clear()
            self.active_requests = 0
            self.state_cond.notify_all()

        for task in (self._ttl_task, self._worker_task):
            if task is not None:
                task.cancel()
                try:
                    await task
                except asyncio.CancelledError:
                    pass

        await self._stop_backend(max_wait=max(5.0, float(self.shutdown_timeout)))
        if self.client_session is not None and not self.client_session.closed:
            await self.client_session.close()

    def register_sse_client(self, max_clients: int = DEFAULT_MAX_SSE_CLIENTS) -> asyncio.Queue[dict[str, Any]] | None:
        if len(self._sse_subscribers) >= max_clients:
            return None
        q: asyncio.Queue[dict[str, Any]] = asyncio.Queue(maxsize=32)
        self._sse_subscribers.add(q)
        return q

    def unregister_sse_client(self, q: asyncio.Queue[dict[str, Any]]) -> None:
        self._sse_subscribers.discard(q)

    def _emit_sse_event(self, event_name: str, model_id: str | None, status_value: str) -> None:
        payload = {
            "event": event_name,
            "model": model_id,
            "status": status_value,
            "epoch_id": self.epoch_id,
            "residency_generation": self.residency_generation,
            "timestamp": int(time.time()),
        }
        for q in list(self._sse_subscribers):
            if q.full():
                try:
                    q.get_nowait()
                except asyncio.QueueEmpty:
                    pass
            try:
                q.put_nowait(payload)
            except asyncio.QueueFull:
                pass

    def _backend_alive(self) -> bool:
        return self.proc is not None and self.proc.returncode is None

    def model_status_value(self, model_id: str) -> str:
        if self.state == "loading" and self.target_model == model_id:
            return "loading"
        if self.state == "ready" and self.active_model == model_id and self._backend_alive():
            return "loaded"
        return "unloaded"

    def catalog_entry(self, model_id: str, spec: ModelSpec) -> dict[str, Any]:
        status_value = self.model_status_value(model_id)
        return {
            "id": model_id,
            "object": "model",
            "created": self.created_ts,
            "owned_by": spec.owned_by,
            "status": {"value": status_value},
            "meta": {
                **spec.meta,
                "description": spec.description,
                "backend_type": spec.backend_type,
                "eta_seconds": spec.eta_seconds,
                "vram_mode": spec.vram_mode,
                "max_concurrency": self._effective_max_concurrency(spec),
                "loaded": status_value == "loaded",
                # Additive fields so clients (tray widget) can source names and
                # GPU_B gating from the live catalog instead of re-reading the file.
                "short_name": spec.short_name,
                "requires_gpu_b": _spec_uses_gpu_b(spec),
            },
        }

    def snapshot_status(self) -> dict[str, Any]:
        """Redacted status snapshot safe for authenticated loopback/WebUI inspection."""
        now = time.monotonic()
        elapsed = round(max(0.0, now - self.state_started_ts), 1) if self.state != "unloaded" else 0.0
        target = self.target_model or self.active_model
        eta = self.specs[target].eta_seconds if target and target in self.specs else None
        return {
            "status": "ok",
            "epoch_id": self.epoch_id,
            "state": self.state,
            "residency_generation": self.residency_generation,
            "active_model": self.active_model if self._backend_alive() else None,
            "target_model": self.target_model,
            "elapsed_seconds": elapsed,
            "eta_seconds": eta,
            "active_requests": self.active_requests,
            "admitted_reservations": len(self.reservations),
            "waiting_execution_slots": len(self.exec_waiters),
            "queue_depth": sum(1 for t in self.queue if not t.cancelled),
            "initial_cold_loads": self.initial_cold_loads,
            "model_transitions": self.model_transitions,
            "backend_starts": self.backend_starts,
            "contention_latched": self._contention_latched,
            "overtake_remaining": self._overtake_remaining,
            "overtake_closed": self._overtake_closed,
            "ttl_seconds": self.ttl_seconds,
            "pin_active_model": self.pin_active_model,
            "pin_reroute_count": self.pin_reroute_count,
            "last_rerouted_from": self.last_rerouted_from,
            "last_rerouted_to": self.last_rerouted_to,
            "models": list(self.specs.keys()),
            "recent_traces": list(self.recent_traces)[-20:],
        }

    def _record_trace_locked(self, res: ExecutionReservation, reason: str = "") -> None:
        self.recent_traces.append(
            {
                "request_id": res.request_id,
                "model_id": res.model_id,
                "task_type": res.task_type,
                "chat_id": res.chat_id,
                "message_id": res.message_id,
                "parent_message_id": res.parent_message_id,
                "admission_mode": res.admission_mode,
                "residency_generation": res.residency_generation,
                "request_state": res.request_state,
                "wait_ms": int(max(0.0, res.admitted_ts - res.enqueued_ts) * 1000),
                "exec_wait_ms": (
                    int(max(0.0, res.exec_start_ts - res.admitted_ts) * 1000)
                    if res.exec_start_ts is not None
                    else None
                ),
                "exec_ms": (
                    int(max(0.0, (res.completed_ts or time.monotonic()) - res.exec_start_ts) * 1000)
                    if res.exec_start_ts is not None
                    else None
                ),
                "reason": reason,
            }
        )

    def _clear_contention_latch_locked(self) -> None:
        self._contention_latched = False
        self._contention_latched_ts = 0.0
        self._contention_deadline = 0.0
        self._overtake_remaining = 0
        self._overtake_closed = False

    def _conflicting_tickets_locked(self, model_id: str | None) -> list[QueueTicket]:
        return [
            t
            for t in self.queue
            if not t.cancelled
            and (t.kind in ("unload", "idle_unload") or (t.kind in ("infer", "load") and t.model_id != model_id))
        ]

    def _maybe_latch_contention_locked(self, resident_model_id: str, now: float) -> None:
        if self._contention_latched:
            return
        if not self._conflicting_tickets_locked(resident_model_id):
            return
        self._contention_latched = True
        self._contention_latched_ts = now
        self._contention_deadline = now + self.overtake_grace_seconds
        self._overtake_remaining = self.overtake_max_requests
        self._overtake_closed = self.overtake_max_requests <= 0 or self.overtake_grace_seconds <= 0.0

    def _sync_contention_on_queue_change_locked(self, now: float) -> None:
        resident = (
            self.active_model
            if self.state == "ready"
            else (self.target_model if self.state == "loading" else None)
        )
        if not resident:
            return
        if self._conflicting_tickets_locked(resident):
            self._maybe_latch_contention_locked(resident, now)
        elif self.state == "ready":
            # Conflicting demand disappeared completely before residency yielded.
            self._clear_contention_latch_locked()

    def _can_consume_overtake_locked(self, model_id: str, now: float) -> tuple[bool, str]:
        """Single shared gate across fast-path, cohort, and grace admission."""
        if not self._conflicting_tickets_locked(model_id):
            return True, "uncontended_hot"
        self._maybe_latch_contention_locked(model_id, now)
        if (
            self._overtake_closed
            or self._overtake_remaining <= 0
            or now >= self._contention_deadline
        ):
            self._overtake_closed = True
            return False, "denied"
        self._overtake_remaining -= 1
        if self._overtake_remaining <= 0:
            self._overtake_closed = True
        return True, "grace"

    def _has_earlier_conflicting_ticket_locked(self, ticket: QueueTicket) -> bool:
        for t in self.queue:
            if t is ticket:
                return False
            if t.cancelled:
                continue
            if t.kind in ("unload", "idle_unload") or t.model_id != ticket.model_id:
                return True
        return False

    def describe_ticket_wait(self, ticket: QueueTicket) -> str:
        """Render an accurate status string separating load, execution slot, and queue wait."""
        now = time.monotonic()
        target_id = ticket.model_id or self.target_model or ""
        spec = self.specs.get(target_id)
        eta_hint = f"~{spec.eta_seconds}s est" if spec else "starting"

        if ticket.request_state == "admitted" and self.state == "ready" and self.active_model == target_id:
            return f"Model {target_id} loaded; waiting for an execution slot..."

        active_queue = [t for t in self.queue if not t.cancelled]
        earlier_conflict = self._has_earlier_conflicting_ticket_locked(ticket)

        if self.state == "loading" and self.target_model == target_id and not earlier_conflict:
            elapsed = int(now - self.state_started_ts)
            return f"Waiting for the shared model load ({target_id}, {elapsed}s elapsed / {eta_hint})..."

        if self.state == "ready" and self.active_model == target_id and not earlier_conflict:
            return f"Model {target_id} loaded; waiting for an execution slot..."

        try:
            pos = active_queue.index(ticket) + 1
        except ValueError:
            pos = 0

        if self.state == "stopping" and not earlier_conflict:
            elapsed = int(now - self.state_started_ts)
            prev = self.active_model or "previous model"
            return f"Unloading {prev} from V100 VRAM ({elapsed}s) before loading {target_id}..."

        conflicting = next(
            (t.model_id for t in active_queue if t is not ticket and t.model_id and t.model_id != target_id),
            None,
        )
        holder = conflicting or (
            self.active_model if self.active_model and self.active_model != target_id else self.target_model
        ) or "active residency"
        waited = int(now - ticket.enqueued_ts)
        return f"Queued (#{max(1, pos)}) behind {holder} ({waited}s waited) — waiting to load {target_id}..."

    def describe_reservation_wait(self, token: str) -> str:
        res = self.reservations.get(token)
        if res is None:
            return "Preparing execution..."
        try:
            slot_pos = list(self.exec_waiters).index(token) + 1
        except ValueError:
            slot_pos = 1
        return f"Model {res.model_id} loaded; waiting for an execution slot (slot #{slot_pos})..."

    async def _run_gpu_preflight(self) -> None:
        if self.skip_gpu_preflight:
            return
        proc = await asyncio.create_subprocess_exec(
            RESOLVE_GPUS_SCRIPT,
            "--select",
            self.gpu_select,
            "--check-only",
            stdout=asyncio.subprocess.PIPE,
            stderr=asyncio.subprocess.PIPE,
        )
        stdout, stderr = await proc.communicate()
        if proc.returncode != 0:
            detail = stderr.decode(errors="replace").strip() or stdout.decode(errors="replace").strip()
            log.error("V100 GPU preflight failed (rc=%d): %s", proc.returncode, detail)
            raise RuntimeError("V100 GPU preflight check failed; see switcher log")

    async def _wait_for_residency_drain(self, max_wait: float) -> None:
        deadline = time.monotonic() + max_wait
        async with self.state_cond:
            while self.reservations or self.executing_tokens or self.active_requests > 0:
                remaining = deadline - time.monotonic()
                if remaining <= 0:
                    raise TimeoutError(
                        f"Timed out waiting for {len(self.reservations)} reservation(s) / "
                        f"{self.active_requests} execution(s) to drain"
                    )
                try:
                    await asyncio.wait_for(self.state_cond.wait(), timeout=min(0.5, remaining))
                except asyncio.TimeoutError:
                    pass

    async def _stop_backend(self, max_wait: float = 180.0, *, final_state: str = "unloaded") -> str | None:
        if self.proc is None:
            async with self.state_cond:
                prev = self.active_model
                self.active_model = None
                self.target_model = None
                self.pgid = None
                self.state = final_state
                self.state_started_ts = time.monotonic()
                self._clear_contention_latch_locked()
                self.state_cond.notify_all()
            return prev

        model_name = self.active_model or self.target_model or "<unknown>"
        async with self.state_cond:
            self.state = "stopping"
            self._overtake_closed = True
            self.state_started_ts = time.monotonic()
            self.state_cond.notify_all()
        self._emit_sse_event("model_unloading", model_name, "unloaded")

        await self._wait_for_residency_drain(max_wait=max_wait)

        root_pid = self.proc.pid
        pgid = self.pgid
        tracked_pids = collect_descendant_pids(root_pid)
        log.info(
            "Stopping backend [%s] (pid=%d, pgid=%s, descendants=%d, gen=%d)",
            model_name,
            root_pid,
            pgid,
            len(tracked_pids),
            self.residency_generation,
        )

        def send_tree_signal(sig: int) -> None:
            if pgid is not None:
                try:
                    os.killpg(pgid, sig)
                except OSError:
                    pass
            for pid in tracked_pids:
                try:
                    os.kill(pid, sig)
                except OSError:
                    pass

        if self.proc.returncode is None:
            send_tree_signal(signal.SIGTERM)
            deadline = time.monotonic() + self.shutdown_timeout
            while time.monotonic() < deadline:
                if self.proc.returncode is None:
                    try:
                        await asyncio.wait_for(self.proc.wait(), timeout=0.3)
                    except asyncio.TimeoutError:
                        pass
                survivors = [p for p in tracked_pids if pid_alive(p)]
                gpu_survivors = [p for p in query_gpu_compute_pids() if p in tracked_pids]
                if self.proc.returncode is not None and not survivors and not gpu_survivors:
                    break
                await asyncio.sleep(0.2)

        if self.proc.returncode is None or any(pid_alive(p) for p in tracked_pids):
            log.warning("Force killing stubborn backend [%s] process tree %s", model_name, sorted(tracked_pids))
            send_tree_signal(signal.SIGKILL)
            try:
                await asyncio.wait_for(self.proc.wait(), timeout=5.0)
            except asyncio.TimeoutError:
                pass

        if not self.skip_gpu_preflight:
            vram_deadline = time.monotonic() + 15.0
            while time.monotonic() < vram_deadline:
                gpu_pids = query_gpu_compute_pids()
                if not any(p in tracked_pids for p in gpu_pids):
                    break
                await asyncio.sleep(0.25)

        if self.log_handle is not None:
            try:
                self.log_handle.close()
            except OSError:
                pass
            self.log_handle = None

        async with self.state_cond:
            self.proc = None
            self.pgid = None
            self.active_model = None
            self.target_model = None
            self.state = final_state
            self.state_started_ts = time.monotonic()
            self._clear_contention_latch_locked()
            self.state_cond.notify_all()

        self._release_workload_lock()
        self._emit_sse_event("model_unloaded", model_name, "unloaded")
        log.info("Backend [%s] stopped cleanly.", model_name)
        return model_name

    def _acquire_workload_lock(self) -> None:
        if self.skip_gpu_preflight or self._workload_lock_fd is not None:
            return
        try:
            fd = os.open(self._workload_lock_path, os.O_CREAT | os.O_RDWR, 0o666)
        except OSError as exc:
            log.warning("Could not open %s (proceeding without shared lock): %s", self._workload_lock_path, exc)
            return
        try:
            fcntl.flock(fd, fcntl.LOCK_SH | fcntl.LOCK_NB)
        except BlockingIOError:
            os.close(fd)
            raise RuntimeError(
                f"Cannot load model: V100 eject/maintenance holds exclusive lock {self._workload_lock_path}"
            )
        except OSError:
            os.close(fd)
            raise
        self._workload_lock_fd = fd

    def _release_workload_lock(self) -> None:
        fd = self._workload_lock_fd
        if fd is None:
            return
        self._workload_lock_fd = None
        try:
            fcntl.flock(fd, fcntl.LOCK_UN)
        except OSError:
            pass
        try:
            os.close(fd)
        except OSError:
            pass

    def _has_active_waiter_for(self, model_id: str) -> bool:
        return any(
            (not t.cancelled) and t.kind in ("infer", "load") and t.model_id == model_id
            for t in self.queue
        )

    async def _start_backend(self, spec: ModelSpec, initiator: QueueTicket | None = None) -> None:
        cooldown = self._failure_cooldowns.get(spec.model_id)
        if cooldown is not None:
            until_ts, reason = cooldown
            rem = until_ts - time.monotonic()
            if rem > 0:
                raise StartupCooldownError(
                    f"Backend {spec.model_id} recently failed to start; retry in {int(rem) + 1}s ({reason})"
                )
            self._failure_cooldowns.pop(spec.model_id, None)

        self._acquire_workload_lock()
        try:
            await self._run_gpu_preflight()

            if not self.skip_gpu_preflight:
                existing_gpu_pids = query_gpu_compute_pids()
                if existing_gpu_pids:
                    log.error(
                        "External GPU compute PIDs still hold V100 VRAM before loading %s: %s",
                        spec.model_id,
                        existing_gpu_pids,
                    )
                    raise RuntimeError(f"Cannot load {spec.model_id}: GPU memory is still held by another process")
        except Exception:
            self._release_workload_lock()
            raise

        safe_name = spec.model_id.replace("/", "_")
        log_path = self.log_dir / f"switcher-{safe_name}-{spec.port}.log"
        log_handle = open(log_path, "w", encoding="utf-8")

        async with self.state_cond:
            prev_loaded = self.last_loaded_model
            is_cold = prev_loaded is None
            is_transition = prev_loaded is not None and prev_loaded != spec.model_id
            self.residency_generation += 1
            self.backend_starts += 1
            if is_cold:
                self.initial_cold_loads += 1
            elif is_transition:
                self.model_transitions += 1
            self.last_loaded_model = spec.model_id

            self.state = "loading"
            self.target_model = spec.model_id
            self.active_model = None
            self.state_started_ts = time.monotonic()
            self.log_path = log_path
            self.log_handle = log_handle
            self._clear_contention_latch_locked()
            self._sync_contention_on_queue_change_locked(time.monotonic())
            self.state_cond.notify_all()
        self._emit_sse_event("model_loading", spec.model_id, "loading")

        log.info(
            "Starting backend [%s] on port %d (gen=%d, cold=%s, transition=%s, log=%s)",
            spec.model_id,
            spec.port,
            self.residency_generation,
            is_cold,
            is_transition,
            log_path,
        )
        try:
            proc = await asyncio.create_subprocess_exec(
                *spec.command,
                cwd=spec.cwd,
                stdout=log_handle,
                stderr=subprocess.STDOUT,
                start_new_session=True,
            )
            self.proc = proc
            try:
                self.pgid = os.getpgid(proc.pid)
            except OSError:
                self.pgid = proc.pid

            assert self.client_session is not None
            deadline = time.monotonic() + spec.startup_timeout_seconds
            while time.monotonic() < deadline:
                if (
                    initiator is not None
                    and initiator.cancelled
                    and not self._has_active_waiter_for(spec.model_id)
                ):
                    raise StartupAbortedError(f"Startup of {spec.model_id} aborted after client disconnect")

                if proc.returncode is not None:
                    log.error(
                        "Backend [%s] exited early rc=%d. Tail:\n%s",
                        spec.model_id,
                        proc.returncode,
                        tail_file(log_path, max_lines=20),
                    )
                    raise RuntimeError(
                        f"Backend [{spec.model_id}] failed to start (exit code {proc.returncode})"
                    )
                try:
                    async with self.client_session.get(
                        spec.health_url,
                        timeout=aiohttp.ClientTimeout(total=2),
                    ) as resp:
                        if resp.status == 200:
                            async with self.state_cond:
                                self.active_model = spec.model_id
                                self.target_model = spec.model_id
                                self.state = "ready"
                                self.state_started_ts = time.monotonic()
                                self.last_used_ts = time.monotonic()
                                self._consecutive_failures.pop(spec.model_id, None)
                                self._failure_cooldowns.pop(spec.model_id, None)
                                self.state_cond.notify_all()
                            self._emit_sse_event("model_loaded", spec.model_id, "loaded")
                            log.info("Backend [%s] is ready (gen=%d).", spec.model_id, self.residency_generation)
                            return
                except (aiohttp.ClientError, asyncio.TimeoutError):
                    pass
                await asyncio.sleep(0.5)

            raise TimeoutError(
                f"Backend [{spec.model_id}] timed out during startup after {spec.startup_timeout_seconds}s"
            )
        except (asyncio.CancelledError, StartupAbortedError):
            await self._stop_backend(max_wait=5.0, final_state="unloaded")
            raise
        except BaseException as exc:
            fails = self._consecutive_failures.get(spec.model_id, 0) + 1
            self._consecutive_failures[spec.model_id] = fails
            if fails >= 2 and self.failure_cooldown_seconds > 0:
                self._failure_cooldowns[spec.model_id] = (
                    time.monotonic() + self.failure_cooldown_seconds,
                    str(exc),
                )
            await self._stop_backend(max_wait=5.0, final_state="failed")
            async with self.state_cond:
                self.state = "unloaded"
                self.state_cond.notify_all()
            raise

    def _mint_reservation_locked(
        self,
        *,
        ticket_id: str,
        request_id: str,
        model_id: str,
        client_key: str,
        task_type: str,
        chat_id: str,
        message_id: str,
        parent_message_id: str,
        admission_mode: str,
        enqueued_ts: float,
        admitted_ts: float,
    ) -> ExecutionReservation:
        res = ExecutionReservation(
            token=uuid.uuid4().hex,
            ticket_id=ticket_id,
            request_id=request_id,
            model_id=model_id,
            epoch_id=self.epoch_id,
            residency_generation=self.residency_generation,
            client_key=client_key,
            task_type=task_type,
            chat_id=chat_id,
            message_id=message_id,
            parent_message_id=parent_message_id,
            admission_mode=admission_mode,
            enqueued_ts=enqueued_ts,
            admitted_ts=admitted_ts,
            expires_at=admitted_ts + self.reservation_ttl_seconds,
            request_state="admitted",
        )
        self.reservations[res.token] = res
        self.exec_waiters.append(res.token)
        return res

    def _admit_cohort_for_residency_locked(self, spec: ModelSpec) -> list[tuple[QueueTicket, ExecutionReservation | None]]:
        """Admit contiguous same-model tickets plus bounded overtaking tickets up to cohort_batch_limit."""
        now = time.monotonic()
        admitted: list[tuple[QueueTicket, ExecutionReservation | None]] = []
        remaining_slots = max(0, self.cohort_batch_limit - len(self.reservations))
        if remaining_slots == 0:
            return admitted

        kept: deque[QueueTicket] = deque()
        saw_conflict = False
        overtake_closed_here = False

        while self.queue:
            t = self.queue.popleft()
            if t.cancelled:
                t.request_state = "cancelled"
                continue
            if t.kind in ("infer", "load") and t.model_id == spec.model_id and remaining_slots > 0 and not overtake_closed_here:
                if not saw_conflict:
                    mode = "fifo" if len(admitted) == 0 else "cohort"
                    allow = True
                else:
                    allow, mode = self._can_consume_overtake_locked(spec.model_id, now)
                    if not allow:
                        overtake_closed_here = True
                if allow:
                    t.request_state = "admitted"
                    t.admission_mode = mode
                    t.admitted_ts = now
                    res: ExecutionReservation | None = None
                    if t.kind == "infer":
                        res = self._mint_reservation_locked(
                            ticket_id=t.ticket_id,
                            request_id=t.request_id,
                            model_id=spec.model_id,
                            client_key=t.client_key,
                            task_type=t.task_type,
                            chat_id=t.chat_id,
                            message_id=t.message_id,
                            parent_message_id=t.parent_message_id,
                            admission_mode=mode,
                            enqueued_ts=t.enqueued_ts,
                            admitted_ts=now,
                        )
                        t.reservation_token = res.token
                        remaining_slots -= 1
                    admitted.append((t, res))
                    log.info(
                        "Admitted request id=%s model=%s mode=%s task=%s chat=%s msg=%s parent=%s gen=%d",
                        t.request_id,
                        spec.model_id,
                        mode,
                        t.task_type,
                        t.chat_id or "-",
                        t.message_id or "-",
                        t.parent_message_id or "-",
                        self.residency_generation,
                    )
                    continue
            else:
                saw_conflict = True
            kept.append(t)

        self.queue = kept
        self._sync_contention_on_queue_change_locked(now)
        self.last_used_ts = now
        self.state_cond.notify_all()
        return admitted

    def _fail_cohort_waiters_locked(self, model_id: str, exc: Exception) -> None:
        """Fail all currently queued tickets waiting on a failed load of model_id so cohort resolves cleanly."""
        kept: deque[QueueTicket] = deque()
        while self.queue:
            t = self.queue.popleft()
            if t.cancelled:
                continue
            if t.kind in ("infer", "load") and t.model_id == model_id:
                t.request_state = "failed"
                if not t.future.done():
                    t.future.set_exception(exc)
                continue
            kept.append(t)
        self.queue = kept
        self.state_cond.notify_all()

    async def _scheduler_loop(self) -> None:
        """Process FIFO residency selection, cohort admission, and clean residency draining."""
        try:
            while not self._closing:
                ticket: QueueTicket | None = None
                async with self.state_cond:
                    while not self._closing:
                        while self.queue and self.queue[0].cancelled:
                            self.queue.popleft()
                        if not self.queue:
                            await self.state_cond.wait()
                            continue

                        head = self.queue[0]
                        same_hot = (
                            head.kind in ("infer", "load")
                            and self._backend_alive()
                            and self.state == "ready"
                            and self.active_model == head.model_id
                        )
                        # Wait until admitted reservations drain before swapping away or unloading.
                        if not same_hot and (self.reservations or self.executing_tokens or self.active_requests > 0):
                            try:
                                await asyncio.wait_for(self.state_cond.wait(), timeout=0.5)
                            except asyncio.TimeoutError:
                                pass
                            continue
                        # Wait when same-model cohort slots are full so we never busy-spin the event loop.
                        if same_hot and len(self.reservations) >= self.cohort_batch_limit:
                            try:
                                await asyncio.wait_for(self.state_cond.wait(), timeout=0.5)
                            except asyncio.TimeoutError:
                                pass
                            continue
                        ticket = head
                        break

                if self._closing or ticket is None:
                    break

                try:
                    await self._process_head_ticket(ticket)
                except asyncio.CancelledError:
                    raise
                except Exception as exc:
                    async with self.state_cond:
                        if ticket.kind in ("infer", "load") and ticket.model_id:
                            self._fail_cohort_waiters_locked(ticket.model_id, exc)
                        else:
                            if self.queue and self.queue[0] is ticket:
                                self.queue.popleft()
                            self.state_cond.notify_all()
                    if not ticket.future.done():
                        ticket.future.set_exception(exc)
        except asyncio.CancelledError:
            return
        except BaseException:
            log.exception("Fatal error in _scheduler_loop; worker task exited unexpectedly")
            raise

    async def _process_head_ticket(self, ticket: QueueTicket) -> None:
        if ticket.kind in ("unload", "idle_unload"):
            if ticket.kind == "unload" and (self.reservations or self.active_requests > 0):
                raise BackendBusyError("Cannot unload while active or admitted inference requests exist")
            if ticket.kind == "idle_unload" and (
                self.reservations or self.active_requests > 0 or len(self.queue) > 1
            ):
                async with self.state_cond:
                    if self.queue and self.queue[0] is ticket:
                        self.queue.popleft()
                    self.state_cond.notify_all()
                if not ticket.future.done():
                    ticket.future.set_result({"unloaded": None, "skipped": True})
                return
            if ticket.model_id and self.active_model != ticket.model_id:
                async with self.state_cond:
                    if self.queue and self.queue[0] is ticket:
                        self.queue.popleft()
                    self.state_cond.notify_all()
                if not ticket.future.done():
                    ticket.future.set_result({"unloaded": None, "already_unloaded": True})
                return
            prev = await self._stop_backend(max_wait=60.0)
            async with self.state_cond:
                if self.queue and self.queue[0] is ticket:
                    self.queue.popleft()
                self.state_cond.notify_all()
            if not ticket.future.done():
                ticket.future.set_result({"unloaded": prev, "success": True})
            return

        assert ticket.model_id is not None
        spec = self.specs[ticket.model_id]

        if not self._backend_alive() or self.active_model != spec.model_id or self.state != "ready":
            if self.proc is not None or self.active_model is not None:
                await self._stop_backend(max_wait=max(120.0, float(spec.startup_timeout_seconds)))
            if ticket.cancelled:
                async with self.state_cond:
                    if self.queue and self.queue[0] is ticket:
                        self.queue.popleft()
                    self.state_cond.notify_all()
                if not ticket.future.done():
                    ticket.future.cancel()
                return
            try:
                await self._start_backend(spec, initiator=ticket)
            except StartupAbortedError:
                async with self.state_cond:
                    if self.queue and self.queue[0] is ticket:
                        self.queue.popleft()
                    self.state_cond.notify_all()
                if not ticket.future.done():
                    ticket.future.cancel()
                return

        async with self.state_cond:
            admitted = self._admit_cohort_for_residency_locked(spec)

        for t, res in admitted:
            if not t.future.done():
                t.future.set_result((spec, res.token if res is not None else None))

    async def _ttl_reaper_loop(self) -> None:
        while not self._closing:
            await asyncio.sleep(self.ttl_check_interval)
            if self.ttl_seconds <= 0 or self.active_model is None:
                continue
            if self.reservations or self.active_requests > 0 or len(self.queue) > 0:
                continue
            if (time.monotonic() - self.last_used_ts) < self.ttl_seconds:
                continue
            try:
                await self.submit_unload(model_id=None, kind="idle_unload", client_key="__ttl__")
            except Exception:
                pass

    def _enqueue_ticket_locked(
        self,
        *,
        kind: str,
        model_id: str | None,
        ctx: RequestContext,
    ) -> QueueTicket:
        active_tickets = [t for t in self.queue if not t.cancelled]
        if len(active_tickets) >= self.max_queue_depth:
            raise QueueFullError("Switcher request queue is full; please retry shortly")
        if ctx.client_key != "__ttl__":
            client_depth = sum(1 for t in active_tickets if t.client_key == ctx.client_key)
            if client_depth >= self.max_client_queue:
                raise QueueFullError("Too many queued requests from this client; please wait")

        loop = asyncio.get_running_loop()
        now = time.monotonic()
        ticket = QueueTicket(
            ticket_id=uuid.uuid4().hex[:12],
            request_id=ctx.request_id,
            kind=kind,
            model_id=model_id,
            client_key=ctx.client_key,
            enqueued_ts=now,
            future=loop.create_future(),
            task_type=ctx.task_type,
            chat_id=ctx.chat_id,
            message_id=ctx.message_id,
            parent_message_id=ctx.parent_message_id,
            request_state="queued",
        )
        self.queue.append(ticket)
        self._sync_contention_on_queue_change_locked(now)
        self.state_cond.notify_all()
        return ticket

    async def cancel_ticket(self, ticket: QueueTicket) -> None:
        async with self.state_cond:
            ticket.cancelled = True
            if ticket.request_state == "queued":
                ticket.request_state = "cancelled"
            if ticket in self.queue:
                try:
                    self.queue.remove(ticket)
                except ValueError:
                    pass
            if ticket.reservation_token and ticket.reservation_token in self.reservations:
                await self._cancel_reservation_locked(ticket.reservation_token)
            if not ticket.future.done():
                ticket.future.cancel()
            self._sync_contention_on_queue_change_locked(time.monotonic())
            self.state_cond.notify_all()

    async def _cancel_reservation_locked(self, token: str) -> None:
        res = self.reservations.pop(token, None)
        if res is None:
            return
        res.cancelled = True
        if res.token in self.exec_waiters:
            try:
                self.exec_waiters.remove(res.token)
            except ValueError:
                pass
        if res.token in self.executing_tokens:
            self.executing_tokens.discard(res.token)
            self.active_requests = len(self.executing_tokens)
        if res.request_state in ("admitted", "executing"):
            res.request_state = "cancelled"
        res.completed_ts = time.monotonic()
        self._record_trace_locked(res, reason="cancelled")
        self.last_used_ts = res.completed_ts
        self.state_cond.notify_all()

    async def cancel_reservation(self, token: str) -> None:
        async with self.state_cond:
            await self._cancel_reservation_locked(token)

    async def enqueue_inference(
        self,
        model_id: str,
        ctx: RequestContext,
    ) -> tuple[ModelSpec | None, ExecutionReservation | None, QueueTicket | None]:
        """Admit hot/grace requests directly if permitted; otherwise enqueue in original arrival order."""
        spec = self.specs.get(model_id)
        if spec is None:
            raise KeyError(f"Unknown model '{model_id}'")

        async with self.state_cond:
            if self._closing:
                raise RuntimeError("Model switcher is shutting down")
            now = time.monotonic()
            can_hot = (
                self.state == "ready"
                and self.active_model == model_id
                and self._backend_alive()
                and len(self.reservations) < self.cohort_batch_limit
            )
            if can_hot:
                allow, mode = self._can_consume_overtake_locked(model_id, now)
                if allow:
                    res = self._mint_reservation_locked(
                        ticket_id=f"direct-{uuid.uuid4().hex[:8]}",
                        request_id=ctx.request_id,
                        model_id=model_id,
                        client_key=ctx.client_key,
                        task_type=ctx.task_type,
                        chat_id=ctx.chat_id,
                        message_id=ctx.message_id,
                        parent_message_id=ctx.parent_message_id,
                        admission_mode=mode,
                        enqueued_ts=now,
                        admitted_ts=now,
                    )
                    self.last_used_ts = now
                    log.info(
                        "Admitted request id=%s model=%s mode=%s task=%s chat=%s msg=%s parent=%s gen=%d",
                        ctx.request_id,
                        model_id,
                        mode,
                        ctx.task_type,
                        ctx.chat_id or "-",
                        ctx.message_id or "-",
                        ctx.parent_message_id or "-",
                        self.residency_generation,
                    )
                    return spec, res, None

            ticket = self._enqueue_ticket_locked(kind="infer", model_id=model_id, ctx=ctx)
            return None, None, ticket

    async def enqueue_load(
        self,
        model_id: str,
        ctx: RequestContext,
    ) -> tuple[ModelSpec | None, QueueTicket | None]:
        spec = self.specs.get(model_id)
        if spec is None:
            raise KeyError(f"Unknown model '{model_id}'")

        async with self.state_cond:
            if self._closing:
                raise RuntimeError("Model switcher is shutting down")
            now = time.monotonic()
            if self.state == "ready" and self.active_model == model_id and self._backend_alive():
                allow, _ = self._can_consume_overtake_locked(model_id, now)
                if allow:
                    self.last_used_ts = now
                    return spec, None
            ticket = self._enqueue_ticket_locked(kind="load", model_id=model_id, ctx=ctx)
            return None, ticket

    async def acquire_execution_slot(
        self,
        token: str,
        *,
        expected_model_id: str | None = None,
        expected_client_key: str | None = None,
        epoch_id: str | None = None,
        is_disconnected: Any = None,
        on_wait: Any = None,
    ) -> ModelSpec:
        """Consume single-use reservation token once capacity (< max_concurrency) allows."""
        while True:
            should_wait_cb = False
            async with self.state_cond:
                res = self.reservations.get(token)
                if res is None:
                    raise ReservationError("Unknown or already-retired execution reservation")
                if epoch_id is not None and res.epoch_id != epoch_id:
                    raise ReservationError("Reservation belongs to a previous switcher epoch")
                if expected_model_id is not None and res.model_id != expected_model_id:
                    raise ReservationError("Reservation model mismatch")
                if expected_client_key is not None and res.client_key != expected_client_key:
                    raise ReservationError("Reservation client context mismatch")
                if res.consumed:
                    raise ReservationError("Execution reservation already consumed")
                if res.cancelled or self._closing:
                    await self._cancel_reservation_locked(token)
                    raise asyncio.CancelledError("Execution reservation cancelled")
                if is_disconnected is not None and is_disconnected():
                    await self._cancel_reservation_locked(token)
                    raise asyncio.CancelledError("Client disconnected while waiting for execution slot")

                now = time.monotonic()
                if now >= res.expires_at:
                    await self._cancel_reservation_locked(token)
                    raise ReservationExpiredError("Execution reservation expired before execution started")

                if (
                    self.residency_generation != res.residency_generation
                    or self.state != "ready"
                    or self.active_model != res.model_id
                    or not self._backend_alive()
                ):
                    self.reservations.pop(token, None)
                    if token in self.exec_waiters:
                        try:
                            self.exec_waiters.remove(token)
                        except ValueError:
                            pass
                    res.request_state = "failed"
                    res.completed_ts = now
                    self._record_trace_locked(res, reason="backend_failed_before_exec")
                    self.state_cond.notify_all()
                    raise BackendFailedError(f"Residency for {res.model_id} failed before execution")

                spec = self.specs[res.model_id]
                max_conc = self._effective_max_concurrency(spec)
                if (
                    len(self.executing_tokens) < max_conc
                    and self.exec_waiters
                    and self.exec_waiters[0] == token
                ):
                    self.exec_waiters.popleft()
                    self.executing_tokens.add(token)
                    res.consumed = True
                    res.request_state = "executing"
                    res.exec_start_ts = now
                    self.active_requests = len(self.executing_tokens)
                    self.last_used_ts = now
                    self.state_cond.notify_all()
                    return spec

                should_wait_cb = on_wait is not None

            if should_wait_cb:
                await on_wait(token)

            async with self.state_cond:
                cur_res = self.reservations.get(token)
                cur_spec = self.specs.get(cur_res.model_id) if cur_res else None
                can_go_now = (
                    cur_res is not None
                    and cur_spec is not None
                    and not cur_res.cancelled
                    and not self._closing
                    and self.residency_generation == cur_res.residency_generation
                    and self.state == "ready"
                    and self._backend_alive()
                    and len(self.executing_tokens) < self._effective_max_concurrency(cur_spec)
                    and bool(self.exec_waiters)
                    and self.exec_waiters[0] == token
                )
                if not can_go_now:
                    try:
                        await asyncio.wait_for(self.state_cond.wait(), timeout=0.25)
                    except asyncio.TimeoutError:
                        pass

    async def release_execution(self, token: str, *, failed: bool = False, reason: str = "") -> None:
        backend_died = False
        async with self.state_cond:
            res = self.reservations.pop(token, None)
            if token in self.exec_waiters:
                try:
                    self.exec_waiters.remove(token)
                except ValueError:
                    pass
            self.executing_tokens.discard(token)
            self.active_requests = len(self.executing_tokens)
            now = time.monotonic()
            self.last_used_ts = now
            if res is not None:
                if res.request_state == "executing":
                    res.request_state = "failed" if failed else "completed"
                elif res.request_state == "admitted":
                    res.request_state = "cancelled"
                res.completed_ts = now
                self._record_trace_locked(res, reason=reason)
            if self.state == "ready" and not self._backend_alive():
                self.state = "failed"
                backend_died = True
            self.state_cond.notify_all()

        if backend_died:
            await self._stop_backend(max_wait=5.0, final_state="unloaded")

    async def submit_unload(
        self,
        *,
        model_id: str | None = None,
        kind: str = "unload",
        client_key: str = "__admin__",
    ) -> dict[str, Any]:
        if model_id is not None and model_id not in self.specs:
            raise KeyError(f"Unknown model '{model_id}'")

        async with self.state_cond:
            if self._closing:
                return {"unloaded": None, "success": True}
            if kind == "unload":
                if (
                    self.reservations
                    or self.active_requests > 0
                    or len(self.queue) > 0
                    or self.state in ("loading", "stopping")
                ):
                    raise BackendBusyError(
                        "Cannot unload while another request is queued, loading, admitted, or generating"
                    )
                if self.active_model is None and self.proc is None:
                    return {"unloaded": None, "success": True, "already_unloaded": True}
                if model_id is not None and self.active_model != model_id:
                    return {"unloaded": None, "success": True, "already_unloaded": True}
            ctx = RequestContext(request_id=uuid.uuid4().hex[:12], client_key=client_key, task_type=kind)
            ticket = self._enqueue_ticket_locked(kind=kind, model_id=model_id, ctx=ctx)

        return await asyncio.wait_for(ticket.future, timeout=max(30.0, float(self.shutdown_timeout) + 15.0))

    async def acquire_active_if_any(self, ctx: RequestContext) -> tuple[ModelSpec, ExecutionReservation] | None:
        """Used strictly for model-less passthrough routes; obeys scheduler queue and capacity."""
        async with self.state_cond:
            if self._closing or not self._backend_alive() or self.state != "ready" or self.active_model is None:
                return None
            if len(self.queue) > 0 or len(self.reservations) >= self.cohort_batch_limit:
                raise BackendBusyError("Model switch is in progress; cannot handle un-targeted passthrough")
            spec = self.specs[self.active_model]
            now = time.monotonic()
            res = self._mint_reservation_locked(
                ticket_id=f"passthrough-{uuid.uuid4().hex[:8]}",
                request_id=ctx.request_id,
                model_id=spec.model_id,
                client_key=ctx.client_key,
                task_type=ctx.task_type,
                chat_id=ctx.chat_id,
                message_id=ctx.message_id,
                parent_message_id=ctx.parent_message_id,
                admission_mode="passthrough",
                enqueued_ts=now,
                admitted_ts=now,
            )
            self.last_used_ts = now
            self.state_cond.notify_all()
            return spec, res


def _extract_client_key(request: web.Request) -> str:
    uid = sanitize_header_id(request.headers.get("X-OpenWebUI-User-Id"))
    if uid:
        return f"user:{uid}"
    return f"remote:{request.remote or 'loopback'}"


def _extract_request_context(request: web.Request) -> RequestContext:
    return RequestContext(
        request_id=uuid.uuid4().hex[:12],
        client_key=_extract_client_key(request),
        task_type=sanitize_header_id(request.headers.get("X-OpenWebUI-Task"), default="unspecified"),
        chat_id=sanitize_header_id(request.headers.get("X-OpenWebUI-Chat-Id")),
        message_id=sanitize_header_id(request.headers.get("X-OpenWebUI-Message-Id")),
        parent_message_id=sanitize_header_id(request.headers.get("X-OpenWebUI-User-Message-Parent-Id")),
    )


def _origin_allowed(origin: str) -> bool:
    try:
        parsed = urlparse(origin)
    except ValueError:
        return False
    return parsed.scheme in ("http", "https") and parsed.hostname in ("127.0.0.1", "localhost", "::1")


def _strip_internal_headers(headers: dict[str, str]) -> dict[str, str]:
    drop = {
        "host",
        "content-length",
        "transfer-encoding",
        "connection",
        "authorization",
        "x-openwebui-status-events",
    }
    return {
        k: v
        for k, v in headers.items()
        if k.lower() not in drop and not k.lower().startswith("x-openwebui-")
    }


def _client_disconnected(request: web.Request) -> bool:
    transport = request.transport
    return transport is None or transport.is_closing()


def build_app(manager: SwitcherManager, *, api_key: str | None = None) -> web.Application:
    @web.middleware
    async def security_middleware(
        request: web.Request,
        handler: Any,
    ) -> web.StreamResponse:
        origin = request.headers.get("Origin")
        if origin and not _origin_allowed(origin):
            return web.json_response({"error": {"message": "Origin not allowed"}}, status=403)

        if request.path == "/health" and request.method == "GET":
            return await handler(request)

        if api_key:
            auth_hdr = request.headers.get("Authorization", "")
            token = auth_hdr[7:].strip() if auth_hdr.lower().startswith("bearer ") else ""
            if not token or not hmac.compare_digest(token, api_key):
                return web.json_response({"error": {"message": "Unauthorized"}}, status=401)

        return await handler(request)

    app = web.Application(client_max_size=128 * 1024 * 1024, middlewares=[security_middleware])

    async def handle_health(_request: web.Request) -> web.Response:
        return web.json_response({"status": "ok"})

    async def handle_models(_request: web.Request) -> web.Response:
        data = [manager.catalog_entry(mid, spec) for mid, spec in manager.specs.items()]
        return web.json_response({"object": "list", "data": data})

    async def handle_model_detail(request: web.Request) -> web.Response:
        model_id = request.match_info["model_id"]
        spec = manager.specs.get(model_id)
        if spec is None:
            return web.json_response({"error": {"message": f"Model '{model_id}' not found"}}, status=404)
        return web.json_response(manager.catalog_entry(model_id, spec))

    async def handle_status(_request: web.Request) -> web.Response:
        snap = manager.snapshot_status()
        snap["gpu_b_reserved"] = _is_gpu_b_reserved()
        return web.json_response(snap)

    async def handle_models_load(request: web.Request) -> web.Response:
        try:
            body = await request.json() if request.can_read_body else {}
        except Exception:
            return web.json_response({"error": {"message": "Invalid JSON body"}}, status=400)
        model_id = body.get("model") if isinstance(body, dict) else None
        if not model_id or not isinstance(model_id, str):
            return web.json_response({"error": {"message": "'model' field is required"}}, status=400)
        if model_id in manager.specs and _spec_uses_gpu_b(manager.specs[model_id]) and _is_gpu_b_reserved():
            return web.json_response(
                {
                    "error": {
                        "message": (
                            f"Model '{model_id}' requires GPU_B, which is currently reserved by an active "
                            f"simulation ({os.environ.get('V100_GPU_B_LOCK_FILE', GPU_B_SIM_LOCK_FILE)}). "
                            "Select a GPU_A-only model or wait for the simulation to finish."
                        )
                    }
                },
                status=409,
            )
        ctx = _extract_request_context(request)
        try:
            immediate_spec, ticket = await manager.enqueue_load(model_id, ctx=ctx)
        except KeyError:
            return web.json_response({"error": {"message": f"Model '{model_id}' not found"}}, status=404)
        except QueueFullError as exc:
            return web.json_response({"error": {"message": str(exc)}}, status=429)

        if immediate_spec is None:
            assert ticket is not None
            try:
                await asyncio.wait_for(
                    asyncio.shield(ticket.future),
                    timeout=manager.queue_wait_timeout + manager.specs[model_id].startup_timeout_seconds,
                )
            except asyncio.TimeoutError:
                await manager.cancel_ticket(ticket)
                return web.json_response(
                    {"error": {"message": f"Timed out loading model '{model_id}'"}},
                    status=504,
                )
            except StartupCooldownError as exc:
                return web.json_response({"error": {"message": str(exc)}}, status=503)
            except Exception as exc:
                return web.json_response({"error": {"message": str(exc)}}, status=503)
        return web.json_response({"success": True, "model": model_id, "status": "loaded"})

    async def handle_models_unload(request: web.Request) -> web.Response:
        body: dict[str, Any] = {}
        raw = await request.read()
        if raw:
            try:
                parsed = json.loads(raw)
                if isinstance(parsed, dict):
                    body = parsed
            except json.JSONDecodeError:
                return web.json_response({"error": {"message": "Invalid JSON body"}}, status=400)
        model_id = body.get("model")
        if model_id is not None and not isinstance(model_id, str):
            return web.json_response({"error": {"message": "'model' must be a string"}}, status=400)
        try:
            result = await manager.submit_unload(
                model_id=model_id,
                kind="unload",
                client_key=_extract_client_key(request),
            )
            return web.json_response(result)
        except KeyError:
            return web.json_response({"error": {"message": f"Model '{model_id}' not found"}}, status=404)
        except BackendBusyError as exc:
            return web.json_response({"error": {"message": str(exc)}}, status=409)
        except TimeoutError as exc:
            return web.json_response({"error": {"message": str(exc)}}, status=504)

    async def handle_models_unsupported(_request: web.Request) -> web.Response:
        return web.json_response(
            {
                "error": {
                    "message": "Model download and deletion are managed externally and are not supported here",
                    "type": "unsupported_operation",
                }
            },
            status=501,
        )

    async def handle_models_sse(request: web.Request) -> web.StreamResponse:
        q = manager.register_sse_client()
        if q is None:
            return web.json_response({"error": {"message": "Too many SSE subscribers"}}, status=429)

        resp = web.StreamResponse(
            status=200,
            headers={
                "Content-Type": "text/event-stream; charset=utf-8",
                "Cache-Control": "no-cache",
                "Connection": "keep-alive",
                "X-Accel-Buffering": "no",
            },
        )
        await resp.prepare(request)
        try:
            snapshot = {
                "event": "snapshot",
                "epoch_id": manager.epoch_id,
                "residency_generation": manager.residency_generation,
                "state": manager.state,
                "active_model": manager.active_model,
                "models": [manager.catalog_entry(mid, spec) for mid, spec in manager.specs.items()],
            }
            await resp.write(f"data: {json.dumps(snapshot)}\n\n".encode("utf-8"))
            while not _client_disconnected(request):
                try:
                    ev = await asyncio.wait_for(q.get(), timeout=15.0)
                    await resp.write(f"data: {json.dumps(ev)}\n\n".encode("utf-8"))
                except asyncio.TimeoutError:
                    await resp.write(b": keepalive\n\n")
        except (asyncio.CancelledError, ConnectionResetError, aiohttp.ClientConnectionResetError):
            pass
        finally:
            manager.unregister_sse_client(q)
            try:
                await resp.write_eof()
            except Exception:
                pass
        return resp

    prefix_telemetry = PrefixCacheTelemetry()

    async def _forward_request(
        request: web.Request,
        spec: ModelSpec,
        raw_body: bytes,
    ) -> web.StreamResponse:
        assert manager.client_session is not None
        upstream_url = f"http://127.0.0.1:{spec.port}{request.path_qs}"
        headers = _strip_internal_headers(dict(request.headers))
        t_start = time.monotonic()
        tap = SSEUsageTap()
        telem_req_id = (
            prefix_telemetry.submit_request(spec.model_id, spec.port, manager.epoch_id, raw_body)
            if request.path == "/v1/chat/completions"
            else None
        )
        http_status = 0
        try:
            async with manager.client_session.request(
                request.method,
                upstream_url,
                data=raw_body,
                headers=headers,
            ) as upstream:
                http_status = upstream.status
                resp_headers = {
                    k: v
                    for k, v in upstream.headers.items()
                    if k.lower() not in ("transfer-encoding", "connection", "content-encoding", "content-length")
                }
                if "text/event-stream" in upstream.headers.get("Content-Type", "").lower():
                    resp = web.StreamResponse(status=upstream.status, headers=resp_headers)
                    await resp.prepare(request)
                    try:
                        async for chunk in upstream.content.iter_any():
                            if _client_disconnected(request):
                                break
                            if telem_req_id is not None:
                                tap.feed(chunk)
                            await resp.write(chunk)
                        await resp.write_eof()
                    except (asyncio.CancelledError, ConnectionResetError, aiohttp.ClientConnectionResetError):
                        pass
                    return resp

                body = await upstream.read()
                if telem_req_id is not None:
                    tap.feed_json_body(body)
                return web.Response(status=upstream.status, body=body, headers=resp_headers)
        finally:
            if telem_req_id is not None:
                now = time.monotonic()
                ttft_ms = (tap.first_chunk_ts - t_start) * 1000.0 if tap.first_chunk_ts is not None else None
                prefix_telemetry.submit_completion(
                    telem_req_id,
                    ttft_ms=ttft_ms,
                    total_ms=(now - t_start) * 1000.0,
                    tap=tap,
                    http_status=http_status,
                )

    async def _stream_waiting_and_upstream(
        request: web.Request,
        model_id: str,
        raw_body: bytes,
        ctx: RequestContext,
        ticket: QueueTicket | None,
        res_token: str | None,
        immediate_spec: ModelSpec | None,
    ) -> web.StreamResponse:
        emit_openwebui_events = request.headers.get("X-OpenWebUI-Status-Events") == "1"
        resp = web.StreamResponse(
            status=200,
            headers={
                "Content-Type": "text/event-stream; charset=utf-8",
                "Cache-Control": "no-cache",
                "Connection": "keep-alive",
                "X-Accel-Buffering": "no",
            },
        )
        await resp.prepare(request)

        emitted_status = False
        acquired_exec = False
        exec_failed = False

        async def emit_status(description: str, done: bool) -> None:
            nonlocal emitted_status
            if emit_openwebui_events:
                payload = json.dumps(
                    {"event": {"type": "status", "data": {"description": description, "done": done}}}
                )
                await resp.write(f"data: {payload}\n\n".encode("utf-8"))
                emitted_status = True
            else:
                await resp.write(f": {description}\n\n".encode("utf-8"))

        try:
            spec = immediate_spec
            if res_token is None:
                assert ticket is not None
                wait_deadline = (
                    ticket.enqueued_ts
                    + manager.queue_wait_timeout
                    + manager.specs[model_id].startup_timeout_seconds
                )
                while not ticket.future.done():
                    if _client_disconnected(request):
                        raise asyncio.CancelledError("Client disconnected while queued/loading")
                    if time.monotonic() >= wait_deadline:
                        raise TimeoutError(f"Timed out waiting for {model_id} to become ready")
                    await emit_status(manager.describe_ticket_wait(ticket), done=False)
                    try:
                        await asyncio.wait_for(asyncio.shield(ticket.future), timeout=1.0)
                    except asyncio.TimeoutError:
                        continue

                spec, res_token = await ticket.future

            assert res_token is not None and spec is not None

            async def _on_exec_wait(tok: str) -> None:
                await emit_status(manager.describe_reservation_wait(tok), done=False)

            spec = await manager.acquire_execution_slot(
                res_token,
                expected_model_id=model_id,
                expected_client_key=ctx.client_key,
                epoch_id=manager.epoch_id,
                is_disconnected=lambda: _client_disconnected(request),
                on_wait=_on_exec_wait,
            )
            acquired_exec = True

            if emitted_status and emit_openwebui_events:
                t0 = ticket.enqueued_ts if ticket is not None else time.monotonic()
                elapsed = int(max(0.0, time.monotonic() - t0))
                await emit_status(f"Loaded {model_id} in {elapsed}s — generating...", done=True)

            assert manager.client_session is not None
            upstream_url = f"http://127.0.0.1:{spec.port}{request.path_qs}"
            headers = _strip_internal_headers(dict(request.headers))
            t_start = time.monotonic()
            tap = SSEUsageTap()
            telem_req_id = (
                prefix_telemetry.submit_request(spec.model_id, spec.port, manager.epoch_id, raw_body)
                if request.path == "/v1/chat/completions"
                else None
            )
            http_status = 0
            try:
                async with manager.client_session.request(
                    request.method,
                    upstream_url,
                    data=raw_body,
                    headers=headers,
                ) as upstream:
                    http_status = upstream.status
                    if upstream.status >= 400:
                        err_text = await upstream.text()
                        err_payload = json.dumps({"error": {"message": err_text, "code": upstream.status}})
                        await resp.write(f"data: {err_payload}\n\ndata: [DONE]\n\n".encode("utf-8"))
                    else:
                        saw_done = False
                        async for chunk in upstream.content.iter_any():
                            if _client_disconnected(request):
                                raise asyncio.CancelledError("Client disconnected mid-stream")
                            if telem_req_id is not None:
                                tap.feed(chunk)
                            if b"[DONE]" in chunk:
                                saw_done = True
                            await resp.write(chunk)
                        if not saw_done and not manager._backend_alive():
                            exec_failed = True
                            raise BackendFailedError(f"Backend {model_id} terminated unexpectedly mid-stream")
            finally:
                if telem_req_id is not None:
                    now = time.monotonic()
                    ttft_ms = (tap.first_chunk_ts - t_start) * 1000.0 if tap.first_chunk_ts is not None else None
                    prefix_telemetry.submit_completion(
                        telem_req_id,
                        ttft_ms=ttft_ms,
                        total_ms=(now - t_start) * 1000.0,
                        tap=tap,
                        http_status=http_status,
                    )
            await resp.write_eof()
            return resp
        except (asyncio.CancelledError, ConnectionResetError, aiohttp.ClientConnectionResetError):
            return resp
        except Exception as exc:
            exec_failed = True
            log.error("Streaming request error [%s]: %s", model_id, exc)
            if emit_openwebui_events and emitted_status:
                try:
                    await emit_status(f"Error loading {model_id}: {exc}", done=True)
                except Exception:
                    pass
            err_payload = json.dumps({"error": {"message": str(exc), "type": "switcher_error"}})
            try:
                await resp.write(f"data: {err_payload}\n\ndata: [DONE]\n\n".encode("utf-8"))
                await resp.write_eof()
            except Exception:
                pass
            return resp
        finally:
            if ticket is not None and not ticket.future.done() and not acquired_exec:
                await manager.cancel_ticket(ticket)
            if acquired_exec and res_token is not None:
                await manager.release_execution(res_token, failed=exec_failed)
            elif res_token is not None and res_token in manager.reservations:
                await manager.cancel_reservation(res_token)

    async def handle_inference_proxy(request: web.Request) -> web.StreamResponse:
        raw_body = await request.read()
        try:
            payload = json.loads(raw_body) if raw_body else {}
        except json.JSONDecodeError as exc:
            return web.json_response({"error": {"message": f"Invalid JSON body: {exc}"}}, status=400)

        model_id = payload.get("model") if isinstance(payload, dict) else None
        if not model_id or not isinstance(model_id, str) or model_id not in manager.specs:
            return web.json_response(
                {"error": {"message": f"Unknown model '{model_id}'"}},
                status=404,
            )

        pinned_id = manager.pinned_resident_model()
        if pinned_id is not None and model_id != pinned_id:
            manager.pin_reroute_count += 1
            manager.last_rerouted_from = model_id
            manager.last_rerouted_to = pinned_id
            log.info(
                "Pinned active model [%s]: rerouting inference request for [%s] without unloading (count=%d)",
                pinned_id,
                model_id,
                manager.pin_reroute_count,
            )
            payload["model"] = pinned_id
            raw_body = json.dumps(payload).encode("utf-8")
            model_id = pinned_id

        if _spec_uses_gpu_b(manager.specs[model_id]) and _is_gpu_b_reserved():
            return web.json_response(
                {
                    "error": {
                        "message": (
                            f"Model '{model_id}' requires GPU_B, which is currently reserved by an active "
                            f"simulation ({os.environ.get('V100_GPU_B_LOCK_FILE', GPU_B_SIM_LOCK_FILE)}). "
                            "Select a GPU_A-only model or wait for the simulation to finish."
                        )
                    }
                },
                status=409,
            )

        ctx = _extract_request_context(request)
        try:
            immediate_spec, res, ticket = await manager.enqueue_inference(model_id, ctx=ctx)
        except QueueFullError as exc:
            return web.json_response({"error": {"message": str(exc)}}, status=429)
        except Exception as exc:
            return web.json_response({"error": {"message": str(exc)}}, status=503)

        is_stream = bool(payload.get("stream", False))
        res_token = res.token if res is not None else None
        if is_stream:
            return await _stream_waiting_and_upstream(
                request,
                model_id,
                raw_body,
                ctx,
                ticket,
                res_token,
                immediate_spec,
            )

        acquired_exec = False
        exec_failed = False
        spec = immediate_spec
        try:
            if res_token is None:
                assert ticket is not None
                timeout_s = manager.queue_wait_timeout + manager.specs[model_id].startup_timeout_seconds
                deadline = time.monotonic() + timeout_s
                while not ticket.future.done():
                    if _client_disconnected(request):
                        await manager.cancel_ticket(ticket)
                        return web.Response(status=499)
                    rem = deadline - time.monotonic()
                    if rem <= 0:
                        await manager.cancel_ticket(ticket)
                        return web.json_response(
                            {"error": {"message": f"Timed out waiting for '{model_id}'"}},
                            status=504,
                        )
                    try:
                        await asyncio.wait_for(asyncio.shield(ticket.future), timeout=min(0.5, rem))
                    except asyncio.TimeoutError:
                        continue
                spec, res_token = await ticket.future

            assert res_token is not None
            spec = await manager.acquire_execution_slot(
                res_token,
                expected_model_id=model_id,
                expected_client_key=ctx.client_key,
                epoch_id=manager.epoch_id,
                is_disconnected=lambda: _client_disconnected(request),
            )
            acquired_exec = True
            return await _forward_request(request, spec, raw_body)
        except StartupCooldownError as exc:
            return web.json_response({"error": {"message": str(exc), "type": "cooldown"}}, status=503)
        except ReservationError as exc:
            return web.json_response({"error": {"message": str(exc), "type": "reservation_error"}}, status=409)
        except (asyncio.CancelledError, ConnectionResetError, aiohttp.ClientConnectionResetError):
            if ticket is not None and not acquired_exec:
                await manager.cancel_ticket(ticket)
            return web.Response(status=499)
        except Exception as exc:
            exec_failed = True
            log.exception("Failed handling inference request for %s", model_id)
            return web.json_response({"error": {"message": str(exc), "type": "switcher_error"}}, status=503)
        finally:
            if ticket is not None and not ticket.future.done() and not acquired_exec:
                await manager.cancel_ticket(ticket)
            if acquired_exec and res_token is not None:
                await manager.release_execution(res_token, failed=exec_failed)
            elif res_token is not None and res_token in manager.reservations:
                await manager.cancel_reservation(res_token)

    async def handle_passthrough(request: web.Request) -> web.StreamResponse:
        ctx = _extract_request_context(request)
        try:
            res_pair = await manager.acquire_active_if_any(ctx)
        except BackendBusyError as exc:
            return web.json_response({"error": {"message": str(exc)}}, status=409)
        if res_pair is None:
            return web.json_response(
                {"error": {"message": "No model is currently loaded; load or select a model first."}},
                status=503,
            )
        spec, res = res_pair
        acquired_exec = False
        exec_failed = False
        try:
            spec = await manager.acquire_execution_slot(
                res.token,
                expected_model_id=spec.model_id,
                expected_client_key=ctx.client_key,
                epoch_id=manager.epoch_id,
                is_disconnected=lambda: _client_disconnected(request),
            )
            acquired_exec = True
            raw_body = await request.read()
            return await _forward_request(request, spec, raw_body)
        except Exception as exc:
            exec_failed = True
            return web.json_response({"error": {"message": str(exc)}}, status=503)
        finally:
            if acquired_exec:
                await manager.release_execution(res.token, failed=exec_failed)
            elif res.token in manager.reservations:
                await manager.cancel_reservation(res.token)

    async def handle_switcher_pin(request: web.Request) -> web.Response:
        raw = await request.read()
        pinned: bool | None = None
        if raw:
            try:
                body = json.loads(raw)
                if isinstance(body, dict) and "pinned" in body:
                    pinned = bool(body["pinned"])
            except json.JSONDecodeError as exc:
                return web.json_response({"error": {"message": f"Invalid JSON body: {exc}"}}, status=400)
        if pinned is None:
            pinned = not manager.pin_active_model
        new_val = manager.set_pin_active_model(pinned)
        return web.json_response({"status": "ok", "pin_active_model": new_val})

    app.router.add_get("/health", handle_health)
    app.router.add_get("/models", handle_models)
    app.router.add_post("/models", handle_models_unsupported)
    app.router.add_delete("/models", handle_models_unsupported)
    app.router.add_get("/models/download/status/{job_id}", handle_models_unsupported)
    app.router.add_post("/models/load", handle_models_load)
    app.router.add_post("/models/unload", handle_models_unload)
    app.router.add_get("/models/sse", handle_models_sse)
    app.router.add_get("/v1/switcher/status", handle_status)
    app.router.add_post("/v1/switcher/pin", handle_switcher_pin)
    app.router.add_post("/v1/switcher/unload", handle_models_unload)
    app.router.add_get("/v1/models", handle_models)
    app.router.add_get("/v1/models/{model_id:.+}", handle_model_detail)
    app.router.add_post("/v1/chat/completions", handle_inference_proxy)
    app.router.add_post("/v1/completions", handle_inference_proxy)
    app.router.add_post("/v1/embeddings", handle_inference_proxy)
    app.router.add_route("*", "/{tail:.*}", handle_passthrough)

    async def on_startup(_app: web.Application) -> None:
        prefix_telemetry.start()
        await manager.startup()

    async def on_shutdown(_app: web.Application) -> None:
        await prefix_telemetry.stop()
        await manager.shutdown()

    app.on_startup.append(on_startup)
    app.on_shutdown.append(on_shutdown)
    return app


def _resolve_api_key(args: argparse.Namespace) -> str | None:
    if args.no_auth:
        return None
    if args.api_key:
        return args.api_key
    env_key = os.getenv("SWITCHER_API_KEY", "").strip()
    if env_key:
        return env_key
    if args.api_key_file:
        p = Path(args.api_key_file)
        if p.exists():
            val = p.read_text(encoding="utf-8").strip()
            if val:
                return val
    return None


def main() -> int:
    parser = argparse.ArgumentParser(description="On-demand Dual-V100 model switcher proxy")
    parser.add_argument(
        "--config",
        default=f"{Path.home()}/v100-llm/webui/conf/switcher_models.json",
        help="Path to switcher_models.json",
    )
    parser.add_argument("--host", default=DEFAULT_HOST, help="Switcher HTTP bind host (default: 127.0.0.1)")
    parser.add_argument("--port", type=int, default=DEFAULT_PORT, help="Switcher HTTP port (default: 8100)")
    parser.add_argument(
        "--api-host",
        default=DEFAULT_HOST,
        help="Host passed to underlying llama-server / 1Cat servers (default: 127.0.0.1)",
    )
    parser.add_argument(
        "--preload",
        default="none",
        help="Optional model ID to pre-load on startup (default: none = cold start)",
    )
    parser.add_argument("--api-key", default="", help="Bearer token required on protected routes")
    parser.add_argument(
        "--api-key-file",
        default=f"{Path.home()}/v100-llm/webui/data/.switcher_api_key",
        help="Optional file containing bearer token",
    )
    parser.add_argument("--no-auth", action="store_true", help="Disable bearer auth (local testing only)")
    args = parser.parse_args()

    specs, ttl_seconds, shutdown_timeout, gpu_select = load_catalog(Path(args.config), args.api_host)
    if args.preload != "none" and args.preload not in specs:
        print(f"ERROR: --preload '{args.preload}' not in catalog ({list(specs.keys())})", file=sys.stderr)
        return 2

    api_key = _resolve_api_key(args)
    manager = SwitcherManager(specs, ttl_seconds, shutdown_timeout, gpu_select)
    app = build_app(manager, api_key=api_key)

    if args.preload != "none":
        async def preload_hook(_app: web.Application) -> None:
            log.info("Pre-loading model [%s] on startup...", args.preload)
            ctx = RequestContext(request_id="preload", client_key="__preload__", task_type="preload")
            spec, ticket = await manager.enqueue_load(args.preload, ctx=ctx)
            if spec is None and ticket is not None:
                await ticket.future
        app.on_startup.append(preload_hook)

    log.info(
        "Starting model switcher on %s:%d with %d models (preload=%s, ttl=%ds, auth=%s, epoch=%s)",
        args.host,
        args.port,
        len(specs),
        args.preload,
        ttl_seconds,
        "enabled" if api_key else "disabled",
        manager.epoch_id,
    )
    web.run_app(app, host=args.host, port=args.port, print=None, shutdown_timeout=30.0)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
