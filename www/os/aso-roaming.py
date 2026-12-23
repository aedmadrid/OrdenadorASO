#!/usr/bin/env python3
"""aso-roaming — cuentas locales por persona de VerificASO y roaming P2P.

Cada PC guarda como mucho UNA copia de los datos de cada persona. Mientras la
persona NO tiene sesión, sus datos están en un archivo cifrado
(`/ASO/roaming/secure/<u_...>.tar.zst.enc`) y no existe ni home ni usuario
Linux. Al iniciar sesión se descifra en `/ASO/usuarios/<u_...>` (0700, solo esa
persona) y al cerrar sesión se vuelve a cifrar y se borran home y usuario.

- Socket local (root:greeter): prepare / gc / status / seal.
- Socket de sesión (0666, autenticado por SO_PEERCRED): session_end.
- API LAN autenticada con HMAC-SHA256 usando /etc/aso-roaming/cluster.key.
- La clave de cifrado de cada home se deriva de cluster.key + profileId.
"""
from __future__ import annotations

import grp
import hashlib
import hmac
import json
import os
import pwd
import shutil
import socket
import socketserver
import struct
import subprocess
import sys
import tarfile
import tempfile
import threading
import time
import urllib.error
import urllib.request
from datetime import datetime, timedelta, timezone
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
from typing import Any
from urllib.parse import quote, urlparse

RETENTION_DAYS = int(os.environ.get("ASO_RETENTION_DAYS", "30"))
LOCK = threading.RLock()
TAR_EXCLUDES = [
    ".cache",
    ".local/share/Trash",
    ".config/chromium/*/Cache",
    ".config/chromium/*/Code Cache",
    ".config/chromium/*/GPUCache",
    ".mozilla/firefox/*/cache2",
    ".Trash-*",
]
ARCHIVE_MAGIC = b"ASOHOME1"

CONFIG_PATH = Path(os.environ.get("ASO_ROAMING_CONFIG", "/etc/aso-roaming/config.json"))
STORAGE_DIR = Path(os.environ.get("ASO_ROAMING_STORAGE", "/ASO/roaming"))
HOMES_DIR = Path(os.environ.get("ASO_ROAMING_HOMES", "/ASO/usuarios"))
CONTROL_SOCKET = Path(os.environ.get("ASO_ROAMING_SOCKET", "/run/aso-roaming/control.sock"))
SESSION_SOCKET = Path(os.environ.get("ASO_SESSION_SOCKET", "/run/aso-roaming/session.sock"))
KEY_FILE = Path(os.environ.get("ASO_CLUSTER_KEY_FILE", "/etc/aso-roaming/cluster.key"))
NODE_ID = os.environ.get("ASO_NODE_ID") or socket.gethostname()
PORT = int(os.environ.get("ASO_ROAMING_PORT", "8787"))


def now_iso() -> str:
    return datetime.now(timezone.utc).isoformat()


def parse_iso(value: str | None) -> datetime | None:
    if not value:
        return None
    try:
        return datetime.fromisoformat(value.replace("Z", "+00:00"))
    except ValueError:
        return None


def log(message: str) -> None:
    print(f"[aso-roaming] {message}", flush=True)


def archive_dir() -> Path:
    return STORAGE_DIR / "secure"


def ensure_dirs() -> None:
    STORAGE_DIR.mkdir(parents=True, exist_ok=True)
    (STORAGE_DIR / "users").mkdir(parents=True, exist_ok=True)
    archive_dir().mkdir(parents=True, exist_ok=True)
    HOMES_DIR.mkdir(parents=True, exist_ok=True)
    os.chmod(STORAGE_DIR, 0o700)
    os.chmod(STORAGE_DIR / "users", 0o700)
    os.chmod(archive_dir(), 0o700)
    os.chmod(HOMES_DIR, 0o711)
    if not KEY_FILE.exists():
        KEY_FILE.parent.mkdir(parents=True, exist_ok=True)
        KEY_FILE.write_text(hashlib.sha256(os.urandom(32)).hexdigest())
        os.chmod(KEY_FILE, 0o600)
        log("cluster.key creado; cópialo al resto de PCs para habilitar el P2P")


