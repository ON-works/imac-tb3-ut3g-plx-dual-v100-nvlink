#!/usr/bin/env python3
"""Zero-dependency Ubuntu GNOME top-bar indicator for Dual V100 Switcher (:8100).

Registers natively with org.kde.StatusNotifierWatcher (ubuntu-appindicators)
and implements com.canonical.dbusmenu so you can see live loaded model, ETA,
GPU VRAM, and gpu_b_reserved status and one-click Load / Switch / Unload from
the Ubuntu top bar across both Open WebUI and OpenCode.

Design note: a 3 s GLib tick spawns a single-flight background poll (switcher
status + nvidia-smi + model catalog) whose results are handed back to the main
loop via MainContext.invoke_full (one-shot, 0% spin); GPU polling is skipped
while the dbusmenu is open. The original worker-thread + GLib.idle_add
dispatch churned the main thread to ~100% CPU - do not reintroduce
cross-thread idle dispatch.

Catalog sourcing: when the switcher is up, its /v1/models API is the single
source of truth for the model list and names; switcher_models.json is only a
cold-boot fallback and is diffed against the API to annotate models that the
running switcher has not loaded yet ("awaiting switcher restart"). All switcher
POST results are surfaced (notification + action log) - never swallow them.
"""

from __future__ import annotations

import fcntl
import json
import os
import subprocess
import threading
import time
import urllib.error
import urllib.request
from pathlib import Path
from typing import Any

from gi.repository import Gio, GLib

SWITCHER_URL = "http://127.0.0.1:8100"
API_KEY_PATH = Path(f"{Path.home()}/v100-llm/webui/data/.switcher_api_key")
PIN_STATE_PATH = Path(f"{Path.home()}/v100-llm/webui/data/.switcher_pin_active")
MODELS_JSON_PATH = Path(f"{Path.home()}/v100-llm/webui/conf/switcher_models.json")
LAUNCH_DESKTOP_SCRIPT = f"{Path.home()}/v100-llm/webui/bin/launch-desktop.sh"
TRAY_LAUNCH_LOG = Path(f"{Path.home()}/v100-llm/webui/logs/tray-launch.log")
ICON_PATH = f"{Path.home()}/.local/share/icons/v100-indicator.svg"
MENU_OPEN_SAFETY_TIMEOUT_S = 30.0
ACTION_LOG_PATH = Path(f"{Path.home()}/v100-llm/webui/logs/v100-tray-actions.log")
# Client POST budget must not expire before the server's own wait budget
# (queue_wait_timeout + startup_timeout), or we silently abandon a live load.
LOAD_POST_TIMEOUT_S = 1400.0
UNLOAD_POST_TIMEOUT_S = 120.0
PIN_POST_TIMEOUT_S = 30.0

SNI_XML = """
<node>
  <interface name="org.kde.StatusNotifierItem">
    <property name="Category" type="s" access="read"/>
    <property name="Id" type="s" access="read"/>
    <property name="Title" type="s" access="read"/>
    <property name="Status" type="s" access="read"/>
    <property name="IconName" type="s" access="read"/>
    <property name="IconThemePath" type="s" access="read"/>
    <property name="Menu" type="o" access="read"/>
    <property name="ItemIsMenu" type="b" access="read"/>
    <property name="XAyatanaLabel" type="s" access="read"/>
    <property name="XAyatanaLabelGuide" type="s" access="read"/>
    <method name="Activate">
      <arg type="i" name="x" direction="in"/>
      <arg type="i" name="y" direction="in"/>
    </method>
    <signal name="NewIcon"/>
    <signal name="NewStatus"><arg type="s" name="status"/></signal>
    <signal name="XAyatanaNewLabel">
      <arg type="s" name="label"/>
      <arg type="s" name="guide"/>
    </signal>
  </interface>
</node>
"""

DBUSMENU_XML = """
<node>
  <interface name="com.canonical.dbusmenu">
    <property name="Version" type="u" access="read"/>
    <property name="TextDirection" type="s" access="read"/>
    <property name="Status" type="s" access="read"/>
    <property name="IconThemePath" type="as" access="read"/>
    <method name="GetLayout">
      <arg type="i" name="parentId" direction="in"/>
      <arg type="i" name="recursionDepth" direction="in"/>
      <arg type="as" name="propertyNames" direction="in"/>
      <arg type="u" name="revision" direction="out"/>
      <arg type="(ia{sv}av)" name="layout" direction="out"/>
    </method>
    <method name="GetGroupProperties">
      <arg type="ai" name="ids" direction="in"/>
      <arg type="as" name="propertyNames" direction="in"/>
      <arg type="a(ia{sv})" name="properties" direction="out"/>
    </method>
    <method name="GetProperty">
      <arg type="i" name="id" direction="in"/>
      <arg type="s" name="name" direction="in"/>
      <arg type="v" name="value" direction="out"/>
    </method>
    <method name="Event">
      <arg type="i" name="id" direction="in"/>
      <arg type="s" name="eventId" direction="in"/>
      <arg type="v" name="data" direction="in"/>
      <arg type="u" name="timestamp" direction="in"/>
    </method>
    <method name="AboutToShow">
      <arg type="i" name="id" direction="in"/>
      <arg type="b" name="needUpdate" direction="out"/>
    </method>
    <signal name="LayoutUpdated">
      <arg type="u" name="revision"/>
      <arg type="i" name="parent"/>
    </signal>
  </interface>
</node>
"""


_FILE_CATALOG_WARNED = False


def read_api_key() -> str:
    try:
        return API_KEY_PATH.read_text().strip()
    except OSError:
        return ""


