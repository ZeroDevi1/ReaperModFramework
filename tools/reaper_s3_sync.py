#!/usr/bin/env python3
"""
ReaperModFramework Cross-Platform S3 Config Sync Companion (macOS / Windows / Linux)
零第三方依赖（仅 Python 3 标准库），与 Windows 原生 mods/s3-sync 共用完全一致的
S3 内容寻址存储结构（manifest.json + blobs/<sha256>）与 Windows <-> macOS 自适应映射引擎。
"""

from __future__ import annotations

import argparse
from dataclasses import dataclass, field
from datetime import datetime, timezone
import getpass
import hashlib
import hmac
import json
import os
from pathlib import Path
import platform
import re
import shutil
import socket
import sys
import tarfile
import tempfile
from typing import Any
from urllib.error import HTTPError, URLError
from urllib.parse import quote, urlsplit
from urllib.request import Request, urlopen
import xml.etree.ElementTree as ET

MAX_SYNC_FILE_BYTES = 16 * 1024 * 1024
MAX_DATA_PRESET_BYTES = 512 * 1024
INDEX_KEY = "index.json"
MERGED_PACKAGE_KEY = "packages/merged/latest.tar.gz"

SHORTCUT_LOGICAL = 0
SHORTCUT_PHYSICAL = 1
SHORTCUT_VERBATIM = 2

CONFLICT_NEWER = 0
CONFLICT_REMOTE = 1
CONFLICT_LOCAL = 2


def current_os_tag() -> str:
    sys_name = platform.system().lower()
    if sys_name == "darwin":
        return "macos"
    if sys_name == "windows":
        return "windows"
    return "linux"


def default_reaper_resource_dir() -> Path:
    os_tag = current_os_tag()
    if os_tag == "macos":
        return Path.home() / "Library" / "Application Support" / "REAPER"
    if os_tag == "windows":
        appdata = os.environ.get("APPDATA")
        if appdata:
            return Path(appdata) / "REAPER"
        return Path.home() / "AppData" / "Roaming" / "REAPER"
    return Path.home() / ".config" / "REAPER"


def local_s3_state_dir() -> Path:
    os_tag = current_os_tag()
    if os_tag == "macos":
        base = Path.home() / "Library" / "Application Support" / "ReaperModFramework"
    elif os_tag == "windows":
        local_app = os.environ.get("LOCALAPPDATA")
        base = (Path(local_app) if local_app else Path.home() / "AppData" / "Local") / "ReaperModFramework"
    else:
        base = Path.home() / ".local" / "share" / "ReaperModFramework"
    base.mkdir(parents=True, exist_ok=True)
    return base