def cluster_key() -> bytes:
    try:
        return KEY_FILE.read_text().strip().encode()
    except OSError:
        return b""


def local_user_for(profile_id: str) -> str:
    return "u_" + profile_id.replace("-", "").lower()[:20]


def profile_file(profile_id: str) -> Path:
    return STORAGE_DIR / "users" / f"{local_user_for(profile_id)}.json"


def archive_file(local_user: str) -> Path:
    return archive_dir() / f"{local_user}.tar.zst.enc"


def read_meta(profile_id: str) -> dict[str, Any] | None:
    path = profile_file(profile_id)
    if not path.exists():
        return None
    try:
        return json.loads(path.read_text())
    except (OSError, ValueError):
        return None


def write_meta(meta: dict[str, Any]) -> None:
    path = profile_file(meta["profile_id"])
    tmp = path.with_suffix(".tmp")
    tmp.write_text(json.dumps(meta, ensure_ascii=False, indent=2))
    os.chmod(tmp, 0o600)
    tmp.replace(path)


def list_meta() -> list[dict[str, Any]]:
    out = []
    for path in (STORAGE_DIR / "users").glob("*.json"):
        try:
            out.append(json.loads(path.read_text()))
        except (OSError, ValueError):
            continue
    return out


def run(cmd: list[str], **kwargs: Any) -> subprocess.CompletedProcess:
    return subprocess.run(cmd, text=True, capture_output=True, **kwargs)


def user_exists(name: str) -> bool:
    try:
        pwd.getpwnam(name)
        return True
    except KeyError:
        return False


def user_active(name: str) -> bool:
    if not user_exists(name):
        return False
    try:
        res = run(["loginctl", "show-user", name, "-p", "State", "--value"], timeout=3)
        return res.returncode == 0 and res.stdout.strip() in ("active", "closing")
    except Exception:
        try:
            res = run(["pgrep", "-u", name], timeout=2)
            return res.returncode == 0 and bool(res.stdout.strip())
        except Exception:
            return False


def home_of(name: str) -> Path:
    return HOMES_DIR / name


# ── Cifrado de archivos por usuario ─────────────────────────────────────────

def derive_keys(profile_id: str) -> tuple[str, bytes]:
    master = cluster_key()
    enc_key = hmac.new(master, b"aso-home-enc-v1:" + profile_id.encode(), hashlib.sha256).hexdigest()
    mac_key = hmac.new(master, b"aso-home-mac-v1:" + profile_id.encode(), hashlib.sha256).digest()
    return enc_key, mac_key


def encrypt_file(plain: Path, out: Path, profile_id: str) -> None:
    enc_key, mac_key = derive_keys(profile_id)
    iv = os.urandom(16)
    header = ARCHIVE_MAGIC + iv
    mac = hmac.new(mac_key, header, hashlib.sha256)
    tmp = out.with_suffix(out.suffix + ".tmp")
    proc = subprocess.Popen(
        ["openssl", "enc", "-aes-256-ctr", "-K", enc_key, "-iv", iv.hex(), "-in", str(plain)],
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
    )
    try:
        assert proc.stdout is not None
        with open(tmp, "wb") as fh:
            fh.write(header)
            while True:
                chunk = proc.stdout.read(1024 * 1024)
                if not chunk:
                    break
                fh.write(chunk)
                mac.update(chunk)
            fh.write(mac.digest())
        stderr = proc.stderr.read().decode() if proc.stderr else ""
        if proc.wait() != 0:
            raise RuntimeError(f"openssl cifrado falló: {stderr.strip()}")
        os.chmod(tmp, 0o600)
        tmp.replace(out)
    except Exception:
        try:
            tmp.unlink()
        except OSError:
            pass
        raise


