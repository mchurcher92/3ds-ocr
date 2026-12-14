"""
psk_store.py - Thread-safe per-3DS PSK store and pairing registry (`ocr_psks.json`).

Manages:
  - `pending_psk`: the 256-bit key currently displayed in the pairing QR code.
  - `devices`: list of paired 3DS console records with their individual PSKs,
    hardware IDs, system nicknames, models, and timestamps.
"""

from __future__ import annotations

import copy
import hashlib
import hmac
import json
import logging
import os
import re
import secrets
import subprocess
import tempfile
import threading
import time
from typing import Any, Dict, List, Optional, Tuple

logger = logging.getLogger("3ds_ocr_psk")

_STORE_LOCK = threading.Lock()
_CACHE_LOCK = threading.Lock()
_VALID_PSK_CACHE: Dict[str, Tuple[float, set]] = {}  # store_path -> (mtime_ns, set_of_psks)
_LAST_GOOD_STORE: Dict[str, Dict[str, Any]] = {}    # store_path -> last successfully parsed store

STORE_FILENAME = "ocr_psks.json"
LEGACY_PSK_FILENAME = "ocr_psk.txt"


def get_store_path(app_dir: str) -> str:
    return os.path.join(app_dir, STORE_FILENAME)


def _now_str() -> str:
    return time.strftime("%Y-%m-%d %H:%M:%S")


def _get_windows_principal() -> str:
    """Resolve current Windows user SID (preferred) or DOMAIN\\USERNAME, falling back to USERNAME."""
    sys_root = os.environ.get("SystemRoot") or r"C:\Windows"
    whoami_exe = os.path.join(sys_root, "System32", "whoami.exe")
    creation_flags = getattr(subprocess, "CREATE_NO_WINDOW", 0)
    try:
        res = subprocess.run(
            [whoami_exe, "/user", "/fo", "csv", "/nh"],
            capture_output=True,
            text=True,
            check=False,
            creationflags=creation_flags,
        )
        if res.returncode == 0 and res.stdout:
            # Output format: "DOMAIN\User","S-1-5-21-..."
            parts = [p.strip().strip('"') for p in res.stdout.strip().split(",")]
            if len(parts) >= 2 and re.match(r"^S-\d+(?:-\d+)+$", parts[1]):
                return f"*{parts[1]}"
    except Exception:
        pass

    user = os.environ.get("USERNAME", "").strip()
    if not user or not re.match(r"^[\w\-. ]+$", user):
        return ""
    domain = os.environ.get("USERDOMAIN", "").strip()
    if domain and re.match(r"^[\w\-. ]+$", domain):
        return f"{domain}\\{user}"
    return user


def apply_restricted_permissions(path: str, is_dir: bool = False) -> bool:
    """Restrict file or directory permissions to the current user and log any failure."""
    try:
        if os.name == "nt":
            principal = _get_windows_principal()
            if not principal:
                logger.warning("Cannot restrict permissions on %s: invalid or missing user principal.", path)
                return False
            sys_root = os.environ.get("SystemRoot") or r"C:\Windows"
            icacls_exe = os.path.join(sys_root, "System32", "icacls.exe")
            grant = f"{principal}:(OI)(CI)(F)" if is_dir else f"{principal}:(R,W)"
            res = subprocess.run(
                [icacls_exe, path, "/inheritance:r", "/grant:r", grant],
                capture_output=True,
                text=True,
                check=False,
                creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0),
            )
            if res.returncode != 0:
                detail = (res.stderr or res.stdout or "").strip()
                logger.warning(
                    "Failed to restrict permissions on %s (icacls exit %d): %s",
                    path,
                    res.returncode,
                    detail,
                )
                return False
            return True
        else:
            os.chmod(path, 0o700 if is_dir else 0o600)
            return True
    except Exception as exc:
        logger.warning("Failed to restrict permissions on %s: %s", path, exc)
        return False


def _apply_restricted_permissions(path: str) -> None:
    apply_restricted_permissions(path, is_dir=False)


