#!/usr/bin/env python3
"""Non-blocking, bounded, read-only prefix-cache structural diff telemetry for model_switcher.py.

Never mutates wire payloads, never logs raw prompts/code/images/tool arguments,
and drops diagnostic work rather than delaying inference under load.
"""
from __future__ import annotations

import asyncio
import hashlib
import json
import logging
import os
import time
import uuid
from collections import OrderedDict
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any

try:
    import orjson as _orjson
except ImportError:  # pragma: no cover
    _orjson = None

log = logging.getLogger("switcher.prefix_telemetry")

TELEMETRY_LOG_PATH = os.environ.get(
    "V100_SWITCHER_PREFIX_TELEMETRY_LOG",
    f"{Path.home()}/v100-llm/webui/logs/prefix-cache-telemetry.jsonl",
)
MAX_QUEUE_ITEMS = 16
MAX_QUEUE_BYTES = 24 * 1024 * 1024  # 24 MiB total queued raw_body cap
LRU_MAX_ENTRIES = 16
LRU_TTL_SECONDS = 1800.0
PRUNE_MARKER = "[Old tool result content cleared]"


def _loads(raw: bytes) -> Any:
    if _orjson is not None:
        return _orjson.loads(raw)
    return json.loads(raw.decode("utf-8", errors="replace"))