def decrypt_file(src: Path, out: Path, profile_id: str) -> None:
    enc_key, mac_key = derive_keys(profile_id)
    raw = src.read_bytes()
    if len(raw) < len(ARCHIVE_MAGIC) + 16 + 32 or not raw.startswith(ARCHIVE_MAGIC):
        raise RuntimeError("archivo cifrado con formato inválido")
    header = raw[: len(ARCHIVE_MAGIC) + 16]
    iv = header[len(ARCHIVE_MAGIC):]
    ciphertext = raw[len(header):-32]
    stored_mac = raw[-32:]
    expected_mac = hmac.new(mac_key, header, hashlib.sha256)
    expected_mac.update(ciphertext)
    if not hmac.compare_digest(stored_mac, expected_mac.digest()):
        raise RuntimeError("clave de cluster incorrecta o archivo dañado")
    proc = subprocess.run(
        ["openssl", "enc", "-d", "-aes-256-ctr", "-K", enc_key, "-iv", iv.hex()],
        input=ciphertext,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
    )
    if proc.returncode != 0:
        raise RuntimeError(f"openssl descifrado falló: {proc.stderr.decode().strip()}")
    out.write_bytes(proc.stdout)


def make_home_tar(home: Path, tar_path: Path) -> None:
    cmd = ["tar", "--zstd", "-cf", str(tar_path), "-C", str(home)]
    for pattern in TAR_EXCLUDES:
        cmd.append(f"--exclude={pattern}")
    cmd.append(".")
    res = run(cmd)
    if res.returncode != 0:
        raise RuntimeError(f"tar falló: {res.stderr.strip()}")


def extract_home_tar(tar_path: Path, local_user: str) -> None:
    home = home_of(local_user)
    if home.exists():
        shutil.rmtree(home)
    home.mkdir(parents=True, exist_ok=True)
    os.chmod(home, 0o700)
    res = run(["tar", "--zstd", "-xf", str(tar_path), "-C", str(home), "--no-same-owner"])
    if res.returncode != 0:
        shutil.rmtree(home, ignore_errors=True)
        raise RuntimeError(f"tar falló: {res.stderr.strip()}")
    ensure_home_ownership(local_user)


# ── Cuentas Linux ───────────────────────────────────────────────────────────

def group_exists(name: str) -> bool:
    try:
        grp.getgrnam(name)
        return True
    except KeyError:
        return False


def create_linux_user(profile_id: str, username: str, display_name: str) -> str:
    local_user = local_user_for(profile_id)
    home = home_of(local_user)
    if not user_exists(local_user):
        # Un userdel anterior pudo dejar el grupo privado huérfano.
        if group_exists(local_user):
            run(["groupdel", local_user])
        home.mkdir(parents=True, exist_ok=True)
        os.chmod(home, 0o700)
        groups = []
        try:
            existing = {line.split(":")[0] for line in Path("/etc/group").read_text().splitlines() if ":" in line}
        except OSError:
            existing = set()
        for group in ("audio", "video", "render", "input", "networkmanager", "lp", "plugdev"):
            if group in existing:
                groups.append(group)
        gecos = (display_name or username or local_user).replace(":", " ").strip()[:120]
        cmd = ["useradd", "-M", "-d", str(home), "-s", "/bin/bash", "-c", gecos, "--user-group"]
        if groups:
            cmd += ["-G", ",".join(groups)]
        cmd.append(local_user)
        res = run(cmd)
        if res.returncode != 0:
            raise RuntimeError(f"useradd falló: {res.stderr.strip()}")
        run(["passwd", "-l", local_user])
    home.mkdir(parents=True, exist_ok=True)
    os.chmod(home, 0o700)
    ensure_home_ownership(local_user)
    return local_user


def ensure_home_ownership(local_user: str) -> None:
    home = home_of(local_user)
    try:
        pw = pwd.getpwnam(local_user)
    except KeyError:
        return
    for root, dirs, files in os.walk(home):
        try:
            os.chown(root, pw.pw_uid, pw.pw_gid)
        except OSError:
            pass
        for item in dirs + files:
            try:
                os.chown(os.path.join(root, item), pw.pw_uid, pw.pw_gid)
            except OSError:
                pass


def remove_linux_account(local_user: str) -> None:
    home = home_of(local_user)
    if user_exists(local_user):
        run(["pkill", "-TERM", "-u", local_user])
        time.sleep(0.3)
        run(["pkill", "-KILL", "-u", local_user])
        for _ in range(10):
            run(["userdel", local_user])
            if not user_exists(local_user):
                break
            time.sleep(0.2)
    if group_exists(local_user):
        run(["groupdel", local_user])
    if home.exists() and str(home.resolve()).startswith(str(HOMES_DIR.resolve())):
        shutil.rmtree(home, ignore_errors=True)