def read_configured_models() -> tuple[list[str], dict[str, dict[str, Any]]]:
    """Parse switcher_models.json. Returns (model_ids, records).

    records[model_id] = {"display", "short", "command", "category", "context"}.
    Cold-boot fallback and diff source only: when the switcher is up the menu is
    sourced from its /v1/models API (single source of truth). Failures are
    logged once and yield empty results; callers keep their previous state.
    """
    global _FILE_CATALOG_WARNED
    try:
        data = json.loads(MODELS_JSON_PATH.read_text())
        models = data.get("models") or {}
        ids: list[str] = []
        records: dict[str, dict[str, Any]] = {}
        for mid, cfg in models.items():
            cfg = cfg or {}
            ids.append(mid)
            meta = cfg.get("meta") or {}
            oc = meta.get("opencode_name") or (cfg.get("opencode") or {}).get("name") or mid
            sn = cfg.get("short_name")
            cmd = cfg.get("command")
            try:
                context = int(meta.get("context_length") or 0)
            except (TypeError, ValueError):
                context = 0
            records[mid] = {
                "display": str(oc),
                "short": sn.strip() if isinstance(sn, str) and sn.strip() else "",
                "command": [str(p) for p in cmd] if isinstance(cmd, list) else [],
                "category": str(meta.get("category") or ""),
                "context": context,
            }
        return ids, records
    except Exception as exc:
        if not _FILE_CATALOG_WARNED:
            _FILE_CATALOG_WARNED = True
            print(f"v100-tray-indicator: failed reading {MODELS_JSON_PATH}: {exc!r}", flush=True)
        return [], {}


def fetch_switcher_catalog() -> list[dict[str, Any]] | None:
    """GET /v1/models from the live switcher (the authoritative catalog).

    Returns None when the switcher is unreachable or the endpoint fails;
    otherwise one dict per model: {"id", "opencode_name", "short_name",
    "requires_gpu_b", "category", "context"} (the trailing fields may be
    empty/None on an older switcher).
    """
    key = read_api_key()
    req = urllib.request.Request(
        f"{SWITCHER_URL}/v1/models",
        headers={"Authorization": f"Bearer {key}"} if key else {},
    )
    try:
        with urllib.request.urlopen(req, timeout=2.0) as resp:
            data = json.loads(resp.read().decode("utf-8"))
    except Exception:
        return None
    entries: list[dict[str, Any]] = []
    for item in data.get("data") or []:
        mid = item.get("id")
        if not mid:
            continue
        meta = item.get("meta") or {}
        entries.append(
            {
                "id": str(mid),
                "opencode_name": str(meta.get("opencode_name") or mid),
                "short_name": str(meta.get("short_name") or ""),
                "requires_gpu_b": meta.get("requires_gpu_b"),
                "category": str(meta.get("category") or ""),
                "context": meta.get("context_length"),
            }
        )
    return entries


def _command_uses_gpu_b(cmd: list[str]) -> bool:
    """Client-side mirror of the switcher's legacy GPU_B heuristic (fallback only)."""
    for i, tok in enumerate(cmd):
        if tok == "--gpus" and i + 1 < len(cmd) and "B" in str(cmd[i + 1]).upper():
            return True
        if tok == "--tp" and i + 1 < len(cmd):
            try:
                if int(cmd[i + 1]) >= 2:
                    return True
            except ValueError:
                pass
    return False


def log_action(kind: str, detail: str) -> None:
    """Append a one-line audit entry (who/what/when for every selector action)."""
    try:
        ACTION_LOG_PATH.parent.mkdir(parents=True, exist_ok=True)
        with ACTION_LOG_PATH.open("a", encoding="utf-8") as fh:
            fh.write(f"{time.strftime('%Y-%m-%dT%H:%M:%S%z', time.localtime())} {kind} {detail}\n")
    except Exception:
        pass


def read_pin_state_file() -> bool:
    try:
        if PIN_STATE_PATH.exists():
            data = json.loads(PIN_STATE_PATH.read_text(encoding="utf-8"))
            if isinstance(data, dict) and "pin_active_model" in data:
                return bool(data["pin_active_model"])
    except Exception:
        pass
    return True


def write_pin_state_file(pinned: bool) -> None:
    try:
        PIN_STATE_PATH.parent.mkdir(parents=True, exist_ok=True)
        PIN_STATE_PATH.write_text(json.dumps({"pin_active_model": bool(pinned)}) + "\n", encoding="utf-8")
    except Exception:
        pass


WARN_TEMP_C = 78
CRIT_TEMP_C = 85
ALERT_COOLDOWN_S = 60.0
RUNTIME_DIR = Path(os.environ.get("XDG_RUNTIME_DIR", f"/run/user/{os.getuid()}"))
EJECT_PAUSE_FILE = RUNTIME_DIR / "v100-eject-in-progress"
INSTANCE_LOCK_FILE = RUNTIME_DIR / "v100-tray-indicator.lock"


def query_gpu_telemetry() -> list[dict[str, Any]] | None:
    if EJECT_PAUSE_FILE.exists():
        return None
    try:
        out = subprocess.check_output(
            [
                "nvidia-smi",
                "--query-gpu=index,temperature.gpu,power.draw,memory.used,"
                "clocks_event_reasons.hw_thermal_slowdown,"
                "clocks_event_reasons.sw_thermal_slowdown,"
                "clocks_event_reasons.hw_power_brake_slowdown",
                "--format=csv,noheader,nounits",
            ],
            text=True,
            timeout=6.0,
        )
        gpus: list[dict[str, Any]] = []
        for line in out.strip().splitlines():
            parts = [p.strip() for p in line.split(",")]
            if len(parts) < 7:
                continue
            hw_th = parts[4].lower() == "active"
            sw_th = parts[5].lower() == "active"
            hw_pb = parts[6].lower() == "active"
            reasons = []
            if hw_th:
                reasons.append("HW_THERMAL")
            if sw_th:
                reasons.append("SW_THERMAL")
            if hw_pb:
                reasons.append("POWER_BRAKE")
            gpus.append(
                {
                    "index": int(parts[0]),
                    "temp_c": int(float(parts[1])),
                    "power_w": float(parts[2]),
                    "mem_mib": int(float(parts[3])),
                    "throttled": bool(reasons),
                    "reasons": reasons,
                }
            )
        return gpus or None
    except Exception:
        return None


