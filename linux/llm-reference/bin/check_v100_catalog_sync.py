#!/usr/bin/env python3
"""Single-source-of-truth validator & sync tool for Dual-V100 model catalogs.

Source of truth: ~/v100-llm/webui/conf/switcher_models.json
Synced target  : ~/.config/opencode/opencode.json (providers.v100-local.models)

Usage:
  check_v100_catalog_sync.py          # Read-only drift & invariant check
  check_v100_catalog_sync.py --sync   # Regenerate opencode.json models from switcher_models.json
"""
from __future__ import annotations

import argparse
import json
import shutil
import time
from pathlib import Path
from typing import Any

SW_PATH = Path(f"{Path.home()}/v100-llm/webui/conf/switcher_models.json")
OC_PATH = Path(f"{Path.home()}/.config/opencode/opencode.json")
OC_BACKUPS = OC_PATH.parent / "backups"
PIN_PATH = Path(f"{Path.home()}/v100-llm/webui/data/.switcher_pin_active")


def _build_opencode_models(sw_models: dict[str, Any]) -> dict[str, Any]:
    out: dict[str, Any] = {}
    for mid, cfg in sw_models.items():
        oc_meta = cfg.get("opencode") or {}
        meta = cfg.get("meta") or {}
        ctx = int(meta.get("context_length") or 32768)
        out_lim = int(oc_meta.get("output_limit") or 8192)
        entry: dict[str, Any] = {
            "name": oc_meta.get("name") or cfg.get("description") or mid,
            "limit": {
                "context": ctx,
                "output": out_lim,
            },
        }
        for extra in ("compatibility", "capabilities", "variants"):
            if extra in oc_meta:
                entry[extra] = oc_meta[extra]
        out[mid] = entry
    return out


def sync_opencode(sw_models: dict[str, Any]) -> None:
    oc = json.loads(OC_PATH.read_text(encoding="utf-8"))
    OC_BACKUPS.mkdir(parents=True, exist_ok=True)
    ts = time.strftime("%Y%m%dT%H%M%SZ", time.gmtime())
    shutil.copy2(OC_PATH, OC_BACKUPS / f"opencode.json.pre-sync-{ts}")

    # Never write a hardcoded root "model" (overrides OpenCode UI picker on new chat/compaction)
    oc.pop("model", None)
    prov_root = oc.get("providers") if "providers" in oc else oc.setdefault("providers", {})
    v100_prov = prov_root.setdefault("v100-local", {})
    v100_prov["models"] = _build_opencode_models(sw_models)

    OC_PATH.write_text(json.dumps(oc, indent=2, ensure_ascii=False) + "\n", encoding="utf-8")
    OC_PATH.chmod(0o600)
    print(f"SYNCED opencode.json ({len(v100_prov['models'])} models) from {SW_PATH.name}")


def main() -> int:
    parser = argparse.ArgumentParser(description="Validate or sync Dual-V100 model catalogs")
    parser.add_argument("--sync", action="store_true", help="Regenerate opencode.json models from switcher_models.json")
    args = parser.parse_args()

    sw = json.loads(SW_PATH.read_text(encoding="utf-8"))
    sw_models: dict[str, Any] = sw.get("models") or {}

    if args.sync:
        sync_opencode(sw_models)

    oc = json.loads(OC_PATH.read_text(encoding="utf-8"))
    issues: list[str] = []
    warnings: list[str] = []

    oc_prov = (oc.get("providers") or oc.get("provider") or {}).get("v100-local") or {}
    oc_models = oc_prov.get("models") or {}

    if "model" in oc:
        issues.append(f"opencode.json has hardcoded root 'model': {oc['model']!r} (can override UI picker on new chat/compaction)")

    sw_ids = set(sw_models.keys())
    oc_ids = set(oc_models.keys())
    for missing in sorted(sw_ids - oc_ids):
        warnings.append(f"Model in switcher_models.json missing from opencode.json: {missing}")
    for extra in sorted(oc_ids - sw_ids):
        issues.append(f"Model in opencode.json not found in switcher_models.json: {extra}")

    seen_shorts: dict[str, str] = {}
    for mid, cfg in sw_models.items():
        short = cfg.get("short_name")
        if not short:
            warnings.append(f"Missing 'short_name' in switcher_models.json for {mid}")
        else:
            if short in seen_shorts:
                issues.append(f"Duplicate short_name {short!r} for {mid} and {seen_shorts[short]}")
            seen_shorts[short] = mid

        if cfg.get("backend_type") == "1cat" and (cfg.get("max_concurrency") or 1) < 2:
            warnings.append(f"1Cat model {mid} has max_concurrency={cfg.get('max_concurrency')} (<2)")

        if mid in oc_models:
            sw_ctx = (cfg.get("meta") or {}).get("context_length")
            oc_ctx = (oc_models[mid].get("limit") or {}).get("context")
            if sw_ctx and oc_ctx and int(sw_ctx) != int(oc_ctx):
                warnings.append(f"Context mismatch for {mid}: switcher={sw_ctx}, opencode={oc_ctx}")

    pin_state = "default(True)"
    if PIN_PATH.exists():
        pin_state = PIN_PATH.read_text(encoding="utf-8").strip()

    print(f"Models: switcher={len(sw_models)}, opencode={len(oc_models)} | pin_file={pin_state}")
    for w in warnings:
        print(f"  WARN: {w}")
    for i in issues:
        print(f"  FAIL: {i}")
    if not issues:
        print("CATALOG_SYNC_OK (0 hard issues)")
        return 0
    return 1


if __name__ == "__main__":
    raise SystemExit(main())
