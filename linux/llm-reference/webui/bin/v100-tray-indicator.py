#!/usr/bin/env python3
"""Zero-dependency Ubuntu GNOME top-bar indicator for Dual V100 Switcher (:8100).

Registers natively with org.kde.StatusNotifierWatcher (ubuntu-appindicators)
and implements com.canonical.dbusmenu so you can see live loaded model, ETA,
GPU VRAM, and gpu_b_reserved status and one-click Load / Switch / Unload from
the Ubuntu top bar across both Open WebUI and OpenCode.

Design note: refresh is a single 1 s GLib tick that runs synchronously on the
main loop (state query + nvidia-smi subprocess + label update). The previous
worker-thread + GLib.idle_add dispatch churned the main thread to ~100% CPU
- do not reintroduce cross-thread idle dispatch.
"""

from __future__ import annotations

import fcntl
import json
import os
import subprocess
import threading
import time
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


_SHORT_NAMES_CACHE: dict[str, str] = {}


def short_model_name(name: str | None) -> str:
    if not name:
        return "None"
    if name in _SHORT_NAMES_CACHE:
        return _SHORT_NAMES_CACHE[name]
    return f"{name[:12]}…{name[-7:]}" if len(name) > 20 else name


def read_api_key() -> str:
    try:
        return API_KEY_PATH.read_text().strip()
    except OSError:
        return ""


def read_configured_models() -> list[str]:
    try:
        data = json.loads(MODELS_JSON_PATH.read_text())
        models = data.get("models") or {}
        _SHORT_NAMES_CACHE.clear()
        for mid, cfg in models.items():
            sn = (cfg or {}).get("short_name")
            if isinstance(sn, str) and sn.strip():
                _SHORT_NAMES_CACHE[mid] = sn.strip()
        return list(models.keys())
    except Exception:
        return []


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