def purge_local(profile_id: str) -> None:
    meta = read_meta(profile_id)
    local_user = (meta or {}).get("local_user") or local_user_for(profile_id)
    remove_linux_account(local_user)
    meta_path = profile_file(profile_id)
    for path in (meta_path, meta_path.with_suffix(".tmp"), archive_file(local_user)):
        try:
            path.unlink()
        except OSError:
            pass


# ── Cifrar/descifrar home y caducidad ───────────────────────────────────────

def seal_user(profile_id: str, force: bool = False) -> bool:
    """Cifra el home activo a archivo y borra home/usuario Linux."""
    with LOCK:
        meta = read_meta(profile_id)
        if not meta:
            return False
        local_user = meta["local_user"]
        home = home_of(local_user)
        if not (home.exists() or user_exists(local_user)):
            return False
        if not force and user_active(local_user):
            return False
        tmpdir = Path(tempfile.mkdtemp(prefix="aso-seal-", dir=str(STORAGE_DIR)))
        try:
            tar_path = tmpdir / "home.tar.zst"
            make_home_tar(home, tar_path)
            encrypt_file(tar_path, archive_file(local_user), profile_id)
            remove_linux_account(local_user)
            meta["sealed"] = True
            meta["last_seen"] = now_iso()
            write_meta(meta)
            log(f"datos cifrados y cuenta local retirada: {local_user}")
            return True
        finally:
            shutil.rmtree(tmpdir, ignore_errors=True)


def open_local_archive(profile_id: str, username: str, display_name: str) -> str:
    local_user = local_user_for(profile_id)
    arch = archive_file(local_user)
    tmpdir = Path(tempfile.mkdtemp(prefix="aso-open-", dir=str(STORAGE_DIR)))
    try:
        tar_path = tmpdir / "home.tar.zst"
        decrypt_file(arch, tar_path, profile_id)
        create_linux_user(profile_id, username, display_name)
        extract_home_tar(tar_path, local_user)
        return local_user
    finally:
        shutil.rmtree(tmpdir, ignore_errors=True)


def purge_if_expired(meta: dict[str, Any]) -> bool:
    last = parse_iso(meta.get("last_login"))
    if last is None:
        return False
    if datetime.now(timezone.utc) - last <= timedelta(days=RETENTION_DAYS):
        return False
    local_user = meta.get("local_user", "")
    if local_user and home_of(local_user).exists() and user_active(local_user):
        return False
    purge_local(meta["profile_id"])
    log(f"caducado y borrado: {local_user} ({meta['profile_id']})")
    return True


def gc() -> int:
    removed = 0
    with LOCK:
        for meta in list_meta():
            if purge_if_expired(meta):
                removed += 1
    return removed


def seal_inactive() -> int:
    sealed = 0
    with LOCK:
        for meta in list_meta():
            local_user = meta.get("local_user", "")
            if not local_user:
                continue
            home = home_of(local_user)
            if not (home.exists() or user_exists(local_user)):
                continue
            prepared = parse_iso(meta.get("last_prepared"))
            if prepared and (datetime.now(timezone.utc) - prepared).total_seconds() < 120:
                continue
            if seal_user(meta["profile_id"], force=False):
                sealed += 1
    return sealed


# ── Descubrimiento de peers ─────────────────────────────────────────────────

_discovery_cache: tuple[float, list[str]] = (0.0, [])


def configured_peers() -> list[str]:
    peers: list[str] = []
    try:
        cfg = json.loads(CONFIG_PATH.read_text())
        peers.extend(str(p) for p in cfg.get("peers", []))
    except (OSError, ValueError):
        pass
    env_peers = os.environ.get("ASO_PEERS", "")
    if env_peers:
        peers.extend(p.strip() for p in env_peers.split(",") if p.strip())
    return peers


def mdns_peers() -> list[str]:
    try:
        res = run(["avahi-browse", "-rtp", "_aso-roaming._tcp"], timeout=3)
    except Exception:
        return []
    own = {NODE_ID, socket.gethostname()}
    out: list[str] = []
    for line in res.stdout.splitlines():
        if not line.startswith("="):
            continue
        parts = line.split(";")
        if len(parts) < 9:
            continue
        host = parts[6].rstrip(".")
        addr = parts[7]
        port = parts[8]
        short = host.split(".")[0]
        if host in own or short in own:
            continue
        if addr in ("127.0.0.1", "::1"):
            continue
        out.append(f"http://{addr}:{port}")
    return out