def _atomic_write_json(path: str, data: Dict[str, Any]) -> None:
    parent = os.path.dirname(os.path.abspath(path))
    if parent:
        os.makedirs(parent, exist_ok=True)
    tmp_fd, tmp_path = tempfile.mkstemp(
        prefix=f".{os.path.basename(path)}.",
        suffix=".tmp",
        dir=parent or None,
    )
    try:
        if os.name != "nt":
            os.chmod(tmp_path, 0o600)
        with os.fdopen(tmp_fd, "w", encoding="utf-8") as f:
            json.dump(data, f, ensure_ascii=False, indent=2)
            f.flush()
            os.fsync(f.fileno())
        _apply_restricted_permissions(tmp_path)

        for attempt in range(5):
            try:
                os.replace(tmp_path, path)
                break
            except PermissionError:
                if attempt == 4:
                    raise
                time.sleep(0.03 * (attempt + 1))
    except Exception:
        try:
            if os.path.exists(tmp_path):
                os.remove(tmp_path)
        except OSError:
            pass
        raise

    _apply_restricted_permissions(path)
    _LAST_GOOD_STORE[path] = copy.deepcopy(data)
    with _CACHE_LOCK:
        _VALID_PSK_CACHE.pop(path, None)


def _normalize_store(raw: Any) -> Tuple[Dict[str, Any], bool]:
    changed = False
    if not isinstance(raw, dict):
        raw = {}
        changed = True

    pending = str(raw.get("pending_psk", "") or "").strip()
    if not pending:
        pending = secrets.token_urlsafe(32)
        changed = True

    devices_in = raw.get("devices", [])
    if not isinstance(devices_in, list):
        devices_in = []
        changed = True

    devices: List[Dict[str, Any]] = []
    seen_psks = set()
    for d in devices_in:
        if not isinstance(d, dict):
            changed = True
            continue
        psk = str(d.get("psk", "") or "").strip()
        if not psk or psk in seen_psks:
            changed = True
            continue
        seen_psks.add(psk)
        dev_id = str(d.get("device_id", "") or "").strip() or (
            "dev_" + hashlib.sha256(psk.encode("utf-8")).hexdigest()[:8]
        )
        name = str(d.get("name", "") or "").strip() or "3DS"
        model = str(d.get("model", "") or "").strip() or "3DS"
        devices.append(
            {
                "device_id": dev_id,
                "name": name,
                "model": model,
                "psk": psk,
                "paired_at": str(d.get("paired_at", "") or ""),
                "last_seen": str(d.get("last_seen", "") or ""),
                "custom_name": bool(d.get("custom_name", False)),
            }
        )

    return {"pending_psk": pending, "devices": devices}, changed


def _load_or_init_locked(app_dir: str, allow_fallback: bool = False) -> Dict[str, Any]:
    path = get_store_path(app_dir)
    if os.path.isfile(path):
        last_exc: Optional[Exception] = None
        for attempt in range(5):
            try:
                with open(path, "r", encoding="utf-8") as f:
                    raw = json.load(f)
                store, changed = _normalize_store(raw)
                if changed:
                    _atomic_write_json(path, store)
                else:
                    _LAST_GOOD_STORE[path] = copy.deepcopy(store)
                return store
            except (OSError, json.JSONDecodeError) as exc:
                last_exc = exc
                if attempt < 4:
                    time.sleep(0.03 * (attempt + 1))

        # File exists on disk but could not be read/parsed — never overwrite it with an empty store!
        if os.path.exists(path):
            if allow_fallback:
                cached = _LAST_GOOD_STORE.get(path)
                if cached is not None:
                    return copy.deepcopy(cached)
                return {"pending_psk": "", "devices": []}
            raise RuntimeError(f"Failed to read existing PSK store '{path}': {last_exc}") from last_exc

    devices: List[Dict[str, Any]] = []
    legacy_path = os.path.join(app_dir, LEGACY_PSK_FILENAME)
    if os.path.isfile(legacy_path):
        try:
            with open(legacy_path, "r", encoding="utf-8") as f:
                old_psk = f.read().strip()
            if old_psk:
                devices.append(
                    {
                        "device_id": "legacy",
                        "name": "Existing 3DS (Legacy)",
                        "model": "3DS",
                        "psk": old_psk,
                        "paired_at": _now_str(),
                        "last_seen": "",
                        "custom_name": False,
                    }
                )
        except Exception:
            pass

    store = {
        "pending_psk": secrets.token_urlsafe(32),
        "devices": devices,
    }
    try:
        _atomic_write_json(path, store)
    except Exception:
        pass
    return store