def _sha16(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()[:16]


def _canonical_bytes(obj: Any) -> bytes:
    if _orjson is not None:
        return _orjson.dumps(obj, option=_orjson.OPT_SORT_KEYS)
    return json.dumps(obj, sort_keys=True, separators=(",", ":"), ensure_ascii=False).encode("utf-8")


def _hash_content_part(part: Any) -> tuple[str, bool, bool]:
    """Return (digest, has_prune_marker, has_image)."""
    if isinstance(part, str):
        return _sha16(part.encode("utf-8", errors="replace")), (PRUNE_MARKER in part), False
    if isinstance(part, dict):
        ptype = part.get("type", "")
        if ptype == "image_url":
            img = part.get("image_url")
            url = img.get("url", "") if isinstance(img, dict) else str(img)
            if isinstance(url, str) and url.startswith("data:"):
                # Full digest of inline image payload (never sample only ends!)
                return f"img_inline:{_sha16(url.encode('utf-8', errors='replace'))}", False, True
            return f"img_url_ref:{_sha16(str(url).encode('utf-8', errors='replace'))}", False, True
        if ptype == "text":
            txt = str(part.get("text", ""))
            return _sha16(txt.encode("utf-8", errors="replace")), (PRUNE_MARKER in txt), False
        b = _canonical_bytes(part)
        return _sha16(b), (PRUNE_MARKER.encode("utf-8") in b), False
    b = _canonical_bytes(part)
    return _sha16(b), (PRUNE_MARKER.encode("utf-8") in b), False


def _hash_message(msg: dict[str, Any]) -> tuple[str, str, int, bool, bool]:
    """Return (role, digest, approx_chars, has_prune_marker, has_image)."""
    role = str(msg.get("role", ""))
    content = msg.get("content")
    has_prune = False
    has_img = False
    h = hashlib.sha256()
    h.update(role.encode("utf-8"))
    h.update(b"\x00")
    approx_chars = 0
    if isinstance(content, str):
        b = content.encode("utf-8", errors="replace")
        h.update(b)
        approx_chars += len(content)
        if PRUNE_MARKER in content:
            has_prune = True
    elif isinstance(content, list):
        for part in content:
            pd, hp, hi = _hash_content_part(part)
            h.update(pd.encode("ascii"))
            h.update(b"|")
            has_prune = has_prune or hp
            has_img = has_img or hi
            if isinstance(part, dict) and isinstance(part.get("text"), str):
                approx_chars += len(part["text"])
    elif content is not None:
        b = _canonical_bytes(content)
        h.update(b)
        approx_chars += len(b)

    # Include tool_calls / tool_call_id / reasoning_content if present in message
    for extra_key in ("tool_calls", "tool_call_id", "name", "reasoning_content", "reasoning"):
        if extra_key in msg and msg[extra_key] is not None:
            eb = _canonical_bytes(msg[extra_key])
            h.update(b"\x1f")
            h.update(extra_key.encode("ascii"))
            h.update(b"=")
            h.update(eb)
            approx_chars += len(eb)

    return role, h.hexdigest()[:16], approx_chars, has_prune, has_img


@dataclass
class RequestFingerprint:
    req_id: str
    ts: float
    model_id: str
    port: int
    epoch_id: int
    body_bytes: int
    system_hash: str
    tools_ord_hash: str
    tools_set_hash: str
    tool_count: int
    kwargs_hash: str
    msg_roles: list[str]
    msg_hashes: list[str]
    msg_chars: list[int]
    total_chars: int
    prune_marker_indices: list[int]
    image_count: int


def _compute_fingerprint(
    req_id: str,
    model_id: str,
    port: int,
    epoch_id: int,
    raw_body: bytes,
) -> RequestFingerprint | None:
    try:
        payload = _loads(raw_body)
    except Exception:
        return None
    if not isinstance(payload, dict):
        return None
    messages = payload.get("messages")
    if not isinstance(messages, list):
        return None

    # 1. System / developer prefix messages
    sys_h = hashlib.sha256()
    non_sys_start = 0
    for idx, m in enumerate(messages):
        if isinstance(m, dict) and m.get("role") in ("system", "developer"):
            _, md, _, _, _ = _hash_message(m)
            sys_h.update(md.encode("ascii"))
            sys_h.update(b"\n")
            non_sys_start = idx + 1
        else:
            break
    system_hash = sys_h.hexdigest()[:16] if non_sys_start > 0 else "none"

    # 2. Tools: ordered wire hash vs order-independent set hash
    tools = payload.get("tools")
    tool_count = 0
    if isinstance(tools, list) and tools:
        tool_count = len(tools)
        tools_ord_hash = _sha16(_canonical_bytes(tools))
        per_tool = sorted(_sha16(_canonical_bytes(t)) for t in tools)
        tools_set_hash = _sha16(",".join(per_tool).encode("ascii"))
    else:
        tools_ord_hash = "none"
        tools_set_hash = "none"

    # 3. Template / cache-affecting kwargs (exclude sampling params like temperature)
    kw_subset = {
        k: payload[k]
        for k in ("chat_template_kwargs", "reasoning_effort", "tool_choice", "cache_salt", "response_format")
        if k in payload
    }
    kwargs_hash = _sha16(_canonical_bytes(kw_subset)) if kw_subset else "none"

    # 4. Individual message hashes
    msg_roles: list[str] = []
    msg_hashes: list[str] = []
    msg_chars: list[int] = []
    prune_indices: list[int] = []
    img_count = 0
    for idx, m in enumerate(messages):
        if not isinstance(m, dict):
            msg_roles.append("other")
            msg_hashes.append(_sha16(_canonical_bytes(m)))
            msg_chars.append(0)
            continue
        role, mh, mc, hp, hi = _hash_message(m)
        msg_roles.append(role)
        msg_hashes.append(mh)
        msg_chars.append(mc)
        if hp:
            prune_indices.append(idx)
        if hi:
            img_count += 1

    return RequestFingerprint(
        req_id=req_id,
        ts=time.time(),
        model_id=model_id,
        port=port,
        epoch_id=epoch_id,
        body_bytes=len(raw_body),
        system_hash=system_hash,
        tools_ord_hash=tools_ord_hash,
        tools_set_hash=tools_set_hash,
        tool_count=tool_count,
        kwargs_hash=kwargs_hash,
        msg_roles=msg_roles,
        msg_hashes=msg_hashes,
        msg_chars=msg_chars,
        total_chars=sum(msg_chars),
        prune_marker_indices=prune_indices,
        image_count=img_count,
    )


class SSEUsageTap:
    """Bounded read-only SSE event parser extracting usage/cached_tokens without
    mutating or delaying stream chunks. Absent usage stays None ('unknown')."""

    def __init__(self) -> None:
        self._buf = bytearray()
        self.prompt_tokens: int | None = None
        self.cached_tokens: int | None = None
        self.completion_tokens: int | None = None
        self.first_chunk_ts: float | None = None

    def feed(self, chunk: bytes) -> None:
        if self.first_chunk_ts is None and chunk:
            self.first_chunk_ts = time.monotonic()
        # Only inspect lines containing "usage" to stay near-zero overhead on 99% of chunks
        self._buf.extend(chunk)
        if len(self._buf) > 131072:
            # Keep tail only if a huge single chunk arrives without newlines
            del self._buf[:-65536]
        while True:
            nl = self._buf.find(b"\n")
            if nl < 0:
                break
            line = bytes(self._buf[:nl]).strip()
            del self._buf[: nl + 1]
            if b'"usage"' in line and line.startswith(b"data:"):
                self._try_parse_usage(line[5:].strip())

    def feed_json_body(self, body: bytes) -> None:
        if self.first_chunk_ts is None:
            self.first_chunk_ts = time.monotonic()
        if b'"usage"' in body:
            self._try_parse_usage(body)

    def _try_parse_usage(self, raw: bytes) -> None:
        try:
            obj = _loads(raw)
        except Exception:
            return
        if not isinstance(obj, dict):
            return
        usage = obj.get("usage")
        if not isinstance(usage, dict):
            return
        pt = usage.get("prompt_tokens")
        if isinstance(pt, int):
            self.prompt_tokens = pt
        ct = usage.get("completion_tokens")
        if isinstance(ct, int):
            self.completion_tokens = ct
        ptd = usage.get("prompt_tokens_details")
        if isinstance(ptd, dict) and isinstance(ptd.get("cached_tokens"), int):
            self.cached_tokens = ptd["cached_tokens"]


@dataclass
class _PendingCompletion:
    req_id: str
    ttft_ms: float | None = None
    total_ms: float | None = None
    prompt_tokens: int | None = None
    cached_tokens: int | None = None
    completion_tokens: int | None = None
    http_status: int | None = None


class PrefixCacheTelemetry:
    """Single-owner async background telemetry worker with bounded queue & TTL LRU."""

    def __init__(self, log_path: str = TELEMETRY_LOG_PATH) -> None:
        self._log_path = log_path
        self._queue: asyncio.Queue[tuple[str, Any]] = asyncio.Queue(maxsize=MAX_QUEUE_ITEMS * 2)
        self._queued_bytes = 0
        self._queued_reqs = 0
        self._dropped = 0
        self._worker_task: asyncio.Task[None] | None = None
        # engine_key = (port, epoch_id) -> OrderedDict[req_id, RequestFingerprint]
        self._lrus: dict[tuple[int, int], OrderedDict[str, RequestFingerprint]] = {}
        # req_id -> (RequestFingerprint | None, _PendingCompletion | None)
        self._pending: dict[str, list[Any]] = {}

    def start(self) -> None:
        if self._worker_task is None or self._worker_task.done():
            os.makedirs(os.path.dirname(self._log_path), exist_ok=True)
            self._worker_task = asyncio.create_task(self._run(), name="prefix-cache-telemetry")

    async def stop(self) -> None:
        if self._worker_task is not None and not self._worker_task.done():
            self._worker_task.cancel()
            try:
                await self._worker_task
            except asyncio.CancelledError:
                pass

    def submit_request(self, model_id: str, port: int, epoch_id: int, raw_body: bytes) -> str | None:
        """Non-blocking fire-and-forget enqueue; returns proxy_req_id or None if dropped."""
        if not raw_body:
            return None
        blen = len(raw_body)
        if self._queued_reqs >= MAX_QUEUE_ITEMS or (self._queued_bytes + blen) > MAX_QUEUE_BYTES:
            self._dropped += 1
            return None
        req_id = uuid.uuid4().hex[:12]
        try:
            self._queue.put_nowait(("req", (req_id, model_id, port, epoch_id, raw_body)))
            self._queued_reqs += 1
            self._queued_bytes += blen
            return req_id
        except asyncio.QueueFull:
            self._dropped += 1
            return None

    def submit_completion(
        self,
        req_id: str | None,
        *,
        ttft_ms: float | None,
        total_ms: float | None,
        tap: SSEUsageTap,
        http_status: int,
    ) -> None:
        if req_id is None:
            return
        comp = _PendingCompletion(
            req_id=req_id,
            ttft_ms=round(ttft_ms, 1) if ttft_ms is not None else None,
            total_ms=round(total_ms, 1) if total_ms is not None else None,
            prompt_tokens=tap.prompt_tokens,
            cached_tokens=tap.cached_tokens,
            completion_tokens=tap.completion_tokens,
            http_status=http_status,
        )
        try:
            self._queue.put_nowait(("done", comp))
        except asyncio.QueueFull:
            pass

    async def _run(self) -> None:
        while True:
            kind, item = await self._queue.get()
            try:
                if kind == "req":
                    req_id, model_id, port, epoch_id, raw_body = item
                    self._queued_reqs = max(0, self._queued_reqs - 1)
                    self._queued_bytes = max(0, self._queued_bytes - len(raw_body))
                    fp = await asyncio.to_thread(
                        _compute_fingerprint, req_id, model_id, port, epoch_id, raw_body
                    )
                    if fp is not None:
                        slot = self._pending.setdefault(req_id, [None, None])
                        slot[0] = fp
                        if slot[1] is not None:
                            self._emit(slot[0], slot[1])
                            self._pending.pop(req_id, None)
                elif kind == "done":
                    comp: _PendingCompletion = item
                    slot = self._pending.setdefault(comp.req_id, [None, None])
                    slot[1] = comp
                    if slot[0] is not None:
                        self._emit(slot[0], slot[1])
                        self._pending.pop(comp.req_id, None)
                # Bound _pending against abandoned entries
                if len(self._pending) > 64:
                    oldest = next(iter(self._pending))
                    self._pending.pop(oldest, None)
            except Exception as exc:
                log.debug("prefix telemetry error: %s", exc)

    def _classify(
        self, fp: RequestFingerprint
    ) -> tuple[str, str | None, int, int, str | None]:
        """Compare against TTL-bounded LRU for (port, epoch_id).
        Returns (reason, candidate_parent_id, lcp_msgs, first_diff_idx, first_diff_role).
        """
        key = (fp.port, fp.epoch_id)
        lru = self._lrus.setdefault(key, OrderedDict())
        now = fp.ts
        # Evict expired TTL entries
        expired = [k for k, v in lru.items() if (now - v.ts) > LRU_TTL_SECONDS]
        for k in expired:
            lru.pop(k, None)

        if not lru:
            return "cold_start", None, 0, -1, None

        # Find best candidate parent by longest common message prefix (tie-break by recency)
        best_parent: RequestFingerprint | None = None
        best_score = (-1, -1, 0.0)
        for prev in lru.values():
            hdr_match = int(prev.system_hash == fp.system_hash) + int(prev.tools_ord_hash == fp.tools_ord_hash)
            lcp = 0
            lim = min(len(prev.msg_hashes), len(fp.msg_hashes))
            while lcp < lim and prev.msg_hashes[lcp] == fp.msg_hashes[lcp]:
                lcp += 1
            score = (lcp, hdr_match, prev.ts)
            if score > best_score:
                best_score = score
                best_parent = prev

        assert best_parent is not None
        lcp = best_score[0]
        if best_parent.system_hash != fp.system_hash:
            return "system_changed", best_parent.req_id, lcp, 0, "system"
        if best_parent.tools_ord_hash != fp.tools_ord_hash:
            if best_parent.tools_set_hash == fp.tools_set_hash:
                return "tools_reordered", best_parent.req_id, lcp, 0, "tools"
            return "tools_changed", best_parent.req_id, lcp, 0, "tools"
        if best_parent.kwargs_hash != fp.kwargs_hash:
            return "kwargs_changed", best_parent.req_id, lcp, 0, "kwargs"

        prev_n = len(best_parent.msg_hashes)
        cur_n = len(fp.msg_hashes)
        if lcp == prev_n and cur_n == prev_n:
            return "same_request_replay", best_parent.req_id, lcp, -1, None
        if lcp == prev_n and cur_n > prev_n:
            return "warm_append", best_parent.req_id, lcp, -1, None
        if lcp == cur_n and cur_n < prev_n:
            return "msg_truncated", best_parent.req_id, lcp, cur_n, None

        diff_role = fp.msg_roles[lcp] if lcp < cur_n else "unknown"
        if lcp in fp.prune_marker_indices and lcp not in best_parent.prune_marker_indices:
            return "msg_pruned_tool_result", best_parent.req_id, lcp, lcp, diff_role
        return "msg_mutated", best_parent.req_id, lcp, lcp, diff_role

    def _emit(self, fp: RequestFingerprint, comp: _PendingCompletion) -> None:
        reason, parent_id, lcp, diff_idx, diff_role = self._classify(fp)

        # Update LRU after classification
        key = (fp.port, fp.epoch_id)
        lru = self._lrus.setdefault(key, OrderedDict())
        lru[fp.req_id] = fp
        while len(lru) > LRU_MAX_ENTRIES:
            lru.popitem(last=False)

        unreused = (
            (comp.prompt_tokens - comp.cached_tokens)
            if (comp.prompt_tokens is not None and comp.cached_tokens is not None)
            else None
        )
        record = {
            "ts": time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime(fp.ts)),
            "req_id": fp.req_id,
            "model_id": fp.model_id,
            "port": fp.port,
            "epoch_id": fp.epoch_id,
            "http_status": comp.http_status,
            "reason": reason,
            "match_type": "candidate" if parent_id else "none",
            "candidate_parent_id": parent_id,
            "lcp_msgs": lcp,
            "total_msgs": len(fp.msg_hashes),
            "first_diff_idx": diff_idx,
            "first_diff_role": diff_role,
            "total_chars": fp.total_chars,
            "body_bytes": fp.body_bytes,
            "tool_count": fp.tool_count,
            "image_count": fp.image_count,
            "prune_marker_count": len(fp.prune_marker_indices),
            "prompt_tokens": comp.prompt_tokens,
            "cached_tokens": comp.cached_tokens if comp.cached_tokens is not None else "unknown",
            "unreused_tokens": unreused if unreused is not None else "unknown",
            "completion_tokens": comp.completion_tokens,
            "ttft_ms": comp.ttft_ms,
            "total_ms": comp.total_ms,
            "dropped_telemetry": self._dropped,
        }
        try:
            with open(self._log_path, "a", encoding="utf-8") as f:
                f.write(json.dumps(record, separators=(",", ":")) + "\n")
        except Exception as exc:
            log.debug("failed writing prefix telemetry: %s", exc)

        is_incident = (
            (comp.ttft_ms is not None and comp.ttft_ms >= 3000.0)
            or (unreused is not None and unreused >= 4096)
            or reason in ("system_changed", "tools_reordered", "tools_changed", "msg_mutated", "msg_pruned_tool_result")
        )
        if is_incident:
            log.warning(
                "PREFIX_DIFF [%s port=%d req=%s] reason=%s diff=%s@%d lcp=%d/%d "
                "prompt=%s cached=%s unreused=%s ttft=%.0fms",
                fp.model_id,
                fp.port,
                fp.req_id,
                reason,
                diff_role,
                diff_idx,
                lcp,
                len(fp.msg_hashes),
                comp.prompt_tokens,
                record["cached_tokens"],
                record["unreused_tokens"],
                comp.ttft_ms or 0.0,
            )