def peers() -> list[str]:
    global _discovery_cache
    cached_at, cached = _discovery_cache
    if time.time() - cached_at > 10:
        seen: list[str] = []
        for peer in configured_peers() + mdns_peers():
            if not peer.startswith("http"):
                peer = f"http://{peer}"
            peer = peer.rstrip("/")
            if peer not in seen:
                seen.append(peer)
        cached = seen
        _discovery_cache = (time.time(), cached)
    return cached


# ── Cliente LAN autenticado ──────────────────────────────────────────────────

def _sign(method: str, path: str, ts: str, body: bytes) -> str:
    msg = f"{method}\n{path}\n{ts}\n".encode() + body
    return hmac.new(cluster_key(), msg, hashlib.sha256).hexdigest()


def peer_request(method: str, peer: str, path: str, body: bytes | None = None, timeout: float = 15) -> tuple[int, bytes, dict[str, str]]:
    body = body or b""
    ts = str(int(time.time()))
    headers = {
        "X-ASO-Timestamp": ts,
        "X-ASO-Signature": _sign(method, path, ts, body),
        "X-ASO-Node": NODE_ID,
    }
    if body:
        headers["Content-Type"] = "application/json"
    req = urllib.request.Request(peer + path, data=body if method != "GET" else None, headers=headers, method=method)
    try:
        with urllib.request.urlopen(req, timeout=timeout) as resp:
            return resp.status, resp.read(), dict(resp.headers)
    except urllib.error.HTTPError as err:
        return err.code, err.read(), dict(err.headers)
    except Exception:
        return 0, b"", {}


def peer_json(method: str, peer: str, path: str, payload: dict[str, Any] | None = None, timeout: float = 5) -> tuple[int, dict[str, Any]]:
    body = json.dumps(payload).encode() if payload is not None else b""
    status, raw, _ = peer_request(method, peer, path, body, timeout=timeout)
    if status == 0:
        return 0, {}
    try:
        return status, json.loads(raw.decode())
    except Exception:
        return status, {}


def find_source_peer(profile_id: str) -> tuple[str | None, dict[str, Any] | None]:
    best: tuple[datetime, str, dict[str, Any]] | None = None
    for peer in peers():
        status, data = peer_json("GET", peer, f"/peer/user/{quote(profile_id)}")
        if status != 200 or not data.get("exists"):
            continue
        last = parse_iso(data.get("last_login"))
        if last is None:
            last = datetime.min.replace(tzinfo=timezone.utc)
        if best is None or last > best[0]:
            best = (last, peer, data)
    if best is None:
        return None, None
    return best[1], best[2]


def active_elsewhere(profile_id: str) -> str | None:
    for peer in peers():
        status, data = peer_json("GET", peer, f"/peer/user/{quote(profile_id)}")
        if status == 200 and data.get("exists") and data.get("active"):
            return str(data.get("node_id") or peer)
    return None


def download_archive_from_peer(peer: str, profile_id: str, dest: Path) -> str:
    path = f"/peer/export/{quote(profile_id)}"
    status, body, headers = peer_request("GET", peer, path, timeout=120)
    if status != 200:
        raise RuntimeError(f"export falló en {peer}: HTTP {status}")
    token = headers.get("X-ASO-Transfer-Token") or headers.get("x-aso-transfer-token") or ""
    if not token:
        raise RuntimeError("export sin token de transferencia")
    tmp = dest.with_suffix(dest.suffix + ".tmp")
    tmp.write_bytes(body)
    os.chmod(tmp, 0o600)
    tmp.replace(dest)
    return token


# ── Preparar sesión ──────────────────────────────────────────────────────────

