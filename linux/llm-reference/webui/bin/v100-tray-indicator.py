#!/usr/bin/env python3
"""Zero-dependency Ubuntu GNOME top-bar indicator for Dual V100 Switcher (:8100).

Registers natively with org.kde.StatusNotifierWatcher (ubuntu-appindicators)
and implements com.canonical.dbusmenu so you can see live loaded model, ETA,
GPU VRAM, and gpu_b_reserved status and one-click Load / Switch / Unload from
the Ubuntu top bar across both Open WebUI and OpenCode.
"""

from __future__ import annotations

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
API_KEY_PATH = Path.home() / "v100-llm/webui/data/.switcher_api_key"
MODELS_JSON_PATH = Path.home() / "v100-llm/webui/conf/switcher_models.json"
ICON_PATH = str(Path.home() / ".local/share/icons/v100-indicator.svg")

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


def short_model_name(name: str | None) -> str:
    if not name:
        return "None"
    mapping = {
        "Inkling-2-Mini-NVFP4-256K": "Inkling-256K",
        "Inkling-2-Mini-NVFP4-1M": "Inkling-1M",
        "Inkling-2-Mini-Q8_0": "Inkling-Q8",
        "Qwen3.8-27B-NVFP4": "Qwen3.8-27B",
        "Qwen2.5-7B-Instruct-Q4_K_M": "Qwen2.5-7B",
        "Qwen2.5-7B-Instruct-Q8_0": "Qwen2.5-7B-Q8",
        "Qwen2.5-7B-Instruct-F16": "Qwen2.5-7B-F16",
        "Big-Tiger-Gemma-27B-v3-Q6_K_L": "Gemma-27B",
    }
    return mapping.get(name, name[:20])


def read_api_key() -> str:
    try:
        return API_KEY_PATH.read_text().strip()
    except OSError:
        return ""


def read_configured_models() -> list[str]:
    try:
        data = json.loads(MODELS_JSON_PATH.read_text())
        return list((data.get("models") or {}).keys())
    except Exception:
        return []


WARN_TEMP_C = 78
CRIT_TEMP_C = 85
ALERT_COOLDOWN_S = 60.0
EJECT_PAUSE_FILE = Path("/tmp/v100-eject-in-progress")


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
            timeout=2.0,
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
        with urllib.request.urlopen(req, timeout=400.0) as resp:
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
        threading.Thread(target=self._poll_worker, daemon=True).start()
        return True

    def _poll_worker(self) -> None:
        st = query_switcher_status()
        gpus = query_gpu_telemetry()
        models = read_configured_models()
        GLib.idle_add(self._apply_state, st, gpus, models)

    def _refresh_sync(self) -> None:
        self._apply_state(query_switcher_status(), query_gpu_telemetry(), read_configured_models())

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

    def _apply_state(
        self, st: dict[str, Any] | None, gpus: list[dict[str, Any]] | None, models: list[str]
    ) -> bool:
        self.status_data = st
        self.gpus = gpus
        if models:
            self.models = models

        alert_prefix, new_sni_status = self._check_thermal_alerts()
        new_label = self._format_label(alert_prefix)
        self._rebuild_menu()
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
        self.revision += 1
        self.bus.emit_signal(
            None,
            "/MenuBar",
            "com.canonical.dbusmenu",
            "LayoutUpdated",
            GLib.Variant("(ui)", (self.revision, 0)),
        )
        return False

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

        # Quick Load / Switch submenu
        sub: list[tuple[int, dict[str, GLib.Variant], list]] = []
        active_id = (st or {}).get("active_model")
        for m in self.models:
            mid = next_id
            next_id += 1
            prefix = "● " if m == active_id else "   "
            props = {
                "label": GLib.Variant("s", f"{prefix}{m}"),
                "enabled": GLib.Variant("b", st is not None),
                "visible": GLib.Variant("b", True),
            }
            self.menu_actions[mid] = (lambda model_id=m: threading.Thread(
                target=switcher_post, args=("/models/load", {"model": model_id}), daemon=True
            ).start())
            sub.append((mid, props, []))
        add_item("Load / Switch Model", enabled=(st is not None), children=sub)

        add_item(
            "Unload Current Model",
            enabled=(st is not None and bool(st.get("active_model"))),
            cb=lambda: threading.Thread(target=switcher_post, args=("/models/unload",), daemon=True).start(),
        )
        add_sep()
        add_item(
            "Open / Start V100 Local Lab (Open WebUI)",
            cb=lambda: subprocess.Popen(
                [str(Path.home() / "v100-llm/webui/bin/launch-desktop.sh")],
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
                    str(Path.home() / "v100-llm/bin/v100-safe-eject-desktop.sh"),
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
            "IconThemePath": GLib.Variant("s", str(Path.home() / ".local/share/icons")),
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
            return GLib.Variant("as", [str(Path.home() / ".local/share/icons")])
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
            inv.return_value(GLib.Variant("(b)", (False,)))
        elif method == "Event":
            mid, ev_id, _data, _ts = params.unpack()
            if ev_id == "clicked" and mid in self.menu_actions:
                try:
                    self.menu_actions[mid]()
                except Exception:
                    pass
                GLib.timeout_add(500, lambda: (self._schedule_refresh(), False)[1])
            inv.return_value(None)
        else:
            inv.return_value(None)


def main() -> None:
    os.environ.setdefault("DBUS_SESSION_BUS_ADDRESS", f"unix:path=/run/user/{os.getuid()}/bus")
    bus = Gio.bus_get_sync(Gio.BusType.SESSION, None)
    loop = GLib.MainLoop()
    _ind = V100Indicator(bus, loop)
    loop.run()


if __name__ == "__main__":
    main()