def send_desktop_alert(urgency: str, title: str, body: str) -> None:
    try:
        subprocess.Popen(
            ["notify-send", "-u", urgency, "-i", ICON_PATH, title, body],
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
        )
    except Exception:
        pass


def query_switcher_status() -> dict[str, Any] | None:
    key = read_api_key()
    req = urllib.request.Request(
        f"{SWITCHER_URL}/v1/switcher/status",
        headers={"Authorization": f"Bearer {key}"} if key else {},
    )
    try:
        with urllib.request.urlopen(req, timeout=1.5) as resp:
            return json.loads(resp.read().decode("utf-8"))
    except Exception:
        return None


def switcher_post(path: str, payload: dict[str, Any] | None = None, timeout: float = 60.0) -> tuple[bool, str]:
    """POST to the switcher. Returns (ok, error_message); never raises.

    Callers MUST surface failures: a swallowed 404/409/429/503 leaves the user
    with a dead menu and no explanation (the pre-audit behaviour).
    """
    key = read_api_key()
    headers = {"Authorization": f"Bearer {key}"} if key else {}
    data = None
    if payload is not None:
        headers["Content-Type"] = "application/json"
        data = json.dumps(payload).encode("utf-8")
    req = urllib.request.Request(f"{SWITCHER_URL}{path}", data=data, headers=headers, method="POST")
    try:
        with urllib.request.urlopen(req, timeout=timeout) as resp:
            resp.read()
            return True, ""
    except urllib.error.HTTPError as exc:
        message = f"HTTP {exc.code}"
        try:
            parsed = json.loads(exc.read().decode("utf-8", "replace"))
            message = str((parsed.get("error") or {}).get("message") or message)
        except Exception:
            pass
        return False, message
    except Exception as exc:
        return False, str(exc) or exc.__class__.__name__