def load_or_init_store(app_dir: str) -> Dict[str, Any]:
    with _STORE_LOCK:
        return _load_or_init_locked(app_dir, allow_fallback=True)


def get_all_valid_psks(app_dir: str) -> List[Tuple[bytes, str, Optional[str]]]:
    """Return list of `(psk_bytes, role, device_id)` for all active PSKs."""
    result: List[Tuple[bytes, str, Optional[str]]] = []
    seen: set = set()

    env_psk = os.environ.get("OCR_PSK", "").strip()
    if env_psk:
        b = env_psk.encode("utf-8")
        result.append((b, "env", None))
        seen.add(env_psk)

    store = load_or_init_store(app_dir)
    for dev in store.get("devices", []):
        p = str(dev.get("psk", "") or "").strip()
        if p and p not in seen:
            seen.add(p)
            result.append((p.encode("utf-8"), "device", str(dev.get("device_id", ""))))

    pending = str(store.get("pending_psk", "") or "").strip()
    if pending and pending not in seen:
        seen.add(pending)
        result.append((pending.encode("utf-8"), "pending", None))

    return result


def is_psk_valid(app_dir: str, psk_str: str) -> bool:
    """Fast mtime-cached check for whether `psk_str` is currently authorized."""
    if not psk_str:
        return False
    env_psk = os.environ.get("OCR_PSK", "").strip()
    if env_psk and hmac.compare_digest(psk_str, env_psk):
        return True

    path = get_store_path(app_dir)
    try:
        mtime_ns = os.stat(path).st_mtime_ns
    except OSError:
        mtime_ns = -1

    with _CACHE_LOCK:
        cached = _VALID_PSK_CACHE.get(path)
        if cached is not None and cached[0] == mtime_ns:
            matched = False
            for k in cached[1]:
                if hmac.compare_digest(psk_str, k):
                    matched = True
            return matched

    store = load_or_init_store(app_dir)
    valid_set = set()
    pending = str(store.get("pending_psk", "") or "").strip()
    if pending:
        valid_set.add(pending)
    for dev in store.get("devices", []):
        p = str(dev.get("psk", "") or "").strip()
        if p:
            valid_set.add(p)

    try:
        new_mtime_ns = os.stat(path).st_mtime_ns
    except OSError:
        new_mtime_ns = mtime_ns
    with _CACHE_LOCK:
        _VALID_PSK_CACHE[path] = (new_mtime_ns, valid_set)

    matched = False
    for k in valid_set:
        if hmac.compare_digest(psk_str, k):
            matched = True
    return matched


def claim_pairing_psk(
    app_dir: str,
    matched_psk: str,
    device_id: str,
    name: str,
    model: str,
) -> Tuple[bool, str, Dict[str, Any]]:
    """
    Claim `matched_psk` for a 3DS console.
    If `matched_psk` is `pending_psk`, registers/updates the device and rotates `pending_psk`.
    Returns `(rotated_pending, current_pending_psk, device_record)`.
    """
    clean_id = "".join(ch for ch in (device_id or "").strip() if ch.isprintable())[:64]
    clean_name = "".join(ch for ch in (name or "").strip() if ch.isprintable())[:64] or "3DS"
    clean_model = "".join(ch for ch in (model or "").strip() if ch.isprintable())[:32] or "3DS"
    if not clean_id:
        clean_id = "dev_" + hashlib.sha256(matched_psk.encode("utf-8")).hexdigest()[:12]

    now = _now_str()
    with _STORE_LOCK:
        store = _load_or_init_locked(app_dir)
        path = get_store_path(app_dir)

        pending_val = str(store.get("pending_psk", "") or "")
        if pending_val and hmac.compare_digest(matched_psk, pending_val):
            target: Optional[Dict[str, Any]] = None
            for dev in store["devices"]:
                if dev.get("device_id") == clean_id:
                    target = dev
                    break

            if target is not None and hmac.compare_digest(str(target.get("psk", "") or ""), matched_psk):
                target["model"] = clean_model
                target["paired_at"] = now
                target["last_seen"] = now
                if not target.get("custom_name"):
                    target["name"] = clean_name
            else:
                assigned_id = clean_id
                if target is not None:
                    suffix = hashlib.sha256(matched_psk.encode("utf-8")).hexdigest()[:8]
                    assigned_id = f"{clean_id[:55]}_{suffix}"
                target = {
                    "device_id": assigned_id,
                    "name": clean_name,
                    "model": clean_model,
                    "psk": matched_psk,
                    "paired_at": now,
                    "last_seen": now,
                    "custom_name": False,
                }
                store["devices"].append(target)

            new_pending = secrets.token_urlsafe(32)
            store["pending_psk"] = new_pending
            _atomic_write_json(path, store)
            return True, new_pending, dict(target)

        for dev in store["devices"]:
            dev_psk = str(dev.get("psk", "") or "")
            if dev_psk and hmac.compare_digest(dev_psk, matched_psk):
                old_id = str(dev.get("device_id", "") or "")
                if old_id == "legacy" or old_id.startswith("unregistered_"):
                    dev["device_id"] = clean_id
                dev["model"] = clean_model
                dev["last_seen"] = now
                if not dev.get("custom_name"):
                    dev["name"] = clean_name
                _atomic_write_json(path, store)
                return False, store["pending_psk"], dict(dev)

        return False, store["pending_psk"], {}


