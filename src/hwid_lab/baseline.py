"""Read-only identifier baseline capture helpers and before/after diffing.

The guest script ``lab/capture-baseline.ps1`` emits a JSON document.  This
module loads those documents and flattens them into dotted leaf paths so two
captures can be compared path by path (changed / added / removed).
"""

from __future__ import annotations

import json
import re
from pathlib import Path
from typing import Any

# Fields that legitimately differ between any two captures (wall-clock capture
# time and last boot time) and would otherwise drown out real identifier
# changes.  ``os.lastBootUTC`` is the raw shape; the real capture wraps probes
# as ``{"status": "observed", "value": {...}}`` so the flattened path is
# ``os.value.lastBootUTC``.  Pass include_volatile=True to see them too.
VOLATILE_PATHS: frozenset[str] = frozenset({"utc", "os.lastBootUTC", "os.value.lastBootUTC"})

# Runtime network state, not a stable identifier: the IPv4 neighbor/ARP cache
# changes on its own (entries age between Reachable/Stale, gateways appear or
# drop out).  Excluded from diffs by default; use --include-volatile when
# testing deliberate ARP changes.
VOLATILE_SUBTREES: frozenset[str] = frozenset({"arp"})

# Per-boot runtime network state nested inside otherwise stable probes.  Windows
# assigns ``ifIndex`` interface binding indices at boot; on the real laptop
# they changed across a reboot (Wi-Fi 4->7, Ethernet 7->10, Bluetooth 11->17)
# while adapter name/GUID/MAC/IPv4 stayed identical.  The IPv4 probe reads it
# as ``network.value[N].ifIndex``.  Not identity: excluded by default like arp.
VOLATILE_PATH_PATTERNS: tuple[re.Pattern[str], ...] = (
    re.compile(r"^network\.value\[\d+\]\.ifIndex$"),
)

_MISSING = object()


def is_volatile_path(path: str) -> bool:
    """True when ``path`` is capture/boot/network runtime state, not identity."""
    if path in VOLATILE_PATHS:
        return True
    if any(path == root or path.startswith(root + ".") for root in VOLATILE_SUBTREES):
        return True
    return any(pattern.match(path) for pattern in VOLATILE_PATH_PATTERNS)


def load_baseline(path: str | Path) -> dict[str, Any]:
    """Load a baseline JSON file (tolerates a UTF-8 BOM)."""
    p = Path(path)
    try:
        data = json.loads(p.read_text(encoding="utf-8-sig"))
    except OSError as exc:
        raise ValueError(f"cannot read baseline {p}: {exc}") from exc
    except json.JSONDecodeError as exc:
        raise ValueError(f"invalid baseline JSON in {p}: {exc}") from exc
    if not isinstance(data, dict):
        raise ValueError(f"baseline {p} must contain a JSON object")
    return data


def flatten_baseline(value: Any, prefix: str = "") -> dict[str, Any]:
    """Flatten nested dicts/lists into ``{dotted.path[index]: leaf}``.

    Leaves are scalars, ``null``, and empty dicts/lists.  Sorting keys makes
    the output deterministic (useful for tests and human review).
    """
    out: dict[str, Any] = {}

    def walk(node: Any, path: str) -> None:
        if isinstance(node, dict):
            if not node:
                out[path] = {}
                return
            for key in sorted(node, key=str):
                child = f"{path}.{key}" if path else str(key)
                walk(node[key], child)
        elif isinstance(node, list):
            if not node:
                out[path] = []
                return
            for idx, item in enumerate(node):
                walk(item, f"{path}[{idx}]")
        else:
            out[path] = node

    walk(value, prefix)
    return out


def _has_descendant(flat: dict[str, Any], path: str) -> bool:
    return any(p.startswith(path + ".") or p.startswith(path + "[") for p in flat)


def diff_baselines(
    before: dict[str, Any],
    after: dict[str, Any],
    *,
    include_volatile: bool = False,
) -> list[dict[str, Any]]:
    """Return path-level differences between two baseline documents.

    Each change is ``{"path", "kind", "before", "after"}`` where ``kind`` is
    ``changed``, ``added``, or ``removed``.  Volatile paths (capture time, last
    boot time, ARP/neighbor cache, per-boot network ``ifIndex``) are skipped
    unless ``include_volatile`` is true.  Empty containers that gained/lost
    children on one side are reported
    through those children only (no spurious ``[] -> removed`` row for the
    parent).
    """
    flat_before = flatten_baseline(before)
    flat_after = flatten_baseline(after)
    changes: list[dict[str, Any]] = []
    for path in sorted(set(flat_before) | set(flat_after)):
        if not include_volatile and is_volatile_path(path):
            continue
        old = flat_before.get(path, _MISSING)
        new = flat_after.get(path, _MISSING)
        if old is _MISSING:
            if isinstance(new, (list, dict)) and not new and _has_descendant(flat_before, path):
                continue
            changes.append({"path": path, "kind": "added", "before": None, "after": new})
        elif new is _MISSING:
            if isinstance(old, (list, dict)) and not old and _has_descendant(flat_after, path):
                continue
            changes.append({"path": path, "kind": "removed", "before": old, "after": None})
        elif old != new or type(old) is not type(new):
            changes.append({"path": path, "kind": "changed", "before": old, "after": new})
    return changes


def format_value(value: Any, *, max_len: int = 72) -> str:
    """Render a leaf value compactly for table output."""
    if isinstance(value, str):
        text = value
    else:
        text = json.dumps(value, ensure_ascii=False)
    if len(text) > max_len:
        text = text[: max_len - 1] + "…"
    return text