class V100Indicator:
    def __init__(self, bus: Gio.DBusConnection, loop: GLib.MainLoop) -> None:
        self.bus = bus
        self.loop = loop
        self.label = "V100: ..."
        self.sni_status = "Active"
        self.revision = 1
        self.status_data: dict[str, Any] | None = None
        self.gpus: list[dict[str, Any]] | None = None
        self.last_alert_ts: float = 0.0
        ids, records = read_configured_models()
        self.models: list[str] = ids
        self.file_records: dict[str, dict[str, Any]] = records
        self.display_names: dict[str, str] = {m: r["display"] for m, r in records.items()}
        self.short_names: dict[str, str] = {m: r["short"] for m, r in records.items() if r["short"]}
        self.model_categories: dict[str, str] = {m: r["category"] for m, r in records.items()}
        self.model_contexts: dict[str, int] = {m: r["context"] for m, r in records.items()}
        self.api_catalog: list[dict[str, Any]] | None = None
        self._select_lock = threading.Lock()
        self._select_in_flight: set[str] = set()
        self._unload_lock = threading.Lock()
        self._unload_in_flight = False
        self.menu_actions: dict[int, Any] = {}
        self.menu_items: list[tuple[int, dict[str, GLib.Variant], list]] = []
        self._open_menu_ids: set[int] = set()
        self._menu_open_since: float = 0.0
        self._menu_dirty: bool = False
        self._last_menu_signature: Any = None
        self._starting_model: str | None = None
        self._launch_lock = threading.Lock()
        self._gpu_miss_count: int = 0
        self._last_reroute_count: int = 0
        self._last_reroute_alert_ts: float = 0.0
        self._poll_lock = threading.Lock()
        self._poll_in_flight: bool = False
        self._watcher_registered = False
        self._watcher_warned = False

        self.sni_info = Gio.DBusNodeInfo.new_for_xml(SNI_XML).interfaces[0]
        self.menu_info = Gio.DBusNodeInfo.new_for_xml(DBUSMENU_XML).interfaces[0]

        bus.register_object(
            "/StatusNotifierItem",
            self.sni_info,
            self._sni_call,
            self._sni_get_prop,
            None,
        )
        bus.register_object(
            "/MenuBar",
            self.menu_info,
            self._menu_call,
            self._menu_get_prop,
            None,
        )

        self.unique_name = bus.get_unique_name()
        self._register_with_watcher()
        self._refresh_sync()
        GLib.timeout_add_seconds(3, self._schedule_refresh)

    def _register_with_watcher(self) -> None:
        # The watcher (ubuntu-appindicators) may not be up yet on early boot; the
        # pre-audit code tried exactly once, leaving the tray icon missing for the
        # whole session (observed on the 2026-12-16 boot). Retry each poll tick
        # until the registration is accepted. Finite timeout so the main loop can
        # never be blocked by a wedged bus name.
        try:
            self.bus.call_sync(
                "org.kde.StatusNotifierWatcher",
                "/StatusNotifierWatcher",
                "org.kde.StatusNotifierWatcher",
                "RegisterStatusNotifierItem",
                GLib.Variant("(s)", (self.unique_name,)),
                None,
                Gio.DBusCallFlags.NONE,
                3000,
                None,
            )
            if not self._watcher_registered:
                self._watcher_registered = True
                log_action("watcher", "registered")
        except Exception as exc:
            if not self._watcher_warned:
                self._watcher_warned = True
                print(f"Watcher registration warning (will retry): {exc}", flush=True)

    def _schedule_refresh(self) -> bool:
        # Non-blocking single-flight background poll so 2-3s nvidia-smi TB3 calls
        # never block D-Bus menu responses. Results are handed back to the main
        # thread via MainContext.invoke_full returning False (one-shot, 0% spin).
        if not self._watcher_registered:
            self._register_with_watcher()
        with self._poll_lock:
            if self._poll_in_flight:
                return True
            self._poll_in_flight = True
        skip_gpu = self._is_menu_open()
        threading.Thread(target=self._poll_worker, args=(skip_gpu,), daemon=True).start()
        return True

    def _poll_worker(self, skip_gpu: bool) -> None:
        try:
            st = query_switcher_status()
            gpus = self.gpus if skip_gpu else query_gpu_telemetry()
            file_models = read_configured_models()
            # The running switcher's catalog is authoritative when it answers;
            # the file parse above is the cold-boot fallback / diff source.
            api_catalog = fetch_switcher_catalog() if st is not None else None

            def _apply() -> bool:
                try:
                    self._apply_state(st, gpus, file_models, api_catalog)
                except Exception:
                    pass
                return False

            GLib.MainContext.default().invoke_full(GLib.PRIORITY_DEFAULT, _apply)
        finally:
            with self._poll_lock:
                self._poll_in_flight = False

    def _refresh_sync(self) -> None:
        gpus = self.gpus if self._is_menu_open() else query_gpu_telemetry()
        st = query_switcher_status()
        api_catalog = fetch_switcher_catalog() if st is not None else None
        self._apply_state(st, gpus, read_configured_models(), api_catalog)

    def _check_thermal_alerts(self) -> tuple[str, str]:
        """Returns (alert_prefix, sni_status)."""
        if not self.gpus:
            return "", "Active"
        throttled = [g for g in self.gpus if g["throttled"]]
        max_temp = max(g["temp_c"] for g in self.gpus)
        now = time.monotonic()
        if throttled or max_temp >= CRIT_TEMP_C:
            if now - self.last_alert_ts >= ALERT_COOLDOWN_S:
                self.last_alert_ts = now
                detail = ", ".join(
                    f"GPU{g['index']} {g['temp_c']}°C {g['power_w']:.0f}W"
                    + (f" [{','.join(g['reasons'])}]" if g["reasons"] else "")
                    for g in self.gpus
                )
                send_desktop_alert("critical", "V100 Thermal / Throttle Alert", detail)
            return "🔥 THROTTLE " if throttled else "🔥 HOT ", "NeedsAttention"
        if max_temp >= WARN_TEMP_C:
            if now - self.last_alert_ts >= ALERT_COOLDOWN_S:
                self.last_alert_ts = now
                detail = ", ".join(f"GPU{g['index']} {g['temp_c']}°C {g['power_w']:.0f}W" for g in self.gpus)
                send_desktop_alert("normal", "V100 High Temperature Warning", detail)
            return "⚠ ", "Active"
        return "", "Active"

    def _is_menu_open(self) -> bool:
        if not self._open_menu_ids:
            return False
        if (time.monotonic() - self._menu_open_since) >= MENU_OPEN_SAFETY_TIMEOUT_S:
            self._open_menu_ids.clear()
            return False
        return True

    def _menu_signature(self) -> tuple:
        def _sig(items: list) -> tuple:
            out = []
            for mid, props, children in items:
                p_sig = tuple(sorted((k, v.unpack()) for k, v in props.items()))
                out.append((mid, p_sig, _sig(children)))
            return tuple(out)
        return _sig(self.menu_items)

    def _flush_menu_update(self, emit_signal: bool = True) -> bool:
        self._rebuild_menu()
        self._menu_dirty = False
        sig = self._menu_signature()
        if sig == self._last_menu_signature:
            return False
        self._last_menu_signature = sig
        self.revision += 1
        if emit_signal:
            self.bus.emit_signal(
                None,
                "/MenuBar",
                "com.canonical.dbusmenu",
                "LayoutUpdated",
                GLib.Variant("(ui)", (self.revision, 0)),
            )
        return True

    def _launch_webui_stack(self) -> None:
        env = os.environ.copy()
        env["WEBUI_PRELOAD"] = "none"
        TRAY_LAUNCH_LOG.parent.mkdir(parents=True, exist_ok=True)
        log_fh = open(TRAY_LAUNCH_LOG, "a", encoding="utf-8")
        try:
            subprocess.Popen(
                [LAUNCH_DESKTOP_SCRIPT],
                env=env,
                start_new_session=True,
                stdout=log_fh,
                stderr=subprocess.STDOUT,
            )
        finally:
            log_fh.close()

    def _schedule_refresh_from_thread(self) -> None:
        # Cross-thread path (worker threads spawned by menu clicks). GLib.idle_add
        # is only valid from the main thread; use the documented thread-safe
        # invoke_full into the main context instead.
        def _go() -> bool:
            try:
                self._refresh_sync()
            except Exception:
                pass
            return False  # one-shot, do not re-arm
        GLib.MainContext.default().invoke_full(GLib.PRIORITY_DEFAULT, _go)

    def _short_name(self, name: str | None) -> str:
        if not name:
            return "None"
        sn = self.short_names.get(name)
        if sn:
            return sn
        return f"{name[:12]}…{name[-7:]}" if len(name) > 20 else name

    def _display_name(self, model_id: str | None) -> str:
        if not model_id:
            return "None"
        return self.display_names.get(model_id, model_id)

    def _report_result(self, kind: str, ok: bool, message: str, success_note: str) -> None:
        """Surface every switcher action result: audit log always, notification too."""
        if ok:
            log_action(kind, "ok")
            send_desktop_alert("low", "V100 Switcher", success_note)
        else:
            log_action(kind, f"FAILED: {message}")
            send_desktop_alert("critical", "V100 Switcher action failed", message)

    def _post_load(self, model_id: str) -> None:
        ok, message = switcher_post("/models/load", {"model": model_id}, timeout=LOAD_POST_TIMEOUT_S)
        self._report_result(f"load {model_id}", ok, message, f"Loaded {self._display_name(model_id)}.")

    def _on_unload_clicked(self) -> None:
        """Flat unload action: native yes/no dialog first, POST only on 'yes'."""
        st = self.status_data or {}
        target = st.get("active_model")
        if not target:
            return
        with self._unload_lock:
            if self._unload_in_flight:
                return  # a confirmation dialog / unload is already running
            self._unload_in_flight = True
        try:
            display = self._display_name(target)
            if not self._confirm_unload(display):
                log_action(f"unload {target}", "cancelled at confirmation dialog")
                return
            ok, message = switcher_post("/models/unload", timeout=UNLOAD_POST_TIMEOUT_S)
            self._report_result("unload", ok, message, f"Unloaded {display}.")
        finally:
            with self._unload_lock:
                self._unload_in_flight = False
        self._schedule_refresh_from_thread()

    def _confirm_unload(self, display: str) -> bool:
        """Raise a native Ubuntu (zenity/GTK) yes/no modal in front of the screen.

        Returns True only on explicit confirmation. If the dialog cannot run
        (zenity missing/crashed), the unload is refused and the user is told —
        safety first for a production-model eviction.
        """
        try:
            proc = subprocess.run(
                [
                    "zenity",
                    "--question",
                    "--title=V100 Switcher — Unload Model",
                    "--text=Unload "
                    + display
                    + "? The production endpoint will go idle until another model is loaded.",
                    "--ok-label=Unload",
                    "--cancel-label=Cancel",
                    "--defaultcancel",
                ],
                capture_output=True,
                text=True,
                timeout=300,
            )
        except Exception as exc:
            send_desktop_alert(
                "critical",
                "V100 Unload confirmation unavailable",
                f"Could not raise the confirmation dialog ({exc}). Unload was NOT performed.",
            )
            log_action("unload", f"confirmation dialog failed: {exc}")
            return False
        return proc.returncode == 0

    def _on_select_model(self, model_id: str) -> None:
        if EJECT_PAUSE_FILE.exists():
            return
        with self._select_lock:
            if model_id in self._select_in_flight:
                return  # same model already loading/starting; ignore duplicate click
            self._select_in_flight.add(model_id)
        try:
            st = query_switcher_status()
            if st is not None:
                self._post_load(model_id)
                self._schedule_refresh_from_thread()
                return

            with self._launch_lock:
                # Re-check inside lock in case another click just started it.
                st = query_switcher_status()
                if st is not None:
                    self._post_load(model_id)
                    self._schedule_refresh_from_thread()
                    return

                self._starting_model = model_id
                self._schedule_refresh_from_thread()
                log_action(f"autostart {model_id}", "launching webui stack")
                send_desktop_alert(
                    "normal",
                    "Starting V100 Local Lab",
                    f"Launching Open WebUI and loading {self._display_name(model_id)}...",
                )
                try:
                    self._launch_webui_stack()
                except Exception as exc:
                    self._starting_model = None
                    log_action(f"autostart {model_id}", f"LAUNCH FAILED: {exc}")
                    send_desktop_alert("critical", "V100 Local Lab Launch Failed", str(exc))
                    self._schedule_refresh_from_thread()
                    return

                deadline = time.monotonic() + 30.0
                while time.monotonic() < deadline:
                    if query_switcher_status() is not None:
                        break
                    time.sleep(0.5)
                else:
                    self._starting_model = None
                    log_action(f"autostart {model_id}", "LAUNCH TIMEOUT (switcher silent for 30s)")
                    send_desktop_alert(
                        "critical",
                        "V100 Local Lab Launch Timeout",
                        f"Switcher (:8100) did not respond within 30s. See {TRAY_LAUNCH_LOG}",
                    )
                    self._schedule_refresh_from_thread()
                    return

                self._starting_model = None
                self._post_load(model_id)
                self._schedule_refresh_from_thread()
        finally:
            with self._select_lock:
                self._select_in_flight.discard(model_id)

    def _apply_state(
        self,
        st: dict[str, Any] | None,
        gpus: list[dict[str, Any]] | None,
        file_models: tuple[list[str], dict[str, dict[str, Any]]],
        api_catalog: list[dict[str, Any]] | None,
    ) -> bool:
        self.status_data = st
        if gpus is not None:
            self.gpus = gpus
            self._gpu_miss_count = 0
        elif EJECT_PAUSE_FILE.exists():
            self.gpus = None
            self._gpu_miss_count = 0
        else:
            self._gpu_miss_count += 1
            if self._gpu_miss_count >= 3:
                self.gpus = None
        ids, records = file_models
        if ids:
            self.models = ids
            self.file_records = records
        # Names/categories/contexts: file baseline, overlaid with the live
        # switcher catalog when it is up.
        display = {m: r["display"] for m, r in records.items()}
        shorts = {m: r["short"] for m, r in records.items() if r["short"]}
        categories = {m: r["category"] for m, r in records.items()}
        contexts = {m: r["context"] for m, r in records.items()}
        self.api_catalog = api_catalog
        if api_catalog is not None:
            for entry in api_catalog:
                mid = entry["id"]
                if entry.get("opencode_name"):
                    display[mid] = entry["opencode_name"]
                if entry.get("short_name"):
                    shorts[mid] = entry["short_name"]
                if entry.get("category"):
                    categories[mid] = entry["category"]
                if entry.get("context") is not None:
                    try:
                        contexts[mid] = int(entry["context"])
                    except (TypeError, ValueError):
                        pass
        self.display_names = display
        self.short_names = shorts
        self.model_categories = categories
        self.model_contexts = contexts

        alert_prefix, new_sni_status = self._check_thermal_alerts()
        if st is not None:
            rc = int(st.get("pin_reroute_count") or 0)
            if rc > self._last_reroute_count:
                self._last_reroute_count = rc
                now = time.monotonic()
                if now - self._last_reroute_alert_ts >= ALERT_COOLDOWN_S:
                    self._last_reroute_alert_ts = now
                    src = self._short_name(st.get("last_rerouted_from"))
                    dst = self._short_name(st.get("last_rerouted_to"))
                    send_desktop_alert(
                        "low",
                        "V100 Model Pin Active",
                        f"Kept {dst} loaded (rerouted request for {src}).",
                    )
            elif rc < self._last_reroute_count:
                self._last_reroute_count = rc
        new_label = self._format_label(alert_prefix)
        if new_sni_status != self.sni_status:
            self.sni_status = new_sni_status
            self.bus.emit_signal(
                None,
                "/StatusNotifierItem",
                "org.kde.StatusNotifierItem",
                "NewStatus",
                GLib.Variant("(s)", (self.sni_status,)),
            )
        if new_label != self.label:
            self.label = new_label
            self.bus.emit_signal(
                None,
                "/StatusNotifierItem",
                "org.kde.StatusNotifierItem",
                "XAyatanaNewLabel",
                GLib.Variant("(ss)", (self.label, "")),
            )
        if self._is_menu_open():
            self._menu_dirty = True
        else:
            self._flush_menu_update(emit_signal=True)
        return False

    def _is_pinned(self) -> bool:
        st = self.status_data
        if st is not None and "pin_active_model" in st:
            return bool(st["pin_active_model"])
        return read_pin_state_file()

    def _on_toggle_pin(self) -> None:
        new_val = not self._is_pinned()
        write_pin_state_file(new_val)
        if query_switcher_status() is not None:
            ok, message = switcher_post("/v1/switcher/pin", {"pinned": new_val}, timeout=PIN_POST_TIMEOUT_S)
            if not ok:
                log_action("pin", f"{new_val} FAILED: {message}")
                send_desktop_alert("critical", "V100 Switcher action failed", message)
            else:
                log_action("pin", str(new_val))
        else:
            log_action("pin", f"{new_val} (switcher down; file state persisted)")
        self._schedule_refresh_from_thread()

    def _format_label(self, alert_prefix: str = "") -> str:
        if EJECT_PAUSE_FILE.exists():
            return "V100: Ejecting..."
        st = self.status_data
        tp_str = ""
        if self.gpus:
            temps = "/".join(str(g["temp_c"]) for g in self.gpus)
            pwrs = "/".join(f"{g['power_w']:.0f}" for g in self.gpus)
            tp_str = f" | {temps}°C {pwrs}W"
        if st is None:
            if self._starting_model:
                return f"V100: {alert_prefix}Starting {self._short_name(self._starting_model)}...{tp_str}"
            return f"V100: {alert_prefix}Off{tp_str}"
        state = st.get("state", "idle")
        active = st.get("active_model")
        target = st.get("target_model")
        sim = "[Sim] " if st.get("gpu_b_reserved") else ""
        pin = "📌 " if st.get("pin_active_model") else ""
        if state == "loading" and target:
            el = int(st.get("elapsed_seconds") or 0)
            eta = int(st.get("eta_seconds") or 0)
            return f"V100: {alert_prefix}{sim}{pin}Loading {self._short_name(target)} ({el}/{eta}s){tp_str}"
        if active:
            return f"V100: {alert_prefix}{sim}{pin}{self._short_name(active)}{tp_str}"
        return f"V100: {alert_prefix}{sim}{pin}Idle{tp_str}"

    def _rebuild_menu(self) -> None:
        self.menu_actions.clear()
        items: list[tuple[int, dict[str, GLib.Variant], list]] = []
        next_id = 1

        def add_item(
            label: str,
            enabled: bool = True,
            cb: Any = None,
            children: list | None = None,
            extra_props: dict[str, GLib.Variant] | None = None,
        ) -> int:
            nonlocal next_id
            mid = next_id
            next_id += 1
            props: dict[str, GLib.Variant] = {
                "label": GLib.Variant("s", label),
                "enabled": GLib.Variant("b", enabled),
                "visible": GLib.Variant("b", True),
            }
            if children is not None:
                props["children-display"] = GLib.Variant("s", "submenu")
            if extra_props:
                props.update(extra_props)
            if cb is not None:
                self.menu_actions[mid] = cb
            items.append((mid, props, children or []))
            return mid

        def add_sep() -> None:
            nonlocal next_id
            mid = next_id
            next_id += 1
            items.append((mid, {"type": GLib.Variant("s", "separator"), "visible": GLib.Variant("b", True)}, []))

        st = self.status_data
        if st is None:
            add_item("Switcher (:8100): Stopped", enabled=False)
        else:
            active_id = st.get("active_model")
            active = self._display_name(active_id) if active_id else "None (Idle)"
            state = st.get("state", "idle")
            if state == "loading":
                active = f"Loading {self._display_name(st.get('target_model'))} ({int(st.get('elapsed_seconds') or 0)}s)"
            add_item(f"Loaded: {active}", enabled=False)
            if st.get("gpu_b_reserved"):
                add_item("GPU_B Reserved (Simulation Active)", enabled=False)
        if self.gpus:
            for g in self.gpus:
                slot = "GPU_A" if g["index"] == 0 else f"GPU_{chr(65 + g['index'])}"
                flag = f" [⚠ {','.join(g['reasons'])}]" if g["throttled"] else " [OK]"
                add_item(
                    f"{slot}: {g['temp_c']}°C | {g['power_w']:.0f}W | {g['mem_mib']/1024:.1f} GiB{flag}",
                    enabled=False,
                )

        add_sep()

        # Model catalog: the live switcher's /v1/models is the single source of
        # truth when it is up. The config file serves cold boot (auto-start path)
        # and is diffed against the API: models present in the file but not in
        # the running catalog are shown dimmed as "awaiting switcher restart"
        # instead of being silently offered as loadable.
        # Models are grouped under high-level category rows (Qwen4, Inkling,
        # Other...); inside each category they are sorted by context length,
        # shortest first.
        gpu_b_reserved = bool((st or {}).get("gpu_b_reserved"))
        active_id = (st or {}).get("active_model")
        can_select = (not EJECT_PAUSE_FILE.exists()) and bool(self.models or self.api_catalog)

        def _category_of(model_id: str) -> str:
            cat = self.model_categories.get(model_id, "")
            if cat:
                return cat
            if model_id.startswith("Qwen4"):
                return "Qwen4"
            if model_id.startswith("Inkling"):
                return "Inkling"
            return "Other"

        # (model_id, name, enabled, note, category, context)
        entries: list[tuple[str, str, bool, str, str, int]] = []
        if self.api_catalog is not None:
            api_ids = {entry["id"] for entry in self.api_catalog}
            for entry in self.api_catalog:
                model_id = entry["id"]
                requires = entry.get("requires_gpu_b")
                if requires is None:
                    # Older switcher without the explicit field: mirror its
                    # heuristic from the file command; unknowns are gated.
                    cmd = self.file_records.get(model_id, {}).get("command", [])
                    requires = _command_uses_gpu_b(cmd) if model_id in self.file_records else True
                blocked = gpu_b_reserved and bool(requires)
                entries.append(
                    (
                        model_id,
                        entry["opencode_name"],
                        can_select and not blocked,
                        "GPU_B reserved by simulation" if blocked else "",
                        _category_of(model_id),
                        self.model_contexts.get(model_id, 0),
                    )
                )
            for model_id in self.models:
                if model_id not in api_ids:
                    entries.append(
                        (
                            model_id,
                            self._display_name(model_id),
                            False,
                            "awaiting switcher restart",
                            _category_of(model_id),
                            self.model_contexts.get(model_id, 0),
                        )
                    )
        else:
            for model_id in self.models:
                entries.append(
                    (
                        model_id,
                        self._display_name(model_id),
                        can_select,
                        "",
                        _category_of(model_id),
                        self.model_contexts.get(model_id, 0),
                    )
                )

        # Category rows in first-appearance order; "Other" always last.
        cat_order: list[str] = []
        for entry in entries:
            if entry[4] not in cat_order:
                cat_order.append(entry[4])
        cat_order.sort(key=lambda c: c == "Other")

        sub: list[tuple[int, dict[str, GLib.Variant], list]] = []
        for cat in cat_order:
            cat_entries = [e for e in entries if e[4] == cat]
            cat_entries.sort(key=lambda e: (e[5], e[1]))  # shortest context first
            model_items: list[tuple[int, dict[str, GLib.Variant], list]] = []
            for model_id, name, enabled, note, _cat, _ctx in cat_entries:
                item_id = next_id
                next_id += 1
                prefix = "● " if model_id == active_id else "   "
                label = f"{prefix}{name}" + (f" — {note}" if note else "")
                model_items.append(
                    (
                        item_id,
                        {
                            "label": GLib.Variant("s", label),
                            "enabled": GLib.Variant("b", enabled),
                            "visible": GLib.Variant("b", True),
                        },
                        [],
                    )
                )
                self.menu_actions[item_id] = (lambda mid=model_id: threading.Thread(
                    target=self._on_select_model, args=(mid,), daemon=True
                ).start())
            cat_item_id = next_id
            next_id += 1
            sub.append(
                (
                    cat_item_id,
                    {
                        "label": GLib.Variant("s", cat),
                        "enabled": GLib.Variant("b", can_select),
                        "visible": GLib.Variant("b", True),
                        "children-display": GLib.Variant("s", "submenu"),
                    },
                    model_items,
                )
            )
        submenu_label = "Load / Switch Model" if st is not None else "Load / Switch Model (Auto-Starts WebUI)"
        add_item(submenu_label, enabled=can_select, children=sub)

        # Unload is a flat item; the destructive step is gated behind a native
        # Ubuntu (zenity/GTK) yes/no dialog raised in front of the screen.
        unload_target = (st or {}).get("active_model")
        add_item(
            "Unload Current Model",
            enabled=bool(unload_target),
            cb=lambda: threading.Thread(target=self._on_unload_clicked, daemon=True).start(),
        )

        # Pin: the check state is a native dbusmenu ornament (toggle-type), so
        # the label text stays perfectly aligned in both states.
        pinned = self._is_pinned()
        pin_label = (
            "Pin Active Model (Manual Switch Only)" if pinned else "Pin Active Model (Auto-Switch Enabled)"
        )
        add_item(
            pin_label,
            enabled=True,
            cb=lambda: threading.Thread(target=self._on_toggle_pin, daemon=True).start(),
            extra_props={
                "toggle-type": GLib.Variant("s", "checkmark"),
                "toggle-state": GLib.Variant("i", 1 if pinned else 0),
            },
        )
        add_sep()
        add_item(
            "Open / Start V100 Local Lab (Open WebUI)",
            cb=lambda: subprocess.Popen(
                [f"{Path.home()}/v100-llm/webui/bin/launch-desktop.sh"],
                start_new_session=True,
                stdout=subprocess.DEVNULL,
                stderr=subprocess.DEVNULL,
            ),
        )
        add_item(
            "Safe Eject V100 GPUs",
            cb=lambda: subprocess.Popen(
                [
                    "gnome-terminal",
                    "--title=Dual Tesla V100 — Safe Thunderbolt Eject",
                    "--",
                    f"{Path.home()}/v100-llm/bin/v100-safe-eject-desktop.sh",
                ],
                start_new_session=True,
                stdout=subprocess.DEVNULL,
                stderr=subprocess.DEVNULL,
            ),
        )
        add_sep()
        add_item("Quit V100 Indicator", cb=lambda: self.loop.quit())

        self.menu_items = items

    def _sni_get_prop(self, _conn, _sender, _path, _iface, prop: str) -> GLib.Variant | None:
        props = {
            "Category": GLib.Variant("s", "Hardware"),
            "Id": GLib.Variant("s", "v100-local-switcher"),
            "Title": GLib.Variant("s", "Dual V100 Switcher"),
            "Status": GLib.Variant("s", self.sni_status),
            "IconName": GLib.Variant("s", "v100-indicator"),
            "IconThemePath": GLib.Variant("s", f"{Path.home()}/.local/share/icons"),
            "Menu": GLib.Variant("o", "/MenuBar"),
            "ItemIsMenu": GLib.Variant("b", True),
            "XAyatanaLabel": GLib.Variant("s", self.label),
            "XAyatanaLabelGuide": GLib.Variant("s", "Dual V100 Switcher: live model, GPU telemetry, and load/unload/pin controls"),
        }
        return props.get(prop)

    def _sni_call(self, _conn, _sender, _path, _iface, method: str, _params, inv) -> None:
        inv.return_value(None)

    def _menu_get_prop(self, _conn, _sender, _path, _iface, prop: str) -> GLib.Variant | None:
        if prop == "Version":
            return GLib.Variant("u", 3)
        if prop == "TextDirection":
            return GLib.Variant("s", "ltr")
        if prop == "Status":
            return GLib.Variant("s", "normal")
        if prop == "IconThemePath":
            return GLib.Variant("as", [f"{Path.home()}/.local/share/icons"])
        return None

    def _build_layout_variant(self, item_id: int, props: dict[str, GLib.Variant], children: list) -> GLib.Variant:
        child_vars = [self._build_layout_variant(cid, cprops, cch) for cid, cprops, cch in children]
        return GLib.Variant("(ia{sv}av)", (item_id, props, child_vars))

    def _menu_call(self, _conn, _sender, _path, _iface, method: str, params, inv) -> None:
        if method == "GetLayout":
            root = self._build_layout_variant(
                0, {"children-display": GLib.Variant("s", "submenu")}, self.menu_items
            )
            inv.return_value(GLib.Variant.new_tuple(GLib.Variant("u", self.revision), root))
        elif method == "GetGroupProperties":
            ids = set(params.unpack()[0])
            out = []
            for mid, props, ch in self.menu_items:
                if mid in ids:
                    out.append((mid, props))
                for cid, cprops, _ in ch:
                    if cid in ids:
                        out.append((cid, cprops))
            inv.return_value(GLib.Variant("(a(ia{sv}))", (out,)))
        elif method == "GetProperty":
            inv.return_value(GLib.Variant("(v)", (GLib.Variant("s", ""),)))
        elif method == "AboutToShow":
            mid = params.unpack()[0]
            if mid in self._open_menu_ids:
                self._menu_open_since = time.monotonic()
            need_update = False
            if mid == 0 and self._menu_dirty:
                need_update = self._flush_menu_update(emit_signal=False)
            inv.return_value(GLib.Variant("(b)", (need_update,)))
        elif method == "Event":
            mid, ev_id, _data, _ts = params.unpack()
            if ev_id == "opened":
                self._open_menu_ids.add(mid)
                self._menu_open_since = time.monotonic()
            elif ev_id == "closed":
                if mid == 0:
                    self._open_menu_ids.clear()
                else:
                    self._open_menu_ids.discard(mid)
                if not self._open_menu_ids and self._menu_dirty:
                    self._flush_menu_update(emit_signal=True)
            elif ev_id == "clicked":
                self._open_menu_ids.clear()
                if mid in self.menu_actions:
                    try:
                        self.menu_actions[mid]()
                    except Exception:
                        pass
                    GLib.timeout_add(500, lambda: (self._schedule_refresh(), False)[1])
            inv.return_value(None)
        else:
            inv.return_value(None)


def main() -> None:
    RUNTIME_DIR.mkdir(parents=True, exist_ok=True)
    lock_fh = open(INSTANCE_LOCK_FILE, "a+", encoding="utf-8")
    try:
        fcntl.flock(lock_fh.fileno(), fcntl.LOCK_EX | fcntl.LOCK_NB)
    except OSError:
        print("Another v100-tray-indicator instance is already running; exiting.", flush=True)
        return
    lock_fh.seek(0)
    lock_fh.truncate()
    lock_fh.write(f"{os.getpid()}\n")
    lock_fh.flush()

    os.environ.setdefault("DBUS_SESSION_BUS_ADDRESS", f"unix:path=/run/user/{os.getuid()}/bus")
    bus = Gio.bus_get_sync(Gio.BusType.SESSION, None)
    loop = GLib.MainLoop()
    _ind = V100Indicator(bus, loop)
    loop.run()


if __name__ == "__main__":
    main()