def touch_device_last_seen(
    app_dir: str, matched_psk: str, fallback_ip: str = ""
) -> Optional[Dict[str, Any]]:
    """
    Update `last_seen` for `matched_psk`. If `matched_psk` was still `pending_psk`
    (e.g. paired while server was offline), auto-claims it with a placeholder record
    and rotates `pending_psk`.
    """
    now = _now_str()
    with _STORE_LOCK:
        store = _load_or_init_locked(app_dir)
        path = get_store_path(app_dir)

        for dev in store["devices"]:
            dev_psk = str(dev.get("psk", "") or "")
            if dev_psk and hmac.compare_digest(dev_psk, matched_psk):
                dev["last_seen"] = now
                _atomic_write_json(path, store)
                return dict(dev)

        pending_val = str(store.get("pending_psk", "") or "")
        if pending_val and hmac.compare_digest(matched_psk, pending_val):
            placeholder_id = "unregistered_" + hashlib.sha256(matched_psk.encode("utf-8")).hexdigest()[:8]
            label = f"3DS ({fallback_ip})" if fallback_ip else "3DS"
            rec = {
                "device_id": placeholder_id,
                "name": label,
                "model": "3DS",
                "psk": matched_psk,
                "paired_at": now,
                "last_seen": now,
                "custom_name": False,
            }
            store["devices"].append(rec)
            store["pending_psk"] = secrets.token_urlsafe(32)
            _atomic_write_json(path, store)
            return dict(rec)

        return None


def rotate_pending_psk(app_dir: str) -> str:
    """Generate a new pending pairing PSK without invalidating any already-paired 3DSes."""
    with _STORE_LOCK:
        store = _load_or_init_locked(app_dir)
        new_pending = secrets.token_urlsafe(32)
        store["pending_psk"] = new_pending
        _atomic_write_json(get_store_path(app_dir), store)
        return new_pending


def invalidate_device_psk(app_dir: str, psk_or_device_id: str) -> Optional[Dict[str, Any]]:
    """Remove a paired 3DS by its PSK or `device_id`, immediately revoking its access."""
    key = (psk_or_device_id or "").strip()
    if not key:
        return None
    with _STORE_LOCK:
        store = _load_or_init_locked(app_dir)
        removed: Optional[Dict[str, Any]] = None
        kept: List[Dict[str, Any]] = []
        for dev in store["devices"]:
            dev_psk = str(dev.get("psk", "") or "")
            if removed is None and ((dev_psk and hmac.compare_digest(dev_psk, key)) or dev.get("device_id") == key):
                removed = dict(dev)
            else:
                kept.append(dev)
        if removed is not None:
            store["devices"] = kept
            _atomic_write_json(get_store_path(app_dir), store)
        return removed


def rename_device(app_dir: str, device_id: str, new_name: str) -> bool:
    """Assign a custom display name to a paired 3DS."""
    clean_name = "".join(ch for ch in (new_name or "").strip() if ch.isprintable())[:64]
    if not clean_name:
        return False
    with _STORE_LOCK:
        store = _load_or_init_locked(app_dir)
        for dev in store["devices"]:
            if dev.get("device_id") == device_id:
                dev["name"] = clean_name
                dev["custom_name"] = True
                _atomic_write_json(get_store_path(app_dir), store)
                return True
        return False