def prepare_session(profile_id: str, username: str = "", display_name: str = "") -> dict[str, Any]:
    if not profile_id:
        return {"ok": False, "error": "profile_id_vacio"}
    with LOCK:
        gc()
        meta = read_meta(profile_id)
        local_user = local_user_for(profile_id)
        home = home_of(local_user)
        source = "local"

        if meta and home.exists() and user_exists(local_user):
            os.chmod(home, 0o700)
            meta.update({
                "username": username or meta.get("username") or "",
                "display_name": display_name or meta.get("display_name") or "",
                "last_login": now_iso(),
                "last_prepared": now_iso(),
                "sealed": False,
            })
            write_meta(meta)
            ensure_home_ownership(local_user)
            return {"ok": True, "local_user": local_user, "home": str(home), "source": "local"}

        if meta or profile_file(profile_id).exists():
            # Metadatos sin home activo: puede quedar un archivo cifrado local.
            pass
        elif user_exists(local_user):
            remove_linux_account(local_user)

        active_on = active_elsewhere(profile_id)
        if active_on:
            return {"ok": False, "error": "active_elsewhere", "active_on": active_on}

        arch = archive_file(local_user)
        if meta and arch.exists():
            try:
                open_local_archive(profile_id, username or meta.get("username", ""), display_name or meta.get("display_name", ""))
                source = "local-archive"
            except Exception as exc:
                # No borrar el archivo cifrado ni los metadatos: es la única
                # copia de los datos del usuario. Se reintentará al reabrir.
                log(f"fallo abriendo archivo local de {profile_id}: {exc}")
                remove_linux_account(local_user)
                return {"ok": False, "error": "decrypt_failed", "detail": str(exc)}
        else:
            source_peer, source_meta = find_source_peer(profile_id)
            if source_peer and source_meta:
                try:
                    token = download_archive_from_peer(source_peer, profile_id, arch)
                    open_local_archive(profile_id, username, display_name)
                    peer_json(
                        "POST",
                        source_peer,
                        f"/peer/transfer_complete/{quote(profile_id)}",
                        {"token": token},
                    )
                    source = f"peer:{source_peer}"
                except Exception as exc:
                    log(f"fallo transfiriendo {profile_id} desde {source_peer}: {exc}")
                    # Solo se borra lo parcial; el emisor conserva su copia
                    # hasta recibir transfer_complete.
                    arch.unlink(missing_ok=True)
                    remove_linux_account(local_user)
                    if profile_file(profile_id).exists() and not meta:
                        profile_file(profile_id).unlink(missing_ok=True)
                    return {"ok": False, "error": "transfer_failed", "detail": str(exc)}
            else:
                if meta:
                    purge_local(profile_id)
                create_linux_user(profile_id, username, display_name)

        meta = {
            "profile_id": profile_id,
            "local_user": local_user,
            "username": username or (meta or {}).get("username", ""),
            "display_name": display_name or (meta or {}).get("display_name", ""),
            "last_login": now_iso(),
            "last_prepared": now_iso(),
            "sealed": False,
        }
        write_meta(meta)
        return {"ok": True, "local_user": local_user, "home": str(home), "source": source}


# ── API LAN ──────────────────────────────────────────────────────────────────

pending_transfers: dict[str, str] = {}