def sha256_bytes(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def hmac_sha256(key: bytes, msg: bytes) -> bytes:
    return hmac.new(key, msg, hashlib.sha256).digest()


@dataclass
class PathMapRule:
    alias: str
    win_prefix: str = ""
    mac_prefix: str = ""


@dataclass
class SyncScope:
    core: bool = True
    keymaps: bool = True
    extensions: bool = True
    scripts: bool = True
    templates: bool = True
    themes: bool = False


@dataclass
class SyncProfile:
    endpoint: str = ""
    region: str = "auto"
    bucket: str = ""
    prefix: str = "reaper-sync"
    access_key: str = ""
    secret_key: str = ""
    path_style: bool = True
    timeout_sec: int = 120
    scope: SyncScope = field(default_factory=SyncScope)
    shortcut_policy: int = SHORTCUT_LOGICAL
    conflict_policy: int = CONFLICT_NEWER
    retention_per_platform: int = 2
    update_merged_on_push: bool = True
    adapt_paths: bool = True
    mac_sys_guard: bool = True
    path_rules: list[PathMapRule] = field(default_factory=list)


def load_profile(config_path: Path | None = None) -> SyncProfile:
    cfg_file = config_path or (local_s3_state_dir() / "s3_sync_local.json")
    p = SyncProfile()
    if cfg_file.exists():
        data = json.loads(cfg_file.read_text(encoding="utf-8"))
        p.endpoint = str(data.get("endpoint", "")).strip()
        p.region = str(data.get("region", "auto")).strip() or "auto"
        p.bucket = str(data.get("bucket", "")).strip()
        p.prefix = str(data.get("prefix", "reaper-sync")).strip().strip("/")
        p.access_key = str(data.get("accessKey", "")).strip()
        p.secret_key = str(data.get("secretKey", "")).strip()
        p.path_style = bool(data.get("pathStyle", True))
        sc = data.get("scope", {})
        if isinstance(sc, dict):
            p.scope = SyncScope(
                core=bool(sc.get("core", True)),
                keymaps=bool(sc.get("keymaps", True)),
                extensions=bool(sc.get("extensions", True)),
                scripts=bool(sc.get("scripts", True)),
                templates=bool(sc.get("templates", True)),
                themes=bool(sc.get("themes", False)),
            )
        p.shortcut_policy = int(data.get("shortcutPolicy", SHORTCUT_LOGICAL))
        p.conflict_policy = int(data.get("conflictPolicy", CONFLICT_NEWER))
        p.retention_per_platform = max(1, min(2, int(data.get("retentionPerPlatform", 2))))
        p.update_merged_on_push = bool(data.get("updateMergedOnPush", True))
        p.adapt_paths = bool(data.get("adaptPaths", True))
        p.mac_sys_guard = bool(data.get("macSystemShortcutGuard", True))
        for item in data.get("pathRules", []):
            if isinstance(item, dict) and item.get("alias"):
                p.path_rules.append(
                    PathMapRule(
                        alias=str(item["alias"]).strip(),
                        win_prefix=str(item.get("winPrefix", "")).strip(),
                        mac_prefix=str(item.get("macPrefix", "")).strip(),
                    )
                )

    # 环境变量覆盖（便于自动化与无明文落盘场景）
    if os.environ.get("RMF_S3_ENDPOINT"):
        p.endpoint = os.environ["RMF_S3_ENDPOINT"].strip()
    if os.environ.get("RMF_S3_REGION"):
        p.region = os.environ["RMF_S3_REGION"].strip()
    if os.environ.get("RMF_S3_BUCKET"):
        p.bucket = os.environ["RMF_S3_BUCKET"].strip()
    if os.environ.get("RMF_S3_PREFIX"):
        p.prefix = os.environ["RMF_S3_PREFIX"].strip().strip("/")
    if os.environ.get("RMF_S3_ACCESS_KEY"):
        p.access_key = os.environ["RMF_S3_ACCESS_KEY"].strip()
    if os.environ.get("RMF_S3_SECRET_KEY"):
        p.secret_key = os.environ["RMF_S3_SECRET_KEY"].strip()
    return p


def save_profile(p: SyncProfile, config_path: Path | None = None) -> Path:
    cfg_file = config_path or (local_s3_state_dir() / "s3_sync_local.json")
    cfg_file.parent.mkdir(parents=True, exist_ok=True)
    payload = {
        "endpoint": p.endpoint,
        "region": p.region,
        "bucket": p.bucket,
        "prefix": p.prefix,
        "accessKey": p.access_key,
        "secretKey": p.secret_key,
        "pathStyle": p.path_style,
        "scope": {
            "core": p.scope.core,
            "keymaps": p.scope.keymaps,
            "extensions": p.scope.extensions,
            "scripts": p.scope.scripts,
            "templates": p.scope.templates,
            "themes": p.scope.themes,
        },
        "shortcutPolicy": p.shortcut_policy,
        "conflictPolicy": p.conflict_policy,
        "retentionPerPlatform": max(1, min(2, int(p.retention_per_platform))),
        "updateMergedOnPush": p.update_merged_on_push,
        "adaptPaths": p.adapt_paths,
        "macSystemShortcutGuard": p.mac_sys_guard,
        "pathRules": [
            {"alias": r.alias, "winPrefix": r.win_prefix, "macPrefix": r.mac_prefix}
            for r in p.path_rules
            if r.alias
        ],
    }
    tmp = cfg_file.with_suffix(".json.tmp")
    tmp.write_text(json.dumps(payload, indent=2, ensure_ascii=False) + "\n", encoding="utf-8")
    os.replace(tmp, cfg_file)
    if current_os_tag() != "windows":
        try:
            os.chmod(cfg_file, 0o600)
        except OSError:
            pass
    return cfg_file


# ============================================================================
# 零依赖 AWS Signature V4 S3 客户端
# ============================================================================
class S3Client:
    def __init__(self, profile: SyncProfile) -> None:
        self.p = profile

    def _full_key(self, rel_key: str) -> str:
        rk = rel_key.lstrip("/")
        prefix = self.p.prefix.strip("/")
        if not prefix:
            return rk
        if not rk:
            return prefix
        return f"{prefix}/{rk}"

    def _request(
        self,
        method: str,
        object_key: str = "",
        query: str = "",
        body: bytes = b"",
        content_type: str = "",
    ) -> tuple[bool, int, bytes, str]:
        if not (self.p.endpoint and self.p.bucket and self.p.access_key and self.p.secret_key):
            return False, 0, b"", "S3 配置不完整（请先运行 init 或配置环境变量）"

        raw_ep = self.p.endpoint.strip()
        if not raw_ep.startswith(("http://", "https://")):
            raw_ep = "https://" + raw_ep
        parsed = urlsplit(raw_ep)
        scheme = parsed.scheme or "https"
        host = parsed.hostname or ""
        port = parsed.port
        base_path = parsed.path.rstrip("/")
        if not host:
            return False, 0, b"", "无效的 Endpoint URL"

        if self.p.path_style:
            target_host = host
            canonical_uri = f"{base_path}/{quote(self.p.bucket, safe='-_.~')}/"
            if object_key:
                canonical_uri += quote(object_key, safe="/-_.~")
        else:
            target_host = f"{self.p.bucket}.{host}"
            canonical_uri = f"{base_path}/"
            if object_key:
                canonical_uri += quote(object_key, safe="/-_.~")

        default_port = (scheme == "https" and port in (None, 443)) or (scheme == "http" and port in (None, 80))
        host_header = target_host if default_port else f"{target_host}:{port}"

        now = datetime.now(timezone.utc)
        amz_date = now.strftime("%Y%m%dT%H%M%SZ")
        date_stamp = now.strftime("%Y%m%d")
        payload_hash = sha256_bytes(body)
        region = self.p.region or "auto"

        headers_map: dict[str, str] = {
            "host": host_header,
            "x-amz-content-sha256": payload_hash,
            "x-amz-date": amz_date,
        }
        if content_type:
            headers_map["content-type"] = content_type

        sorted_keys = sorted(headers_map.keys())
        canonical_headers = "".join(f"{k}:{headers_map[k]}\n" for k in sorted_keys)
        signed_headers = ";".join(sorted_keys)

        canonical_req = "\n".join(
            [method, canonical_uri, query, canonical_headers, signed_headers, payload_hash]
        )
        cred_scope = f"{date_stamp}/{region}/s3/aws4_request"
        string_to_sign = "\n".join(
            ["AWS4-HMAC-SHA256", amz_date, cred_scope, sha256_bytes(canonical_req.encode("utf-8"))]
        )

        k_date = hmac_sha256(("AWS4" + self.p.secret_key).encode("utf-8"), date_stamp.encode("utf-8"))
        k_region = hmac_sha256(k_date, region.encode("utf-8"))
        k_service = hmac_sha256(k_region, b"s3")
        k_signing = hmac_sha256(k_service, b"aws4_request")
        sig = hmac_sha256(k_signing, string_to_sign.encode("utf-8")).hex()

        auth = (
            f"AWS4-HMAC-SHA256 Credential={self.p.access_key}/{cred_scope}, "
            f"SignedHeaders={signed_headers}, Signature={sig}"
        )

        url = f"{scheme}://{host_header}{canonical_uri}"
        if query:
            url += f"?{query}"

        req_headers = {
            "Host": host_header,
            "x-amz-date": amz_date,
            "x-amz-content-sha256": payload_hash,
            "Authorization": auth,
            "User-Agent": "ReaperModFramework-S3Sync/1.0",
        }
        if content_type:
            req_headers["Content-Type"] = content_type

        req = Request(url, data=body if method in ("PUT", "POST") else None, headers=req_headers, method=method)
        try:
            with urlopen(req, timeout=self.p.timeout_sec) as resp:
                data = b"" if method == "HEAD" else resp.read()
                return True, int(resp.status), data, ""
        except HTTPError as exc:
            err_body = exc.read() if exc.fp else b""
            code_txt, msg_txt = "", ""
            try:
                root = ET.fromstring(err_body.decode("utf-8", errors="ignore"))
                c_el = root.find("Code")
                m_el = root.find("Message")
                code_txt = c_el.text.strip() if (c_el is not None and c_el.text) else ""
                msg_txt = m_el.text.strip() if (m_el is not None and m_el.text) else ""
            except ET.ParseError:
                pass
            detail = f"HTTP {exc.code}"
            if code_txt and msg_txt:
                detail = f"HTTP {exc.code} ({code_txt}): {msg_txt}"
            elif code_txt:
                detail = f"HTTP {exc.code} ({code_txt})"
            return False, int(exc.code), err_body, detail
        except URLError as exc:
            return False, 0, b"", f"网络错误: {exc.reason}"

    def test_connection(self) -> tuple[bool, int, str]:
        ok, status, _, err = self._request("GET", "", "list-type=2&max-keys=1")
        return ok, status, err

    def head_object(self, rel_key: str) -> tuple[bool, int, str]:
        ok, status, _, err = self._request("HEAD", self._full_key(rel_key))
        return ok, status, err

    def get_object(self, rel_key: str) -> tuple[bool, int, bytes, str]:
        return self._request("GET", self._full_key(rel_key))

    def put_object(self, rel_key: str, data: bytes, content_type: str = "application/octet-stream") -> tuple[bool, int, str]:
        ok, status, _, err = self._request("PUT", self._full_key(rel_key), "", data, content_type)
        return ok, status, err

    def delete_object(self, rel_key: str) -> tuple[bool, int, str]:
        ok, status, _, err = self._request("DELETE", self._full_key(rel_key))
        return ok, status, err

    def list_object_keys(self, rel_sub_prefix: str) -> tuple[bool, list[str], str]:
        full_prefix = self._full_key(rel_sub_prefix)
        strip_prefix = f"{self.p.prefix.strip('/')}/" if self.p.prefix.strip("/") else ""
        keys: list[str] = []
        cont_token = ""
        for _ in range(64):
            params: list[tuple[str, str]] = [("list-type", "2")]
            if cont_token:
                params.append(("continuation-token", cont_token))
            if full_prefix:
                params.append(("prefix", full_prefix))
            params.sort(key=lambda kv: kv[0])
            query = "&".join(f"{k}={quote(v, safe='-_.~')}" for k, v in params)
            ok, _, body, err = self._request("GET", "", query)
            if not ok:
                return False, [], err
            try:
                root = ET.fromstring(body.decode("utf-8", errors="ignore"))
            except ET.ParseError as exc:
                return False, [], f"XML 解析失败: {exc}"
            ns = ""
            if root.tag.startswith("{"):
                ns = root.tag[: root.tag.index("}") + 1]
            for el in root.findall(f".//{ns}Contents/{ns}Key"):
                if el.text:
                    k = el.text
                    if strip_prefix and k.startswith(strip_prefix):
                        k = k[len(strip_prefix) :]
                    if k:
                        keys.append(k)
            trunc = root.find(f"{ns}IsTruncated")
            if trunc is None or (trunc.text or "").strip().lower() != "true":
                break
            nxt = root.find(f"{ns}NextContinuationToken")
            cont_token = (nxt.text or "").strip() if nxt is not None else ""
            if not cont_token:
                break
        return True, keys, ""


# ============================================================================
# 文件分类与跨平台 Windows <-> macOS 路径 / 快捷键自适应引擎（与 C++ 严格对齐）
# ============================================================================
EXCLUDED_TOP_DIRS = {
    "userplugins", "metadatacaches", "queuedrenders", "rmf-backups",
    "configurations", "reawebapi", ".git", "__pycache__",
}
EXCLUDED_EXACT_FILES = {
    ".ds_store", "thumbs.db", "backup-manifest.txt",
    "reaper-license.rk", "reaper-reginfo2.ini",
    "reaper-midihw.ini", "reaper-recentfx.ini",
    "reaper-install.ini", "reaper-install-rev.txt",
    "reaper-wndpos.ini", "reaper-jsfx.ini",
    "reapermodframework.log", "reapermodframework.health.json",
}
EXCLUDED_PREFIXES = (
    "reaper-vstplugins", "reaper-vstshells", "reaper-auplugins",
    "reaper-clap", "reaper-dxplugins", "reaper-lv2plugins",
)
EXCLUDED_SUFFIXES = (
    ".tmp", ".bak", ".rpp-bak", ".rmfs3tmp", ".dll", ".dylib", ".so", ".exe", ".pdb",
    ".db", ".sqlite", ".wal", ".shm", ".lock", ".reaperconfigzip",
)


def classify_rel_path(rel_forward: str, scope: SyncScope) -> tuple[bool, str, str]:
    lo = rel_forward.lower()
    parts = lo.split("/")
    top_dir = parts[0] if len(parts) > 1 else ""
    base = parts[-1]

    if top_dir in EXCLUDED_TOP_DIRS or base in EXCLUDED_EXACT_FILES:
        return False, "", "raw"
    if top_dir == "reapack" and (lo.startswith("reapack/cache/") or base.startswith("registry.db")):
        return False, "", "raw"
    if base.startswith(EXCLUDED_PREFIXES) or base.endswith(EXCLUDED_SUFFIXES):
        return False, "", "raw"

    if not top_dir:
        if lo == "reaper.ini":
            return scope.core, "core", "reaper_ini"
        if lo in {
            "reaper-menu.ini", "reaper-screensets.ini", "reaper-themeconfig.ini",
            "reaper-fxtags.ini", "reaper-pinstates.ini", "reaper-startup.jpg", "reaper-startup.png",
        }:
            return scope.core, "core", "raw"
        if lo == "reaper-kb.ini":
            return scope.keymaps, "keymaps", "reaper_kb"
        if lo == "reaper-mouse.ini":
            return scope.keymaps, "keymaps", "reaper_mouse"
        if lo == "reapermodframework.ini":
            return scope.extensions, "extensions", "rmf_ini"
        if lo == "reaper-extstate.ini":
            return scope.extensions, "extensions", "extstate_ini"
        if lo in {"s&m.ini", "reapack.ini"}:
            return scope.extensions, "extensions", "path_ini"
        if lo in {"rmf_expressionmaps.txt", "s&m_cyclactions.ini", "br.ini", "sws-autocoloricon.ini"}:
            return scope.extensions, "extensions", "raw"
        return False, "", "raw"

    if top_dir in {"langpack", "osc"}:
        return scope.core, "core", "raw"
    if top_dir == "keymaps":
        return scope.keymaps, "keymaps", "reaper_kb" if base.endswith(".reaperkeymap") else "raw"
    if top_dir == "mousemaps":
        return scope.keymaps, "keymaps", "reaper_mouse" if base.endswith(".reapermousemap") else "raw"
    if top_dir in {"reapack", "reaimgui"}:
        return scope.extensions, "extensions", "raw"
    if top_dir in {"scripts", "effects", "midinotenames"}:
        return scope.scripts, "scripts", "raw"
    if top_dir == "data":
        if base.endswith((".txt", ".ini", ".reabank", ".reaperscale", ".rgt", ".mid")):
            return scope.scripts, "scripts", "raw"
        return False, "", "raw"
    if top_dir in {"fxchains", "tracktemplates", "projecttemplates", "presets", "automationitems"}:
        return scope.templates, "templates", "raw"
    if top_dir in {"colorthemes", "cursors"}:
        return scope.themes, "themes", "raw"
    return False, "", "raw"


def _norm_slashes(s: str, sep: str) -> str:
    other = "\\" if sep == "/" else "/"
    s = s.replace(other, sep)
    while len(s) > 3 and s.endswith(sep):
        s = s[:-1]
    return s


def _replace_path_prefix(
    text: str, prefix: str, placeholder: str, case_insensitive: bool, to_forward: bool
) -> str:
    if not prefix or len(text) < len(prefix):
        return text
    pfx_norm = prefix.replace("\\", "/")
    pfx_cmp = pfx_norm.lower() if case_insensitive else pfx_norm
    n = len(pfx_norm)
    out: list[str] = []
    pos = 0
    L = len(text)
    while pos < L:
        matched = False
        if pos + n <= L:
            seg = text[pos : pos + n].replace("\\", "/")
            if (seg.lower() if case_insensitive else seg) == pfx_cmp:
                if pos + n == L or text[pos + n] in '/\\"\'\r\n; \t':
                    matched = True
        if matched:
            out.append(placeholder)
            pos += n
            while pos < L and text[pos] not in '"\'\r\n;|':
                ch = text[pos]
                if to_forward and ch == "\\":
                    out.append("/")
                elif not to_forward and ch == "/":
                    out.append("\\")
                else:
                    out.append(ch)
                pos += 1
        else:
            out.append(text[pos])
            pos += 1
    return "".join(out)


def canonicalize_paths(val: str, res_dir: str, home_dir: str, profile: SyncProfile, os_tag: str) -> str:
    if not val:
        return val
    cur = val
    ci = (os_tag == "windows")
    rules = sorted(
        profile.path_rules,
        key=lambda r: len(r.win_prefix if os_tag == "windows" else r.mac_prefix),
        reverse=True,
    )
    for r in rules:
        local_pfx = r.win_prefix if os_tag == "windows" else r.mac_prefix
        if r.alias and local_pfx:
            cur = _replace_path_prefix(cur, _norm_slashes(local_pfx, "/"), f"${{MAP:{r.alias}}}", ci, True)
    if res_dir:
        cur = _replace_path_prefix(cur, _norm_slashes(res_dir, "/"), "${REAPER_RES}", ci, True)
    if home_dir:
        cur = _replace_path_prefix(cur, _norm_slashes(home_dir, "/"), "${HOME}", ci, True)
    return cur


def materialize_paths(val: str, res_dir: str, home_dir: str, profile: SyncProfile, target_os: str) -> str:
    if not val:
        return val
    cur = val
    is_win = (target_os == "windows")
    sep = "\\" if is_win else "/"
    to_fwd = not is_win
    res_local = _norm_slashes(res_dir, sep)
    home_local = _norm_slashes(home_dir, sep)

    cur = _replace_path_prefix(cur, "${REAPER_RES}", res_local, False, to_fwd)
    cur = _replace_path_prefix(cur, "${HOME}", home_local, False, to_fwd)
    for r in profile.path_rules:
        target_pfx = r.win_prefix if is_win else r.mac_prefix
        foreign_pfx = r.mac_prefix if is_win else r.win_prefix
        if r.alias and target_pfx:
            cur = _replace_path_prefix(cur, f"${{MAP:{r.alias}}}", _norm_slashes(target_pfx, sep), False, to_fwd)
        if foreign_pfx and target_pfx:
            cur = _replace_path_prefix(
                cur, _norm_slashes(foreign_pfx, "/"), _norm_slashes(target_pfx, sep), not is_win, to_fwd
            )

    # 兜底识别未归一化的异平台默认 REAPER 资源路径
    if is_win:
        m = re.search(r"/Users/[^/\"'\r\n]+/Library/Application Support/REAPER", cur)
        if m:
            cur = _replace_path_prefix(cur, m.group(0), res_local, False, False)
    else:
        m = re.search(r"[A-Za-z]:[/\\]Users[/\\][^/\\\"'\r\n]+[/\\]AppData[/\\]Roaming[/\\]REAPER", cur, re.IGNORECASE)
        if m:
            cur = _replace_path_prefix(cur, m.group(0), res_local, True, True)
    return cur


MACHINE_LOCAL_SECTIONS = {"audioconfig", "mididevcache", "recent", "reaper_explorer_favs"}
MACHINE_LOCAL_KEYS = {
    "lastcwd", "lastprojuiref", "lastrenderpath", "lastmenusetdir", "altpeakspath",
    "lastscript", "wnd_x", "wnd_y", "wnd_w", "wnd_h",
    "main_x", "main_y", "main_w", "main_h",
    "mixer_x", "mixer_y", "mixer_w", "mixer_h",
    "midiedit_x", "midiedit_y", "midiedit_w", "midiedit_h",
    "fxadd_x", "fxadd_y", "fxadd_w", "fxadd_h",
    "verchk", "verchk_last",
}
MACHINE_LOCAL_PREFIXES = (
    "audiodev", "asio_", "wasapi_", "coreaudio_", "waveout_", "ks_", "alsa_", "jack_",
    "midiins", "midiouts", "mididev", "vstpath", "vst3path", "clap_path", "lv2_path",
    "aupath", "dxpath", "reaper_install", "has_vst",
)


def is_machine_local_reaper_key(key_lower: str) -> bool:
    if key_lower in MACHINE_LOCAL_KEYS:
        return True
    if key_lower.startswith(MACHINE_LOCAL_PREFIXES):
        return True
    if key_lower.startswith("recent") and len(key_lower) > 6 and key_lower[6].isdigit():
        return True
    return False


def split_lines_norm(text: str) -> list[str]:
    lines = text.replace("\r\n", "\n").replace("\r", "\n").split("\n")
    if lines and lines[-1] == "":
        lines.pop()
    return lines


def canonicalize_reaper_ini(raw: str, res_dir: str, home_dir: str, profile: SyncProfile, os_tag: str) -> str:
    out: list[str] = []
    skip_sec = False
    for line in split_lines_norm(raw):
        t = line.strip()
        if t.startswith("[") and t.endswith("]"):
            sec_lo = t[1:-1].strip().lower()
            skip_sec = sec_lo in MACHINE_LOCAL_SECTIONS
            if not skip_sec:
                out.append(line)
            continue
        if skip_sec:
            continue
        if "=" not in line:
            out.append(line)
            continue
        key, val = line.split("=", 1)
        if is_machine_local_reaper_key(key.strip().lower()):
            continue
        if profile.adapt_paths:
            val = canonicalize_paths(val, res_dir, home_dir, profile, os_tag)
        out.append(f"{key}={val}")
    return "\n".join(out) + ("\n" if out else "")


def materialize_merge_reaper_ini(
    remote_canon: str, local_existing: str, res_dir: str, home_dir: str, profile: SyncProfile, target_os: str
) -> str:
    nl = "\r\n" if target_os == "windows" else "\n"
    remote_secs: dict[str, tuple[str, list[tuple[str, str]], dict[str, int]]] = {}

    def get_sec(name: str) -> tuple[str, list[tuple[str, str]], dict[str, int]]:
        lo = name.lower()
        if lo not in remote_secs:
            remote_secs[lo] = (name, [], {})
        return remote_secs[lo]

    cur_sec = "REAPER"
    for line in split_lines_norm(remote_canon):
        t = line.strip()
        if not t or t.startswith((";", "#")):
            continue
        if t.startswith("[") and t.endswith("]"):
            cur_sec = t[1:-1].strip()
            get_sec(cur_sec)
            continue
        if "=" not in line:
            continue
        key, val = line.split("=", 1)
        key_clean = key.strip()
        key_lo = key_clean.lower()
        if cur_sec.lower() in MACHINE_LOCAL_SECTIONS or is_machine_local_reaper_key(key_lo):
            continue
        if profile.adapt_paths:
            val = materialize_paths(val, res_dir, home_dir, profile, target_os)
        _, entries, kmap = get_sec(cur_sec)
        if key_lo in kmap:
            entries[kmap[key_lo]] = (key_clean, val)
        else:
            kmap[key_lo] = len(entries)
            entries.append((key_clean, val))

    if not local_existing:
        chunks: list[str] = []
        for orig_name, entries, _ in remote_secs.values():
            chunks.append(f"[{orig_name}]")
            for k, v in entries:
                chunks.append(f"{k}={v}")
            chunks.append("")
        return nl.join(chunks)

    out: list[str] = []
    visited_secs: set[str] = set()
    written_by_sec: dict[str, set[str]] = {}
    active_sec = ""

    def flush_sec(sec_lo: str) -> None:
        if not sec_lo or sec_lo not in remote_secs:
            return
        _, entries, _ = remote_secs[sec_lo]
        written = written_by_sec.get(sec_lo, set())
        for k, v in entries:
            if k.lower() not in written:
                out.append(f"{k}={v}")

    for line in split_lines_norm(local_existing):
        t = line.strip()
        if t.startswith("[") and t.endswith("]"):
            flush_sec(active_sec)
            active_sec = t[1:-1].strip().lower()
            visited_secs.add(active_sec)
            out.append(line)
            continue
        if "=" not in line or not active_sec or active_sec in MACHINE_LOCAL_SECTIONS:
            out.append(line)
            continue
        key, _ = line.split("=", 1)
        key_lo = key.strip().lower()
        if is_machine_local_reaper_key(key_lo):
            out.append(line)
            continue
        if active_sec in remote_secs:
            _, entries, kmap = remote_secs[active_sec]
            if key_lo in kmap:
                out.append(f"{key}={entries[kmap[key_lo]][1]}")
                written_by_sec.setdefault(active_sec, set()).add(key_lo)
                continue
        out.append(line)
    flush_sec(active_sec)

    for sec_lo, (orig_name, entries, _) in remote_secs.items():
        if sec_lo in visited_secs or not entries:
            continue
        out.append("")
        out.append(f"[{orig_name}]")
        for k, v in entries:
            out.append(f"{k}={v}")

    return nl.join(out) + nl


def canonicalize_reaper_kb(raw: str) -> str:
    out: list[str] = []
    for line in split_lines_norm(raw):
        if line.upper().startswith("SCR "):
            last_q = line.rfind('"')
            if last_q > 0:
                prev_q = line.rfind('"', 0, last_q)
                if prev_q >= 0:
                    line = line[: prev_q + 1] + line[prev_q + 1 : last_q].replace("\\", "/") + line[last_q:]
        out.append(line)
    return "\n".join(out) + ("\n" if out else "")


KEY_LINE_RE = re.compile(r"^KEY\s+(-?\d+)\s+(-?\d+)\s+(\S+)\s+(-?\d+)(.*)$", re.IGNORECASE)


def materialize_reaper_kb(remote_canon: str, source_os: str, target_os: str, profile: SyncProfile) -> str:
    nl = "\r\n" if target_os == "windows" else "\n"
    lines = split_lines_norm(remote_canon)
    cross_os = (source_os.lower() != target_os.lower()) and (
        {source_os.lower(), target_os.lower()} == {"windows", "macos"}
    )
    if not cross_os or profile.shortcut_policy == SHORTCUT_VERBATIM:
        return nl.join(lines) + (nl if lines else "")

    occupied: set[tuple[int, int, int]] = set()
    for line in lines:
        m = KEY_LINE_RE.match(line)
        if m:
            occupied.add((int(m.group(4)), int(m.group(1)), int(m.group(2))))

    out: list[str] = []
    for line in lines:
        m = KEY_LINE_RE.match(line)
        if not m:
            out.append(line)
            continue
        fl, ky, cmd, sc, rest = int(m.group(1)), int(m.group(2)), m.group(3), int(m.group(4)), m.group(5)
        new_fl = fl
        if profile.shortcut_policy == SHORTCUT_PHYSICAL:
            has8 = (fl & 8) != 0
            has32 = (fl & 32) != 0
            new_fl &= ~(8 | 32)
            if has8:
                new_fl |= 32
            if has32:
                new_fl |= 8
        elif profile.shortcut_policy == SHORTCUT_LOGICAL:
            if target_os == "macos" and profile.mac_sys_guard:
                # 保护 macOS 系统级 Cmd+H(72) / Cmd+Q(81) / Cmd+M(77)，若为有效绑定则改映射到 macOS Ctrl(32)
                if fl == 9 and ky in (72, 81, 77) and cmd != "0":
                    cand = (fl & ~8) | 32
                    if (sc, cand, ky) not in occupied:
                        new_fl = cand
                        occupied.add((sc, new_fl, ky))
            elif target_os == "windows":
                # macOS Ctrl(32) 在 Windows 上为系统 Win 键，空槽时自动映射为 Ctrl+Alt(8|16)
                if (fl & 32) != 0 and cmd != "0":
                    cand = (fl & ~32) | 8 | 16
                    if (sc, cand, ky) not in occupied:
                        new_fl = cand
                        occupied.add((sc, new_fl, ky))
        out.append(f"KEY {new_fl} {ky} {cmd} {sc}{rest}")
    return nl.join(out) + (nl if out else "")


def materialize_reaper_mouse(remote_canon: str, source_os: str, target_os: str, profile: SyncProfile) -> str:
    nl = "\r\n" if target_os == "windows" else "\n"
    lines = split_lines_norm(remote_canon)
    cross_os = (source_os.lower() != target_os.lower()) and (
        {source_os.lower(), target_os.lower()} == {"windows", "macos"}
    )
    if not cross_os or profile.shortcut_policy == SHORTCUT_VERBATIM:
        return nl.join(lines) + (nl if lines else "")

    occupied: dict[str, set[int]] = {}
    cur_sec = ""
    for line in lines:
        t = line.strip()
        if t.startswith("[") and t.endswith("]"):
            cur_sec = t[1:-1].strip().lower()
            continue
        if line.lower().startswith("mm_") and "=" in line:
            try:
                mask = int(line[3 : line.index("=")])
                occupied.setdefault(cur_sec, set()).add(mask)
            except ValueError:
                pass

    out: list[str] = []
    cur_sec = ""
    for line in lines:
        t = line.strip()
        if t.startswith("[") and t.endswith("]"):
            cur_sec = t[1:-1].strip().lower()
            out.append(line)
            continue
        if line.lower().startswith("mm_") and "=" in line:
            eq = line.index("=")
            try:
                mask = int(line[3:eq])
            except ValueError:
                out.append(line)
                continue
            if 0 <= mask <= 15:
                new_mask = mask
                if profile.shortcut_policy == SHORTCUT_PHYSICAL:
                    has2 = (mask & 2) != 0
                    has8 = (mask & 8) != 0
                    new_mask &= ~(2 | 8)
                    if has2:
                        new_mask |= 8
                    if has8:
                        new_mask |= 2
                elif profile.shortcut_policy == SHORTCUT_LOGICAL and target_os == "windows":
                    if (mask & 8) != 0:
                        cand = (mask & ~8) | 2 | 4
                        used = occupied.setdefault(cur_sec, set())
                        if cand not in used:
                            new_mask = cand
                            used.add(new_mask)
                out.append(f"mm_{new_mask}{line[eq:]}")
                continue
        out.append(line)
    return nl.join(out) + (nl if out else "")


def to_canonical_bytes(raw: bytes, kind: str, res_dir: str, home_dir: str, profile: SyncProfile, os_tag: str) -> bytes:
    if kind == "raw":
        return raw
    txt = raw.decode("utf-8", errors="surrogateescape")
    if kind == "reaper_ini":
        out = canonicalize_reaper_ini(txt, res_dir, home_dir, profile, os_tag)
    elif kind == "reaper_kb":
        out = canonicalize_reaper_kb(txt)
    elif kind == "reaper_mouse":
        out = "\n".join(split_lines_norm(txt)) + "\n"
    elif kind == "rmf_ini":
        lines = []
        for line in split_lines_norm(txt):
            if "=" in line:
                k = line.split("=", 1)[0].strip().lower()
                if k.startswith("s3_") or k == "score_last_dir":
                    continue
            lines.append(canonicalize_paths(line, res_dir, home_dir, profile, os_tag) if profile.adapt_paths else line)
        out = "\n".join(lines) + ("\n" if lines else "")
    elif kind in ("path_ini", "extstate_ini"):
        lines = [
            canonicalize_paths(line, res_dir, home_dir, profile, os_tag) if profile.adapt_paths else line
            for line in split_lines_norm(txt)
        ]
        out = "\n".join(lines) + ("\n" if lines else "")
    else:
        return raw
    return out.encode("utf-8", errors="surrogateescape")


def materialize_bytes(
    remote_canon: bytes,
    local_existing: bytes,
    kind: str,
    source_os: str,
    res_dir: str,
    home_dir: str,
    profile: SyncProfile,
    target_os: str,
) -> bytes:
    if kind == "raw":
        return remote_canon
    nl = "\r\n" if target_os == "windows" else "\n"
    r_txt = remote_canon.decode("utf-8", errors="surrogateescape")
    l_txt = local_existing.decode("utf-8", errors="surrogateescape") if local_existing else ""
    if kind == "reaper_ini":
        out = materialize_merge_reaper_ini(r_txt, l_txt, res_dir, home_dir, profile, target_os)
    elif kind == "reaper_kb":
        out = materialize_reaper_kb(r_txt, source_os, target_os, profile)
    elif kind == "reaper_mouse":
        out = materialize_reaper_mouse(r_txt, source_os, target_os, profile)
    elif kind in ("rmf_ini", "path_ini", "extstate_ini"):
        lines = [
            materialize_paths(line, res_dir, home_dir, profile, target_os) if profile.adapt_paths else line
            for line in split_lines_norm(r_txt)
        ]
        out = nl.join(lines) + (nl if lines else "")
    else:
        return remote_canon
    return out.encode("utf-8", errors="surrogateescape")


# ============================================================================
# v3 整包压缩同步（每平台最新 1~2 份 .tar.gz + 1 份多平台合并包）
# ============================================================================
def sha256_file(path: Path) -> tuple[str, int]:
    h = hashlib.sha256()
    total = 0
    with path.open("rb") as f:
        while True:
            chunk = f.read(262144)
            if not chunk:
                break
            h.update(chunk)
            total += len(chunk)
    return h.hexdigest(), total


def pack_dir_to_targz(stage_dir: Path, out_archive: Path) -> tuple[str, int]:
    with tarfile.open(out_archive, "w:gz", format=tarfile.PAX_FORMAT, encoding="utf-8") as tf:
        tf.add(stage_dir / "manifest.json", arcname="manifest.json")
        files_dir = stage_dir / "files"
        if files_dir.exists():
            tf.add(files_dir, arcname="files")
    return sha256_file(out_archive)


def extract_targz_safe(src_archive: Path, dst_dir: Path) -> None:
    dst_dir.mkdir(parents=True, exist_ok=True)
    dst_resolved = dst_dir.resolve()
    with tarfile.open(src_archive, "r:gz", encoding="utf-8") as tf:
        for member in tf.getmembers():
            if not member.name or member.name.startswith(("/", "\\")):
                continue
            target = (dst_dir / member.name).resolve()
            if not str(target).startswith(str(dst_resolved)):
                continue
            if member.isdir():
                target.mkdir(parents=True, exist_ok=True)
            elif member.isfile():
                target.parent.mkdir(parents=True, exist_ok=True)
                src_f = tf.extractfile(member)
                if src_f is not None:
                    with src_f, target.open("wb") as out_f:
                        shutil.copyfileobj(src_f, out_f, 262144)


def prune_local_package_cache(cache_dir: Path, keep_n: int = 4) -> None:
    if not cache_dir.exists():
        return
    files = sorted([p for p in cache_dir.iterdir() if p.is_file()], key=lambda p: p.stat().st_mtime, reverse=True)
    for old in files[keep_n:]:
        try:
            old.unlink()
        except OSError:
            pass


def load_remote_index(client: S3Client) -> tuple[bool, dict[str, Any], str]:
    ok, status, body, err = client.get_object(INDEX_KEY)
    if ok:
        data = json.loads(body.decode("utf-8"))
        if int(data.get("schemaVersion", 0)) >= 3:
            data.setdefault("retentionPerPlatform", 2)
            data.setdefault("platforms", {})
            return True, data, ""
        return True, {"schemaVersion": 3, "retentionPerPlatform": 2, "merged": None, "platforms": {}}, ""
    if status == 404:
        return True, {"schemaVersion": 3, "retentionPerPlatform": 2, "merged": None, "platforms": {}}, ""
    return False, {}, f"读取 index.json 失败: {err}"


def resolve_slot_entry(index: dict[str, Any], slot_arg: str) -> tuple[dict[str, Any] | None, str]:
    s = (slot_arg or "merged").strip().lower()
    if s in ("", "merged"):
        m = index.get("merged")
        return (m if isinstance(m, dict) and m.get("packageKey") else None), "多平台合并"
    if ":" in s:
        plat, rank_str = s.split(":", 1)
        rank = max(0, int(rank_str))
    else:
        plat, rank = s, 0
    plist = index.get("platforms", {}).get(plat, [])
    if rank < len(plist) and plist[rank].get("packageKey"):
        lbl = f"{plat} {'最新' if rank == 0 else '上一份'}"
        return plist[rank], lbl
    return None, f"{plat}#{rank}"


def download_and_extract_slot(client: S3Client, slot: dict[str, Any], extract_dir: Path) -> tuple[bool, str]:
    cache_dir = local_s3_state_dir() / "s3_cache"
    cache_dir.mkdir(parents=True, exist_ok=True)
    pkg_sha = str(slot.get("packageSha256", "")).strip()
    pkg_key = str(slot.get("packageKey", "")).strip()
    stem = pkg_sha or sha256_bytes(f"{pkg_key}|{slot.get('updatedAt', '')}".encode("utf-8"))
    cached = cache_dir / f"{stem}.tar.gz"

    cache_hit = False
    if pkg_sha and cached.exists():
        got_sha, _ = sha256_file(cached)
        if got_sha == pkg_sha:
            cache_hit = True

    if not cache_hit:
        print(f"[下载] {pkg_key} ...")
        ok, _, body, err = client.get_object(pkg_key)
        if not ok:
            return False, f"下载压缩包失败: {err}"
        if pkg_sha and sha256_bytes(body) != pkg_sha:
            return False, "压缩包 SHA-256 校验失败"
        tmp = cached.with_suffix(".part")
        tmp.write_bytes(body)
        os.replace(tmp, cached)
        prune_local_package_cache(cache_dir, 4)

    extract_targz_safe(cached, extract_dir)
    return True, ""


def prune_local_backups(reaper_dir: Path, keep_n: int) -> None:
    keep = max(1, min(2, int(keep_n)))
    bak_parent = reaper_dir / "rmf-backups" / "s3-sync"
    if not bak_parent.exists():
        return
    snaps = sorted([p for p in bak_parent.iterdir() if p.is_dir()], reverse=True)
    for old in snaps[keep:]:
        shutil.rmtree(old, ignore_errors=True)


def prune_remote_packages(client: S3Client, index: dict[str, Any]) -> int:
    kept_keys: set[str] = set()
    merged = index.get("merged")
    if isinstance(merged, dict) and merged.get("packageKey"):
        kept_keys.add(merged["packageKey"])
    for plist in index.get("platforms", {}).values():
        for entry in plist:
            if isinstance(entry, dict) and entry.get("packageKey"):
                kept_keys.add(entry["packageKey"])

    pruned = 0
    ok_p, pkg_keys, _ = client.list_object_keys("packages/")
    if ok_p:
        for k in pkg_keys:
            if k not in kept_keys:
                dok, _, _ = client.delete_object(k)
                if dok:
                    pruned += 1

    # 顺带清理早期散文件版本遗留的 snapshots/ 与 blobs/
    for legacy_pfx in ("snapshots/", "blobs/"):
        ok_l, old_keys, _ = client.list_object_keys(legacy_pfx)
        if ok_l:
            for k in old_keys[:256]:
                client.delete_object(k)
    return pruned


def print_slots(profile: SyncProfile) -> int:
    client = S3Client(profile)
    ok, idx, err = load_remote_index(client)
    if not ok:
        print(f"[err] {err}", file=sys.stderr)
        return 1
    print(f"保留策略: 每平台最新 {idx.get('retentionPerPlatform', 2)} 份压缩包 + 1 份多平台合并包")
    m = idx.get("merged")
    if isinstance(m, dict) and m.get("packageKey"):
        mb = float(m.get("packageSize", 0)) / (1024.0 * 1024.0)
        print(f"  [merged]     {m.get('updatedAt', '-')} | {mb:.1f} MB | {m.get('fileCount', 0)} 项 | 来源 {m.get('sourceOs', '-')}")
    for plat, plist in idx.get("platforms", {}).items():
        for i, item in enumerate(plist):
            tag = f"{plat}:{i}"
            mb = float(item.get("packageSize", 0)) / (1024.0 * 1024.0)
            print(f"  [{tag:<10}] {item.get('updatedAt', '-')} | {mb:.1f} MB | {item.get('fileCount', 0)} 项 | {item.get('sourceMachine', '')}")
    return 0


# ============================================================================
# 同步主流程（status / push / pull / sync / rollback）
# ============================================================================
def execute_sync(profile: SyncProfile, reaper_dir: Path, mode: str, slot_arg: str = "merged") -> int:
    if not reaper_dir.exists():
        print(f"[err] 未找到 REAPER 资源目录: {reaper_dir}", file=sys.stderr)
        return 1

    os_tag = current_os_tag()
    keep_n = max(1, min(2, int(profile.retention_per_platform)))
    res_dir_str = str(reaper_dir.resolve())
    home_dir_str = str(Path.home().resolve())
    baseline_path = local_s3_state_dir() / "s3_sync_state.json"

    client = S3Client(profile)
    iok, remote_index, ierr = load_remote_index(client)
    if not iok:
        print(f"[err] {ierr}", file=sys.stderr)
        return 1

    if mode == "sync":
        target_slot, slot_label = resolve_slot_entry(remote_index, "merged")
    else:
        target_slot, slot_label = resolve_slot_entry(remote_index, slot_arg)
        if target_slot is None and slot_arg not in ("", "merged"):
            print(f"[err] 未找到云端槽位: {slot_arg}", file=sys.stderr)
            return 1

    with tempfile.TemporaryDirectory(prefix="rmf-s3-v3-") as tmp_root_str:
        tmp_root = Path(tmp_root_str)
        remote_extract = tmp_root / "remote"
        target_manifest: dict[str, Any] = {
            "schemaVersion": 3, "updatedAt": "", "updatedEpoch": 0,
            "sourceOs": os_tag, "sourceMachine": socket.gethostname(), "files": {},
        }
        if target_slot is not None:
            dok, derr = download_and_extract_slot(client, target_slot, remote_extract)
            if not dok:
                print(f"[err] {derr}", file=sys.stderr)
                return 1
            man_path = remote_extract / "manifest.json"
            if not man_path.exists():
                print("[err] 云端压缩包内缺少 manifest.json", file=sys.stderr)
                return 1
            target_manifest = json.loads(man_path.read_text(encoding="utf-8"))

        baseline: dict[str, dict[str, Any]] = {}
        if baseline_path.exists():
            try:
                baseline = json.loads(baseline_path.read_text(encoding="utf-8")).get("files", {})
            except Exception:
                baseline = {}

        # 流式低内存扫描本地
        local_files: dict[str, dict[str, Any]] = {}
        for root, dirs, files in os.walk(reaper_dir):
            rel_root = Path(root).relative_to(reaper_dir)
            rel_root_str = rel_root.as_posix().lower()
            if str(rel_root) == ".":
                keep_dirs = []
                for d in dirs:
                    dl = d.lower()
                    if dl in EXCLUDED_TOP_DIRS:
                        continue
                    if dl in ("colorthemes", "cursors") and not profile.scope.themes:
                        continue
                    if dl in ("scripts", "effects", "data", "midinotenames") and not profile.scope.scripts:
                        continue
                    if dl in ("fxchains", "tracktemplates", "projecttemplates", "presets", "automationitems") and not profile.scope.templates:
                        continue
                    if dl in ("reapack", "reaimgui") and not profile.scope.extensions:
                        continue
                    keep_dirs.append(d)
                dirs[:] = keep_dirs
            elif rel_root_str == "reapack":
                dirs[:] = [d for d in dirs if d.lower() != "cache"]
            elif rel_root_str == "data":
                dirs[:] = [d for d in dirs if d.lower() not in ("toolbar_icons", "track_icons", "amp_models")]

            for fn in files:
                full = Path(root) / fn
                rel = full.relative_to(reaper_dir).as_posix()
                inc, cat, kind = classify_rel_path(rel, profile.scope)
                if not inc:
                    continue
                try:
                    st = full.stat()
                    if st.st_size > MAX_SYNC_FILE_BYTES:
                        continue
                    if rel.lower().startswith("data/") and st.st_size > MAX_DATA_PRESET_BYTES:
                        continue
                    raw = full.read_bytes()
                except OSError:
                    continue
                disk_sha = sha256_bytes(raw)
                canon = to_canonical_bytes(raw, kind, res_dir_str, home_dir_str, profile, os_tag)
                canon_sha = sha256_bytes(canon)
                local_files[rel] = {
                    "path": full, "category": cat, "kind": kind,
                    "diskSha": disk_sha, "canonSha": canon_sha,
                    "size": len(canon), "mtime": int(st.st_mtime),
                }

        remote_files: dict[str, Any] = target_manifest.get("files", {})
        all_paths = sorted(
            set(local_files.keys())
            | {k for k in remote_files.keys() if classify_rel_path(k, profile.scope)[0]}
        )

        plan: list[dict[str, Any]] = []
        skipped = 0
        for rel in all_paths:
            lf = local_files.get(rel)
            rf = remote_files.get(rel)
            bf = baseline.get(rel)
            has_l = lf is not None
            has_r = rf is not None

            l_csha = lf["canonSha"] if has_l else ""
            l_dsha = lf["diskSha"] if has_l else ""
            r_csha = rf.get("sha256", "") if has_r else ""

            same = has_l and has_r and l_csha == r_csha
            l_changed = has_l and (bf is None or l_dsha != bf.get("localDiskSha"))
            r_changed = has_r and (bf is None or r_csha != bf.get("remoteCanonSha"))

            op = "skip"
            if same or (has_l and has_r and not l_changed and not r_changed and mode != "pull"):
                op = "skip"
            elif mode == "push":
                op = "push" if (has_l and (not has_r or l_csha != r_csha)) else "skip"
            elif mode == "pull":
                op = "pull" if (has_r and (not has_l or l_csha != r_csha)) else "skip"
            else:
                if has_l and not has_r:
                    op = "push"
                elif not has_l and has_r:
                    op = "pull"
                elif l_changed and not r_changed:
                    op = "push"
                elif not l_changed and r_changed:
                    op = "pull"
                else:
                    if profile.conflict_policy == CONFLICT_REMOTE:
                        op = "conflict_pull"
                    elif profile.conflict_policy == CONFLICT_LOCAL:
                        op = "conflict_push"
                    else:
                        op = "conflict_pull" if int(rf.get("mtime", 0)) >= int(lf["mtime"]) else "conflict_push"

            if op == "skip":
                skipped += 1
            else:
                plan.append(
                    {
                        "rel": rel, "op": op,
                        "category": (lf["category"] if has_l else rf.get("category", "")),
                        "kind": (lf["kind"] if has_l else rf.get("kind", "raw")),
                        "size": (lf["size"] if has_l else int(rf.get("size", 0))),
                        "sourceOs": (rf.get("sourceOs") or target_manifest.get("sourceOs", os_tag)) if has_r else os_tag,
                    }
                )

        if mode == "status":
            print(f"目标槽位: {slot_label} | 更新时间: {target_manifest.get('updatedAt', '-')}")
            print(f"待变更: {len(plan)} | 已一致: {skipped}")
            for it in plan:
                print(f"  [{it['op']:<13}] ({it['category']:<10}) {it['rel']}")
            return 0

        need_plat_init = (mode == "push") and (not remote_index.get("platforms", {}).get(os_tag)) and bool(local_files)
        if not plan and not need_plat_init:
            print("[ok] 本地与云端已是最新，无需同步。")
            return 0

        push_items = [it for it in plan if it["op"] in ("push", "conflict_push")]
        pull_items = [it for it in plan if it["op"] in ("pull", "conflict_pull")]

        # 1. 本地应用拉取变更（直接从解压目录读取，零额外网络请求）
        backup_root: Path | None = None
        for it in pull_items:
            rel = it["rel"]
            rf = remote_files[rel]
            src_ext = remote_extract / "files" / Path(*rel.split("/"))
            if not src_ext.exists():
                print(f"[err] 解压包中缺少文件: {rel}", file=sys.stderr)
                return 1
            canon_bytes = src_ext.read_bytes()
            if rf.get("sha256") and sha256_bytes(canon_bytes) != rf["sha256"]:
                print(f"[err] SHA-256 校验失败: {rel}", file=sys.stderr)
                return 1

            dst = reaper_dir / Path(*rel.split("/"))
            existing = dst.read_bytes() if dst.exists() else b""
            if dst.exists():
                if backup_root is None:
                    ts = datetime.now().strftime("%Y%m%d_%H%M%S")
                    backup_root = reaper_dir / "rmf-backups" / "s3-sync" / ts
                b_dst = backup_root / Path(*rel.split("/"))
                b_dst.parent.mkdir(parents=True, exist_ok=True)
                shutil.copy2(dst, b_dst)

            final_bytes = materialize_bytes(
                canon_bytes, existing, it["kind"], it["sourceOs"], res_dir_str, home_dir_str, profile, os_tag
            )
            dst.parent.mkdir(parents=True, exist_ok=True)
            tmp = dst.with_name(dst.name + ".rmfs3tmp")
            tmp.write_bytes(final_bytes)
            os.replace(tmp, dst)
            mtime_now = int(dst.stat().st_mtime)
            disk_sha_now = sha256_bytes(final_bytes)
            baseline[rel] = {"localDiskSha": disk_sha_now, "remoteCanonSha": rf.get("sha256", ""), "mtime": mtime_now}
            local_files[rel] = {
                "path": dst, "category": it["category"], "kind": it["kind"],
                "diskSha": disk_sha_now, "canonSha": rf.get("sha256", ""),
                "size": len(canon_bytes), "mtime": mtime_now,
            }

        if backup_root is not None:
            prune_local_backups(reaper_dir, keep_n)

        # 2. 打包整包 .tar.gz 上传（单次 PUT）+ 更新合并包与清理超期旧包
        pruned_pkgs = 0
        pkg_size_bytes = 0
        if push_items or need_plat_init:
            now_utc = datetime.now(timezone.utc)
            snap_id = now_utc.strftime("%Y%m%dT%H%M%SZ")
            now_iso = now_utc.strftime("%Y-%m-%dT%H:%M:%SZ")
            now_epoch = int(now_utc.timestamp())
            machine = socket.gethostname()

            stage_plat = tmp_root / "stage_plat"
            stage_plat_files = stage_plat / "files"
            stage_plat_files.mkdir(parents=True, exist_ok=True)

            plat_man_files: dict[str, Any] = {}
            for rel, lf in local_files.items():
                dst_f = stage_plat_files / Path(*rel.split("/"))
                dst_f.parent.mkdir(parents=True, exist_ok=True)
                if lf["kind"] == "raw":
                    shutil.copy2(lf["path"], dst_f)
                else:
                    raw = lf["path"].read_bytes()
                    dst_f.write_bytes(to_canonical_bytes(raw, lf["kind"], res_dir_str, home_dir_str, profile, os_tag))
                plat_man_files[rel] = {
                    "sha256": lf["canonSha"], "size": lf["size"], "mtime": lf["mtime"],
                    "category": lf["category"], "kind": lf["kind"], "sourceOs": os_tag,
                }

            plat_manifest = {
                "schemaVersion": 3, "updatedAt": now_iso, "updatedEpoch": now_epoch,
                "sourceOs": os_tag, "sourceMachine": machine, "files": plat_man_files,
            }
            (stage_plat / "manifest.json").write_text(
                json.dumps(plat_manifest, indent=2, ensure_ascii=False) + "\n", encoding="utf-8"
            )

            print(f"[打包] 压缩 {os_tag} 配置包 ({len(plat_man_files)} 个文件)...")
            plat_archive = tmp_root / f"{os_tag}.tar.gz"
            plat_sha, plat_size = pack_dir_to_targz(stage_plat, plat_archive)
            pkg_size_bytes = plat_size

            plat_pkg_key = f"packages/{os_tag}/{snap_id}.tar.gz"
            print(f"[上传] {plat_pkg_key} ({plat_size / (1024 * 1024):.1f} MB)...")
            pok, _, perr = client.put_object(plat_pkg_key, plat_archive.read_bytes(), "application/gzip")
            if not pok:
                print(f"[err] 上传 {os_tag} 压缩包失败: {perr}", file=sys.stderr)
                return 1

            cache_dir = local_s3_state_dir() / "s3_cache"
            cache_dir.mkdir(parents=True, exist_ok=True)
            shutil.copy2(plat_archive, cache_dir / f"{plat_sha}.tar.gz")

            for it in push_items:
                lf = local_files[it["rel"]]
                baseline[it["rel"]] = {"localDiskSha": lf["diskSha"], "remoteCanonSha": lf["canonSha"], "mtime": lf["mtime"]}

            will_update_merged = (mode == "sync") or (mode == "push" and profile.update_merged_on_push)
            if will_update_merged:
                merged_dir: Path | None = None
                merged_man: dict[str, Any] = {}
                if target_slot is not None and target_slot.get("slotType") == "merged":
                    merged_dir = remote_extract
                    merged_man = dict(target_manifest)
                elif isinstance(remote_index.get("merged"), dict) and remote_index["merged"].get("packageKey"):
                    m_base = tmp_root / "merged_base"
                    mok, _ = download_and_extract_slot(client, remote_index["merged"], m_base)
                    if mok and (m_base / "manifest.json").exists():
                        merged_dir = m_base
                        merged_man = json.loads((m_base / "manifest.json").read_text(encoding="utf-8"))

                foreign_only = any(k not in local_files for k in merged_man.get("files", {}).keys())
                merged_archive = plat_archive
                merged_sha, merged_size = plat_sha, plat_size
                merged_count = len(plat_man_files)

                if foreign_only and merged_dir is not None:
                    print("[合并] 打包多平台合并配置包...")
                    pushed_rels = {it["rel"] for it in push_items}
                    m_files = merged_man.setdefault("files", {})
                    for rel, lf in local_files.items():
                        if rel in pushed_rels or rel not in m_files:
                            dst_m = merged_dir / "files" / Path(*rel.split("/"))
                            dst_m.parent.mkdir(parents=True, exist_ok=True)
                            shutil.copy2(stage_plat_files / Path(*rel.split("/")), dst_m)
                            m_files[rel] = plat_man_files[rel]
                    merged_man["schemaVersion"] = 3
                    merged_man["updatedAt"] = now_iso
                    merged_man["updatedEpoch"] = now_epoch
                    merged_man["sourceOs"] = os_tag
                    merged_man["sourceMachine"] = machine
                    (merged_dir / "manifest.json").write_text(
                        json.dumps(merged_man, indent=2, ensure_ascii=False) + "\n", encoding="utf-8"
                    )
                    merged_archive = tmp_root / "merged.tar.gz"
                    merged_sha, merged_size = pack_dir_to_targz(merged_dir, merged_archive)
                    merged_count = len(m_files)
                    shutil.copy2(merged_archive, cache_dir / f"{merged_sha}.tar.gz")

                print(f"[上传] {MERGED_PACKAGE_KEY} ({merged_size / (1024 * 1024):.1f} MB)...")
                mok2, _, merr2 = client.put_object(MERGED_PACKAGE_KEY, merged_archive.read_bytes(), "application/gzip")
                if not mok2:
                    print(f"[err] 上传多平台合并包失败: {merr2}", file=sys.stderr)
                    return 1
                remote_index["merged"] = {
                    "id": "merged", "slotType": "merged", "packageKey": MERGED_PACKAGE_KEY,
                    "packageSha256": merged_sha, "packageSize": merged_size,
                    "updatedAt": now_iso, "updatedEpoch": now_epoch,
                    "sourceOs": os_tag, "sourceMachine": machine, "fileCount": merged_count,
                }

            prune_local_package_cache(cache_dir, 4)

            plats = remote_index.setdefault("platforms", {})
            plist = list(plats.get(os_tag, []))
            plist.insert(
                0,
                {
                    "id": snap_id, "slotType": os_tag, "packageKey": plat_pkg_key,
                    "packageSha256": plat_sha, "packageSize": plat_size,
                    "updatedAt": now_iso, "updatedEpoch": now_epoch,
                    "sourceOs": os_tag, "sourceMachine": machine, "fileCount": len(plat_man_files),
                },
            )
            plats[os_tag] = plist[:keep_n]
            for pk in list(plats.keys()):
                plats[pk] = plats[pk][:keep_n]

            remote_index["schemaVersion"] = 3
            remote_index["retentionPerPlatform"] = keep_n
            iok2, _, ierr2 = client.put_object(
                INDEX_KEY,
                (json.dumps(remote_index, indent=2, ensure_ascii=False) + "\n").encode("utf-8"),
                "application/json",
            )
            if not iok2:
                print(f"[err] 更新 index.json 失败: {ierr2}", file=sys.stderr)
                return 1

            pruned_pkgs = prune_remote_packages(client, remote_index)

        tmp_b = baseline_path.with_suffix(".json.tmp")
        tmp_b.write_text(json.dumps({"files": baseline}, indent=2, ensure_ascii=False) + "\n", encoding="utf-8")
        os.replace(tmp_b, baseline_path)

        msg = f"[ok] 同步完成（{slot_label}）：上传 {len(push_items)}，拉取 {len(pull_items)}，跳过 {skipped}"
        if pkg_size_bytes > 0:
            msg += f"，压缩包 {pkg_size_bytes / (1024 * 1024):.1f} MB"
        if pruned_pkgs > 0:
            msg += f"，已清理 {pruned_pkgs} 旧包"
        print(msg)
        if backup_root:
            print(f"     已创建本地回滚快照（仅保留最新 {keep_n} 份）: {backup_root}")
        return 0


def rollback_latest(reaper_dir: Path) -> int:
    bak_parent = reaper_dir / "rmf-backups" / "s3-sync"
    if not bak_parent.exists():
        print("[err] 无可用的回滚快照", file=sys.stderr)
        return 1
    snaps = sorted([p for p in bak_parent.iterdir() if p.is_dir()], reverse=True)
    if not snaps:
        print("[err] 无可用的回滚快照", file=sys.stderr)
        return 1
    latest = snaps[0]
    restored = 0
    for src in latest.rglob("*"):
        if not src.is_file():
            continue
        rel = src.relative_to(latest)
        dst = reaper_dir / rel
        dst.parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(src, dst)
        restored += 1
    print(f"[ok] 已恢复 {restored} 个文件（快照 {latest.name}）")
    return 0


def interactive_init(config_path: Path | None) -> int:
    p = load_profile(config_path)
    print(f"配置 RMF S3 跨平台同步（当前系统: {current_os_tag()}）")
    p.endpoint = input(f"Endpoint [{p.endpoint}]: ").strip() or p.endpoint
    p.region = input(f"Region [{p.region or 'auto'}]: ").strip() or p.region or "auto"
    p.bucket = input(f"Bucket [{p.bucket}]: ").strip() or p.bucket
    p.prefix = (input(f"Prefix [{p.prefix}]: ").strip() or p.prefix).strip("/")
    p.access_key = input(f"Access Key [{p.access_key}]: ").strip() or p.access_key
    sec = getpass.getpass("Secret Key (留空保持不变): ").strip()
    if sec:
        p.secret_key = sec
    ps = input(f"使用 Path-Style? (y/n) [{'y' if p.path_style else 'n'}]: ").strip().lower()
    if ps in ("y", "yes", "1"):
        p.path_style = True
    elif ps in ("n", "no", "0"):
        p.path_style = False
    sc = input(f"快捷键映射 0=逻辑主键(Ctrl<->Cmd) 1=物理键位(Ctrl<->Ctrl) 2=原样 [{p.shortcut_policy}]: ").strip()
    if sc in ("0", "1", "2"):
        p.shortcut_policy = int(sc)
    ret = input(f"每平台保留份数 (1 或 2，额外始终保留 1 份多平台合并配置) [{p.retention_per_platform}]: ").strip()
    if ret in ("1", "2"):
        p.retention_per_platform = int(ret)
    saved = save_profile(p, config_path)
    print(f"[ok] 已保存本地配置（不会上传到 S3）: {saved}")
    return 0


def main() -> int:
    parser = argparse.ArgumentParser(description="ReaperModFramework S3 跨平台配置同步工具 (Windows / macOS)")
    parser.add_argument("command", choices=["init", "test", "slots", "status", "push", "pull", "sync", "rollback"])
    parser.add_argument("--reaper-dir", type=Path, default=None, help="REAPER 资源目录（默认自动检测）")
    parser.add_argument("--config", type=Path, default=None, help="本地 S3 配置文件路径")
    parser.add_argument("--slot", default="merged", help="目标云端槽位：merged / windows / windows:1 / macos / macos:1")
    parser.add_argument("--keep", type=int, choices=[1, 2], default=None, help="本次每平台保留份数（1 或 2）")
    parser.add_argument("--themes", action="store_true", help="本次包含 ColorThemes / Cursors")
    args = parser.parse_args()

    reaper_dir = args.reaper_dir or default_reaper_resource_dir()
    if args.command == "init":
        return interactive_init(args.config)
    if args.command == "rollback":
        return rollback_latest(reaper_dir)

    profile = load_profile(args.config)
    if args.themes:
        profile.scope.themes = True
    if args.keep is not None:
        profile.retention_per_platform = args.keep

    if args.command == "test":
        ok, status, err = S3Client(profile).test_connection()
        if ok:
            print(f"[ok] S3 连接成功 (HTTP {status})")
            return 0
        print(f"[err] S3 连接失败: {err}", file=sys.stderr)
        return 1

    if args.command == "slots":
        return print_slots(profile)

    return execute_sync(profile, reaper_dir, args.command, args.slot)


if __name__ == "__main__":
    sys.exit(main())