def switcher_post(path: str, payload: dict[str, Any] | None = None) -> None:
    key = read_api_key()
    headers = {"Authorization": f"Bearer {key}"} if key else {}
    data = None
    if payload is not None:
        headers["Content-Type"] = "application/json"
        data = json.dumps(payload).encode("utf-8")
    req = urllib.request.Request(f"{SWITCHER_URL}{path}", data=data, headers=headers, method="POST")
    try:
        with urllib.request.urlopen(req, timeout=780.0) as resp:
            resp.read()
    except Exception:
        pass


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
        self.models: list[str] = read_configured_models()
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
        try:
            self.bus.call_sync(
                "org.kde.StatusNotifierWatcher",
                "/StatusNotifierWatcher",
                "org.kde.StatusNotifierWatcher",
                "RegisterStatusNotifierItem",
                GLib.Variant("(s)", (self.unique_name,)),
                None,
                Gio.DBusCallFlags.NONE,
                -1,
                None,
            )
        except Exception as exc:
            print(f"Watcher registration warning: {exc}", flush=True)

    def _schedule_refresh(self) -> bool:
        # Non-blocking single-flight background poll so 2-3s nvidia-smi TB3 calls
        # never block D-Bus menu responses. Results are handed back to the main
        # thread via MainContext.invoke_full returning False (one-shot, 0% spin).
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
            models = read_configured_models()

            def _apply() -> bool:
                try:
                    self._apply_state(st, gpus, models)
                except Exception:
                    pass
                return False

            GLib.MainContext.default().invoke_full(GLib.PRIORITY_DEFAULT, _apply)
        finally:
            with self._poll_lock:
                self._poll_in_flight = False

    def _refresh_sync(self) -> None:
        gpus = self.gpus if self._is_menu_open() else query_gpu_telemetry()
        self._apply_state(query_switcher_status(), gpus, read_configured_models())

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

    def _on_select_model(self, model_id: str) -> None:
        if EJECT_PAUSE_FILE.exists():
            return
        st = query_switcher_status()
        if st is not None:
            switcher_post("/models/load", {"model": model_id})
            self._schedule_refresh_from_thread()
            return

        with self._launch_lock:
            # Re-check inside lock in case another click just started it.
            st = query_switcher_status()
            if st is not None:
                switcher_post("/models/load", {"model": model_id})
                self._schedule_refresh_from_thread()
                return

            self._starting_model = model_id
            self._schedule_refresh_from_thread()
            send_desktop_alert(
                "normal",
                "Starting V100 Local Lab",
                f"Launching Open WebUI and loading {model_id}...",
            )
            try:
                self._launch_webui_stack()
            except Exception as exc:
                self._starting_model = None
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
                send_desktop_alert(
                    "critical",
                    "V100 Local Lab Launch Timeout",
                    f"Switcher (:8100) did not respond within 30s. See {TRAY_LAUNCH_LOG}",
                )
                self._schedule_refresh_from_thread()
                return

            self._starting_model = None
            switcher_post("/models/load", {"model": model_id})
            self._schedule_refresh_from_thread()

    def _apply_state(
        self, st: dict[str, Any] | None, gpus: list[dict[str, Any]] | None, models: list[str]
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
        if models:
            self.models = models

        alert_prefix, new_sni_status = self._check_thermal_alerts()
        if st is not None:
            rc = int(st.get("pin_reroute_count") or 0)
            if rc > self._last_reroute_count:
                self._last_reroute_count = rc
                now = time.monotonic()
                if now - self._last_reroute_alert_ts >= ALERT_COOLDOWN_S:
                    self._last_reroute_alert_ts = now
                    src = short_model_name(st.get("last_rerouted_from"))
                    dst = short_model_name(st.get("last_rerouted_to"))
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
            switcher_post("/v1/switcher/pin", {"pinned": new_val})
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
                return f"V100: {alert_prefix}Starting {short_model_name(self._starting_model)}...{tp_str}"
            return f"V100: {alert_prefix}Off{tp_str}"
        state = st.get("state", "idle")
        active = st.get("active_model")
        target = st.get("target_model")
        sim = "[Sim] " if st.get("gpu_b_reserved") else ""
        if state == "loading" and target:
            el = int(st.get("elapsed_seconds") or 0)
            eta = int(st.get("eta_seconds") or 0)
            return f"V100: {alert_prefix}{sim}Loading {short_model_name(target)} ({el}/{eta}s){tp_str}"
        if active:
            return f"V100: {alert_prefix}{sim}{short_model_name(active)}{tp_str}"
        return f"V100: {alert_prefix}{sim}Idle{tp_str}"

    def _rebuild_menu(self) -> None:
        self.menu_actions.clear()
        items: list[tuple[int, dict[str, GLib.Variant], list]] = []
        next_id = 1

        def add_item(label: str, enabled: bool = True, cb: Any = None, children: list | None = None) -> int:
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
            active = st.get("active_model") or "None (Idle)"
            state = st.get("state", "idle")
            if state == "loading":
                active = f"Loading {st.get('target_model')} ({int(st.get('elapsed_seconds') or 0)}s)"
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

        # Quick Load / Switch submenu (always enabled, even on cold boot before WebUI starts)
        sub: list[tuple[int, dict[str, GLib.Variant], list]] = []
        active_id = (st or {}).get("active_model")
        can_select = (not EJECT_PAUSE_FILE.exists()) and bool(self.models)
        for m in self.models:
            mid = next_id
            next_id += 1
            prefix = "● " if m == active_id else "   "
            props = {
                "label": GLib.Variant("s", f"{prefix}{m}"),
                "enabled": GLib.Variant("b", can_select),
                "visible": GLib.Variant("b", True),
            }
            self.menu_actions[mid] = (lambda model_id=m: threading.Thread(
                target=self._on_select_model, args=(model_id,), daemon=True
            ).start())
            sub.append((mid, props, []))
        submenu_label = "Load / Switch Model" if st is not None else "Load / Switch Model (Auto-Starts WebUI)"
        add_item(submenu_label, enabled=can_select, children=sub)

        add_item(
            "Unload Current Model",
            enabled=(st is not None and bool(st.get("active_model"))),
            cb=lambda: threading.Thread(target=switcher_post, args=("/models/unload",), daemon=True).start(),
        )
        pinned = self._is_pinned()
        pin_label = (
            "✓ Pin Active Model (Manual Switch Only)"
            if pinned
            else "   Pin Active Model (Auto-Switch Enabled)"
        )
        add_item(
            pin_label,
            enabled=True,
            cb=lambda: threading.Thread(target=self._on_toggle_pin, daemon=True).start(),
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
            "XAyatanaLabelGuide": GLib.Variant("s", "V100: Loading Inkling-256K (99/99s)"),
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