class PeerHandler(BaseHTTPRequestHandler):
    server_version = "aso-roaming/1.0"

    def log_message(self, fmt: str, *args: Any) -> None:
        log(f"lan {self.address_string()} {fmt % args}")

    def _authorized(self) -> bool:
        key = cluster_key()
        if not key:
            return False
        ts = self.headers.get("X-ASO-Timestamp", "")
        sig = self.headers.get("X-ASO-Signature", "")
        try:
            if abs(time.time() - int(ts)) > 300:
                return False
        except ValueError:
            return False
        length = int(self.headers.get("Content-Length", "0") or 0)
        body = self.rfile.read(length) if length else b""
        expected = _sign(self.command, self.path, ts, body)
        if not hmac.compare_digest(sig, expected):
            return False
        self._body = body
        return True

    def _json(self, data: dict[str, Any], status: int = 200, headers: dict[str, str] | None = None) -> None:
        raw = json.dumps(data, ensure_ascii=False).encode()
        self.send_response(status)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(raw)))
        for k, v in (headers or {}).items():
            self.send_header(k, v)
        self.end_headers()
        self.wfile.write(raw)

    def do_GET(self) -> None:  # noqa: N802
        if not self._authorized():
            self._json({"error": "no_autorizado"}, 401)
            return
        path = urlparse(self.path).path
        if path == "/peer/ping":
            self._json({"ok": True, "node_id": NODE_ID})
            return
        if path.startswith("/peer/user/"):
            profile_id = path.split("/peer/user/", 1)[1]
            with LOCK:
                meta = read_meta(profile_id)
                local_user = (meta or {}).get("local_user", "")
                if not meta or not (home_of(local_user).exists() or archive_file(local_user).exists()):
                    self._json({"exists": False, "node_id": NODE_ID})
                    return
                plaintext = home_of(local_user).exists() and user_exists(local_user)
                self._json(
                    {
                        "exists": True,
                        "node_id": NODE_ID,
                        "profile_id": profile_id,
                        "local_user": local_user,
                        "username": meta.get("username"),
                        "display_name": meta.get("display_name"),
                        "last_login": meta.get("last_login"),
                        "active": bool(plaintext and user_active(local_user)),
                    }
                )
            return
        if path.startswith("/peer/export/"):
            profile_id = path.split("/peer/export/", 1)[1]
            with LOCK:
                meta = read_meta(profile_id)
                if not meta:
                    self._json({"error": "no_existe"}, 404)
                    return
                local_user = meta["local_user"]
                if home_of(local_user).exists() and user_active(local_user):
                    self._json({"error": "usuario_activo"}, 409)
                    return
                if not archive_file(local_user).exists():
                    if not seal_user(profile_id, force=False):
                        self._json({"error": "sin_datos"}, 404)
                        return
                arch = archive_file(local_user)
                token = hashlib.sha256(os.urandom(32)).hexdigest()
                pending_transfers[profile_id] = token
                data = arch.read_bytes()
            self.send_response(200)
            self.send_header("Content-Type", "application/octet-stream")
            self.send_header("Content-Length", str(len(data)))
            self.send_header("X-ASO-Transfer-Token", token)
            self.end_headers()
            self.wfile.write(data)
            return
        self._json({"error": "no_encontrado"}, 404)

    def do_POST(self) -> None:  # noqa: N802
        if not self._authorized():
            self._json({"error": "no_autorizado"}, 401)
            return
        path = urlparse(self.path).path
        if path.startswith("/peer/transfer_complete/"):
            profile_id = path.split("/peer/transfer_complete/", 1)[1]
            try:
                payload = json.loads((self._body or b"{}").decode())
            except ValueError:
                payload = {}
            token = str(payload.get("token", ""))
            with LOCK:
                expected = pending_transfers.get(profile_id)
                if not expected or not hmac.compare_digest(token, expected):
                    self._json({"ok": False, "error": "token_invalido"}, 403)
                    return
                pending_transfers.pop(profile_id, None)
                purge_local(profile_id)
            self._json({"ok": True, "deleted": True})
            return
        self._json({"error": "no_encontrado"}, 404)


# ── Sockets locales ──────────────────────────────────────────────────────────

class ControlHandler(socketserver.StreamRequestHandler):
    def handle(self) -> None:
        try:
            raw = self.rfile.readline(1024 * 64)
            req = json.loads(raw.decode() or "{}")
        except Exception:
            self.wfile.write(json.dumps({"ok": False, "error": "json_invalido"}).encode() + b"\n")
            return
        action = req.get("action")
        if action == "prepare":
            res = prepare_session(str(req.get("profile_id", "")), str(req.get("username", "")), str(req.get("name", "")))
        elif action == "gc":
            res = {"ok": True, "removed": gc()}
        elif action == "seal":
            profile_id = str(req.get("profile_id", ""))
            res = {"ok": True, "sealed": seal_user(profile_id, force=bool(req.get("force")))}
        elif action == "seal_inactive":
            res = {"ok": True, "sealed": seal_inactive()}
        elif action == "status":
            with LOCK:
                res = {
                    "ok": True,
                    "node_id": NODE_ID,
                    "users": [
                        {k: m.get(k) for k in ("profile_id", "local_user", "username", "display_name", "last_login", "sealed")}
                        for m in list_meta()
                    ],
                }
        else:
            res = {"ok": False, "error": "accion_desconocida"}
        self.wfile.write(json.dumps(res, ensure_ascii=False).encode() + b"\n")


class ControlServer(socketserver.ThreadingMixIn, socketserver.UnixStreamServer):
    daemon_threads = True
    allow_reuse_address = True


class SessionEndHandler(socketserver.StreamRequestHandler):
    def handle(self) -> None:
        try:
            peer_uid = struct.unpack("3i", self.connection.getsockopt(socket.SOL_SOCKET, socket.SO_PEERCRED, struct.calcsize("3i")))[1]
        except Exception:
            return
        try:
            raw = self.rfile.readline(4096)
            if raw:
                json.loads(raw.decode() or "{}")
        except Exception:
            pass
        with LOCK:
            meta = next((m for m in list_meta() if user_exists(m.get("local_user", "")) and pwd.getpwnam(m.get("local_user", "")).pw_uid == peer_uid), None)
        if meta:
            seal_user(meta["profile_id"], force=True)
            log(f"sesión terminada: {meta['local_user']}")


class SessionEndServer(socketserver.ThreadingMixIn, socketserver.UnixStreamServer):
    daemon_threads = True
    allow_reuse_address = True


def serve() -> None:
    ensure_dirs()
    CONTROL_SOCKET.parent.mkdir(parents=True, exist_ok=True)
    for sock_path in (CONTROL_SOCKET, SESSION_SOCKET):
        try:
            sock_path.unlink()
        except FileNotFoundError:
            pass
    ctl = ControlServer(str(CONTROL_SOCKET), ControlHandler)
    os.chmod(CONTROL_SOCKET, 0o660)
    try:
        os.chown(CONTROL_SOCKET, 0, grp.getgrnam("greeter").gr_gid)
    except Exception:
        pass
    sess = SessionEndServer(str(SESSION_SOCKET), SessionEndHandler)
    os.chmod(SESSION_SOCKET, 0o666)
    threading.Thread(target=ctl.serve_forever, daemon=True).start()
    threading.Thread(target=sess.serve_forever, daemon=True).start()
    # Al arrancar, sellar cualquier home que haya quedado sin sesión activa.
    threading.Thread(target=lambda: (time.sleep(2), seal_inactive()), daemon=True).start()
    httpd = ThreadingHTTPServer(("0.0.0.0", PORT), PeerHandler)
    httpd.daemon_threads = True
    log(f"listo: node={NODE_ID} lan=:{PORT} control={CONTROL_SOCKET}")
    httpd.serve_forever()


def control_request(req: dict[str, Any]) -> dict[str, Any]:
    with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as s:
        s.settimeout(130)
        s.connect(str(CONTROL_SOCKET))
        s.sendall(json.dumps(req).encode() + b"\n")
        data = b""
        while not data.endswith(b"\n"):
            chunk = s.recv(65536)
            if not chunk:
                break
            data += chunk
    return json.loads(data.decode() or "{}")


def main() -> None:
    if len(sys.argv) < 2 or sys.argv[1] == "serve":
        serve()
        return
    cmd = sys.argv[1]
    if cmd == "gc":
        print(json.dumps(control_request({"action": "gc"})))
    elif cmd == "seal-inactive":
        print(json.dumps(control_request({"action": "seal_inactive"})))
    elif cmd == "seal":
        req = {
            "action": "seal",
            "profile_id": sys.argv[2] if len(sys.argv) > 2 else "",
            "force": len(sys.argv) > 3 and sys.argv[3] == "--force",
        }
        print(json.dumps(control_request(req), ensure_ascii=False))
    elif cmd == "status":
        print(json.dumps(control_request({"action": "status"}), ensure_ascii=False, indent=2))
    elif cmd == "prepare":
        req = {
            "action": "prepare",
            "profile_id": sys.argv[2] if len(sys.argv) > 2 else "",
            "username": sys.argv[3] if len(sys.argv) > 3 else "",
            "name": sys.argv[4] if len(sys.argv) > 4 else "",
        }
        print(json.dumps(control_request(req), ensure_ascii=False))
    else:
        print("uso: aso-roaming [serve|gc|seal-inactive|status|prepare ...]", file=sys.stderr)
        sys.exit(2)


if __name__ == "__main__":
    main()
