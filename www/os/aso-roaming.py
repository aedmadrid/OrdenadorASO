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

import ctypes
import fnmatch
import grp
import hashlib
import hmac
import json
import os
import pwd
import re
import shutil
import signal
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
class DataAccessError(RuntimeError):
    """No se pudo leer/descifrar la copia local de datos."""


LOCK = threading.RLock()
PREPARE_LOCK = threading.Lock()
PREPARE_ACTIVE = 0
# Cachés y apps locales que NUNCA se sincronizan por roaming. Las apps
# instaladas desde «Buscar e Instalar» (AppImages, Flatpaks, web apps) tampoco
# viajan entre PCs: cada equipo las instala en su ámbito de usuario.
TAR_EXCLUDES = [
    ".cache",
    ".cache/*",
    ".local/share/Trash",
    ".local/share/Trash/*",
    ".Trash-*",
    ".thumbnails",
    ".thumbnails/*",
    # Navegadores
    ".config/google-chrome/*/Cache",
    ".config/google-chrome/*/Cache/*",
    ".config/google-chrome/*/Code Cache",
    ".config/google-chrome/*/Code Cache/*",
    ".config/google-chrome/*/GPUCache",
    ".config/google-chrome/*/GPUCache/*",
    ".config/google-chrome/*/GrShaderCache",
    ".config/google-chrome/*/GrShaderCache/*",
    ".config/google-chrome/*/ShaderCache",
    ".config/google-chrome/*/ShaderCache/*",
    ".config/google-chrome/*/DawnCache",
    ".config/google-chrome/*/DawnCache/*",
    ".config/google-chrome/*/DawnGraphiteCache",
    ".config/google-chrome/*/DawnGraphiteCache/*",
    ".config/google-chrome/*/DawnWebGPUCache",
    ".config/google-chrome/*/Service Worker/CacheStorage",
    ".config/google-chrome/*/Service Worker/CacheStorage/*",
    ".config/google-chrome/*/Service Worker/ScriptCache",
    ".config/google-chrome/*/Service Worker/ScriptCache/*",
    ".config/google-chrome/Crash Reports",
    ".config/google-chrome/Crash Reports/*",
    ".config/google-chrome/BrowserMetrics",
    ".config/google-chrome/BrowserMetrics/*",
    ".config/google-chrome/component_crx_cache",
    ".config/google-chrome/component_crx_cache/*",
    ".config/google-chrome/Variations*",
    ".config/google-chrome/Singleton*",
    # Helium (Chromium)
    ".config/net.imput.helium/*/Cache",
    ".config/net.imput.helium/*/Cache/*",
    ".config/net.imput.helium/*/Code Cache",
    ".config/net.imput.helium/*/Code Cache/*",
    ".config/net.imput.helium/*/GPUCache",
    ".config/net.imput.helium/*/GPUCache/*",
    ".config/net.imput.helium/*/GrShaderCache",
    ".config/net.imput.helium/*/GrShaderCache/*",
    ".config/net.imput.helium/*/ShaderCache",
    ".config/net.imput.helium/*/ShaderCache/*",
    ".config/net.imput.helium/*/DawnCache",
    ".config/net.imput.helium/*/DawnCache/*",
    ".config/net.imput.helium/*/DawnGraphiteCache",
    ".config/net.imput.helium/*/DawnGraphiteCache/*",
    ".config/net.imput.helium/*/DawnWebGPUCache",
    ".config/net.imput.helium/*/Service Worker/CacheStorage",
    ".config/net.imput.helium/*/Service Worker/CacheStorage/*",
    ".config/net.imput.helium/*/Service Worker/ScriptCache",
    ".config/net.imput.helium/*/Service Worker/ScriptCache/*",
    ".config/net.imput.helium/Crash Reports",
    ".config/net.imput.helium/Crash Reports/*",
    ".config/net.imput.helium/BrowserMetrics",
    ".config/net.imput.helium/BrowserMetrics/*",
    ".config/net.imput.helium/component_crx_cache",
    ".config/net.imput.helium/component_crx_cache/*",
    ".config/net.imput.helium/Variations*",
    ".config/net.imput.helium/Singleton*",
    ".config/chromium/*/Cache",
    ".config/chromium/*/Cache/*",
    ".config/chromium/*/Code Cache",
    ".config/chromium/*/Code Cache/*",
    ".config/chromium/*/GPUCache",
    ".config/chromium/*/GPUCache/*",
    ".config/chromium/*/Service Worker/CacheStorage",
    ".config/chromium/*/Service Worker/CacheStorage/*",
    ".config/notion-electron/GPUPersistentCache",
    ".config/notion-electron/GPUPersistentCache/*",
    ".config/notion-electron/Crashpad",
    ".config/notion-electron/Crashpad/*",
    ".config/notion-electron/Cache",
    ".config/notion-electron/Cache/*",
    ".config/notion-electron/Singleton*",
    ".config/*/Cache",
    ".config/*/Cache/*",
    ".config/*/GPUCache",
    ".config/*/GPUCache/*",
    ".config/*/Code Cache",
    ".config/*/Code Cache/*",
    ".config/*/Crashpad",
    ".config/*/Crashpad/*",
    ".mozilla/firefox/*/cache2",
    ".mozilla/firefox/*/startupCache",
    ".thunderbird/*/cache2",
    # Cachés de herramientas
    ".npm/_cacache",
    ".cargo/registry/cache",
    ".rustup/downloads",
    ".rustup/tmp",
    # Apps de «Buscar e Instalar» (no se sincronizan)
    "Aplicaciones",
    "Aplicaciones/*",
    "Applications",
    "Applications/*",
    ".local/share/flatpak",
    ".local/share/flatpak/*",
    ".var",
    ".var/*",
    ".config/aso-webapps",
    ".config/aso-webapps/*",
    ".config/aso-buscar",
    ".config/aso-buscar/*",
    ".local/share/applications/aso-appimage-*",
    ".local/share/applications/aso-web-*",
    ".local/share/artcraft*",
    ".local/share/storyteller*",
    ".local/bin/artcraft*",
    ".config/artcraft*",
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
GUEST_USER = "invitado"
GUEST_PREPARED_AT = 0.0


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
    # Restos de sellados/descifrados interrumpidos por un corte de luz.
    for stale in archive_dir().glob("*.tmp"):
        try:
            stale.unlink()
        except OSError:
            pass
    for stale_dir in STORAGE_DIR.glob("aso-*"):
        if stale_dir.is_dir():
            shutil.rmtree(stale_dir, ignore_errors=True)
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


def encrypt_home_archive(home: Path, out: Path, profile_id: str) -> None:
    """Empaqueta y cifra el home en un solo flujo (sin tar intermedio en disco)."""
    enc_key, mac_key = derive_keys(profile_id)
    iv = os.urandom(16)
    header = ARCHIVE_MAGIC + iv
    mac = hmac.new(mac_key, header, hashlib.sha256)
    tmp = out.with_suffix(out.suffix + ".tmp")
    tar_cmd = ["tar", "--zstd", "-cf", "-", "-C", str(home)]
    for pattern in TAR_EXCLUDES:
        tar_cmd.append(f"--exclude={pattern}")
    tar_cmd.append(".")
    tar_proc: subprocess.Popen[bytes] | None = None
    enc_proc: subprocess.Popen[bytes] | None = None
    try:
        with open(tmp, "wb") as fh:
            fh.write(header)
            tar_proc = subprocess.Popen(tar_cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
            assert tar_proc.stdout is not None
            enc_proc = subprocess.Popen(
                ["openssl", "enc", "-aes-256-ctr", "-K", enc_key, "-iv", iv.hex()],
                stdin=tar_proc.stdout,
                stdout=subprocess.PIPE,
                stderr=subprocess.PIPE,
            )
            tar_proc.stdout.close()
            assert enc_proc.stdout is not None
            while True:
                chunk = enc_proc.stdout.read(1024 * 1024)
                if not chunk:
                    break
                fh.write(chunk)
                mac.update(chunk)
            enc_err = enc_proc.stderr.read().decode() if enc_proc.stderr else ""
            tar_err = tar_proc.stderr.read().decode() if tar_proc.stderr else ""
            rc_enc = enc_proc.wait()
            rc_tar = tar_proc.wait()
            if rc_tar != 0:
                raise RuntimeError(f"tar falló: {tar_err.strip()}")
            if rc_enc != 0:
                raise RuntimeError(f"openssl cifrado falló: {enc_err.strip()}")
            fh.write(mac.digest())
        os.chmod(tmp, 0o600)
        tmp.replace(out)
    except Exception:
        for proc in (enc_proc, tar_proc):
            if proc is not None and proc.poll() is None:
                try:
                    proc.kill()
                    proc.wait()
                except Exception:
                    pass
        try:
            tmp.unlink()
        except OSError:
            pass
        raise

def decrypt_file(src: Path, out: Path, profile_id: str) -> None:
    """Descifra en streaming (sin cargar el archivo entero en memoria)."""
    enc_key, mac_key = derive_keys(profile_id)
    header_len = len(ARCHIVE_MAGIC) + 16
    size = src.stat().st_size
    if size < header_len + 32:
        raise RuntimeError("archivo cifrado con formato inválido")
    cipher_len = size - header_len - 32
    mac = hmac.new(mac_key, b"", hashlib.sha256)
    tmp = out.with_suffix(out.suffix + ".tmp")
    proc: subprocess.Popen[bytes] | None = None
    try:
        with open(src, "rb") as fh, open(tmp, "wb") as out_fh:
            header = fh.read(header_len)
            if len(header) != header_len or not header.startswith(ARCHIVE_MAGIC):
                raise RuntimeError("archivo cifrado con formato inválido")
            iv = header[len(ARCHIVE_MAGIC):]
            mac.update(header)
            proc = subprocess.Popen(
                ["openssl", "enc", "-d", "-aes-256-ctr", "-K", enc_key, "-iv", iv.hex()],
                stdin=subprocess.PIPE,
                stdout=out_fh,
                stderr=subprocess.PIPE,
            )
            assert proc.stdin is not None
            try:
                remaining = cipher_len
                while remaining > 0:
                    chunk = fh.read(min(1024 * 1024, remaining))
                    if not chunk:
                        raise RuntimeError("archivo cifrado truncado")
                    remaining -= len(chunk)
                    mac.update(chunk)
                    proc.stdin.write(chunk)
                proc.stdin.close()
            except Exception:
                try:
                    proc.kill()
                except Exception:
                    pass
                raise
            stored_mac = fh.read(32)
            stderr = proc.stderr.read().decode() if proc.stderr else ""
            if proc.wait() != 0:
                raise RuntimeError(f"openssl descifrado falló: {stderr.strip()}")
        if len(stored_mac) != 32 or not hmac.compare_digest(stored_mac, mac.digest()):
            raise RuntimeError("clave de cluster incorrecta o archivo dañado")
        os.chmod(tmp, 0o600)
        tmp.replace(out)
    except Exception:
        try:
            tmp.unlink()
        except OSError:
            pass
        raise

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


def is_cache_rel(rel: str) -> bool:
    rel = rel.strip("/")
    if not rel:
        return False
    parts = rel.split("/")
    for i in range(1, len(parts) + 1):
        sub = "/".join(parts[:i])
        for pat in TAR_EXCLUDES:
            if fnmatch.fnmatchcase(sub, pat):
                return True
    return False


def is_settings_rel(rel: str) -> bool:
    rel = rel.strip("/")
    if rel == ".config" or rel.startswith(".config/"):
        return True
    # Dotfiles de configuración en la raíz (~/.bashrc, ~/.profile…).
    return "/" not in rel and rel.startswith(".")


def _file_digest(path: Path) -> str:
    h = hashlib.sha256()
    try:
        with open(path, "rb") as fh:
            for chunk in iter(lambda: fh.read(1024 * 1024), b""):
                h.update(chunk)
    except OSError:
        return "error:" + str(path)
    return h.hexdigest()


def _copy_tree_entry(src: Path, dst: Path) -> None:
    dst.parent.mkdir(parents=True, exist_ok=True)
    if src.is_symlink():
        target = os.readlink(src)
        if dst.exists() or dst.is_symlink():
            dst.unlink()
        os.symlink(target, dst)
        return
    shutil.copy2(src, dst)


def _dated_name(rel: str, mtime: float, attempt: int = 0) -> str:
    directory, name = os.path.split(rel)
    stem, ext = os.path.splitext(name)
    dt = datetime.fromtimestamp(mtime).astimezone()
    stamp = dt.strftime("%Y-%m-%d")
    if attempt == 1:
        stamp = dt.strftime("%Y-%m-%d_%H%M%S")
    elif attempt > 1:
        stamp = dt.strftime("%Y-%m-%d_%H%M%S") + f"_{attempt}"
    new_name = f"{stem}_{stamp}{ext}" if ext else f"{name}_{stamp}"
    return os.path.join(directory, new_name) if directory else new_name


def _tree_digest(root: Path) -> str:
    h = hashlib.sha256()
    for base, dirs, files in os.walk(root, followlinks=False):
        relbase = os.path.relpath(base, root)
        if relbase == ".":
            relbase = ""
        dirs[:] = sorted(d for d in dirs if not is_cache_rel(os.path.join(relbase, d)))
        for fname in sorted(files):
            rel = os.path.join(relbase, fname) if relbase else fname
            if is_cache_rel(rel):
                continue
            full = Path(base) / fname
            try:
                st = full.lstat()
            except OSError:
                continue
            if full.is_symlink():
                h.update(b"L")
                h.update(rel.encode("utf-8", "surrogateescape"))
                h.update(os.readlink(full).encode("utf-8", "surrogateescape"))
            else:
                h.update(b"F")
                h.update(rel.encode("utf-8", "surrogateescape"))
                h.update(str(st.st_size).encode())
    return h.hexdigest()


def extract_archive_to_dir(tar_path: Path, dest: Path) -> None:
    dest.mkdir(parents=True, exist_ok=True)
    cmd = ["tar", "--zstd", "-xf", str(tar_path), "-C", str(dest), "--no-same-owner"]
    for pattern in TAR_EXCLUDES:
        cmd.append(f"--exclude={pattern}")
    res = run(cmd)
    if res.returncode != 0:
        raise RuntimeError(f"tar falló: {res.stderr.strip()}")


def merge_home_trees(sources: list[Path], dest: Path) -> None:
    """Fusiona árboles de home en conflicto.

    - Ajustes (.config y dotfiles): gana el archivo MÁS VIEJO (mtime menor).
    - Datos: se fusionan; si el mismo nombre tiene contenidos distintos, el
      más reciente conserva el nombre y los duplicados se renombran añadiendo
      la fecha antes de la extensión.
    """
    dest.mkdir(parents=True, exist_ok=True)
    files_by_rel: dict[str, list[Path]] = {}
    dirs: set[str] = set()
    for src in sources:
        for base, dirnames, filenames in os.walk(src, followlinks=False):
            relbase = os.path.relpath(base, src)
            if relbase == ".":
                relbase = ""
            kept = []
            for d in dirnames:
                rel = os.path.join(relbase, d) if relbase else d
                if is_cache_rel(rel):
                    continue
                kept.append(d)
                if not (Path(base) / d).is_symlink():
                    dirs.add(rel)
            dirnames[:] = kept
            for fname in filenames:
                rel = os.path.join(relbase, fname) if relbase else fname
                if is_cache_rel(rel):
                    continue
                files_by_rel.setdefault(rel, []).append(Path(base) / fname)
    for rel in sorted(dirs, key=lambda x: (x.count("/"), x)):
        try:
            (dest / rel).mkdir(parents=True, exist_ok=True)
        except OSError:
            pass
    for rel in sorted(files_by_rel):
        candidates: list[tuple[str, float, Path]] = []
        for path in files_by_rel[rel]:
            try:
                mtime = path.lstat().st_mtime
            except OSError:
                continue
            if path.is_symlink():
                digest = "link:" + os.readlink(path)
            else:
                digest = _file_digest(path)
            candidates.append((digest, mtime, path))
        if not candidates:
            continue
        by_digest: dict[str, tuple[float, Path]] = {}
        for digest, mtime, path in candidates:
            if digest not in by_digest or mtime > by_digest[digest][0]:
                by_digest[digest] = (mtime, path)
        if len(by_digest) == 1:
            _, path = next(iter(by_digest.values()))
            _copy_tree_entry(path, dest / rel)
            continue
        if is_settings_rel(rel):
            # Ajustes en conflicto: usar la versión más vieja.
            _, path = min(by_digest.values(), key=lambda item: item[0])
            _copy_tree_entry(path, dest / rel)
            continue
        ordered = sorted(by_digest.values(), key=lambda item: item[0], reverse=True)
        _copy_tree_entry(ordered[0][1], dest / rel)
        for mtime, path in ordered[1:]:
            attempt = 0
            while True:
                new_rel = _dated_name(rel, mtime, attempt)
                target = dest / new_rel
                if not target.exists() and not target.is_symlink():
                    _copy_tree_entry(path, target)
                    break
                attempt += 1
                if attempt > 50:
                    break


def merge_conflict_sources(profile_id: str, encrypted_sources: list[Path], username: str, display_name: str) -> None:
    tmpdir = Path(tempfile.mkdtemp(prefix="aso-merge-", dir=str(STORAGE_DIR)))
    try:
        trees: list[Path] = []
        for idx, arch in enumerate(encrypted_sources):
            tar_path = tmpdir / f"src{idx}.tar.zst"
            tree = tmpdir / f"src{idx}"
            decrypt_file(arch, tar_path, profile_id)
            extract_archive_to_dir(tar_path, tree)
            trees.append(tree)
        # Si todos tienen el mismo contenido, no hay conflicto real.
        unique: list[Path] = []
        seen: set[str] = set()
        for tree in trees:
            digest = _tree_digest(tree)
            if digest not in seen:
                seen.add(digest)
                unique.append(tree)
        local_user = local_user_for(profile_id)
        create_linux_user(profile_id, username, display_name)
        home = home_of(local_user)
        if home.exists():
            shutil.rmtree(home)
        home.mkdir(parents=True, exist_ok=True)
        os.chmod(home, 0o700)
        merge_home_trees(unique, home)
        ensure_home_ownership(local_user)
    finally:
        shutil.rmtree(tmpdir, ignore_errors=True)


# ── Cuentas Linux ───────────────────────────────────────────────────────────

def group_exists(name: str) -> bool:
    try:
        grp.getgrnam(name)
        return True
    except KeyError:
        return False


def create_named_linux_user(local_user: str, username: str, display_name: str) -> str:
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
        cmd = ["useradd", "-M", "-d", str(home), "-s", "/run/current-system/sw/bin/fish", "-c", gecos, "--user-group"]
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


def create_linux_user(profile_id: str, username: str, display_name: str) -> str:
    return create_named_linux_user(local_user_for(profile_id), username, display_name)


def ensure_home_ownership(local_user: str) -> None:
    home = home_of(local_user)
    try:
        pw = pwd.getpwnam(local_user)
    except KeyError:
        return
    for root, dirs, files in os.walk(home):
        try:
            os.lchown(root, pw.pw_uid, pw.pw_gid)
        except OSError:
            pass
        # lchown: los symlinks (p. ej. ~/algo -> /) nunca deben cambiar el
        # propietario de su destino.
        for item in dirs + files:
            try:
                os.lchown(os.path.join(root, item), pw.pw_uid, pw.pw_gid)
            except OSError:
                pass


def install_avatar(local_user: str, avatar_path: str) -> None:
    """Copia la foto de VerificASO al home del usuario como ~/.face."""
    if not avatar_path:
        return
    try:
        data = Path(avatar_path).read_bytes()
    except OSError:
        return
    if len(data) > 3 * 1024 * 1024 or not data.startswith(b"\x89PNG\r\n\x1a\n"):
        return
    home = home_of(local_user)
    if not home.exists():
        return
    try:
        pw = pwd.getpwnam(local_user)
    except KeyError:
        return
    dest = home / ".face"
    try:
        if dest.is_symlink() or dest.is_file():
            dest.unlink()
        dest.write_bytes(data)
        os.chmod(dest, 0o644)
        os.lchown(dest, pw.pw_uid, pw.pw_gid)
    except OSError as exc:
        log(f"no se pudo instalar la foto de perfil: {exc}")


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

# ── Sesión de invitado ───────────────────────────────────────────────────────

def prepare_guest_session() -> dict[str, Any]:
    global GUEST_PREPARED_AT
    with LOCK:
        # Cada entrada de invitado empieza limpia: sin home ni cuenta previos.
        remove_linux_account(GUEST_USER)
        create_named_linux_user(GUEST_USER, "Invitado", "Invitado")
        GUEST_PREPARED_AT = time.monotonic()
        log("cuenta de invitado preparada")
        return {
            "ok": True,
            "local_user": GUEST_USER,
            "home": str(home_of(GUEST_USER)),
            "source": "guest",
        }


def guest_in_use() -> bool:
    if not user_exists(GUEST_USER):
        return False
    try:
        res = run(["loginctl", "list-sessions", "--no-legend"], timeout=3)
        for line in res.stdout.splitlines():
            parts = line.split()
            if len(parts) < 3 or parts[2] != GUEST_USER:
                continue
            sid = parts[0]
            cls = run(["loginctl", "show-session", sid, "-p", "Class", "--value"], timeout=2).stdout.strip()
            state = run(["loginctl", "show-session", sid, "-p", "State", "--value"], timeout=2).stdout.strip()
            if cls == "user" and state in ("active", "closing", "online"):
                return True
        return False
    except Exception:
        # Ante la duda, no borrar mientras haya procesos de una sesión real.
        try:
            out = run(["ps", "-u", GUEST_USER, "-o", "comm="], timeout=2).stdout
            lines = [ln.strip() for ln in out.splitlines() if ln.strip()]
            return any(not ln.startswith("systemd") and not ln.startswith("(sd-pam)")
                       and not ln.startswith("dbus-") for ln in lines)
        except Exception:
            return True


def cleanup_guest_session() -> None:
    with LOCK:
        if user_exists(GUEST_USER) or home_of(GUEST_USER).exists():
            remove_linux_account(GUEST_USER)
            log("cuenta de invitado eliminada")


def guest_worker() -> None:
    """Retira la cuenta de invitado cuando ya no queda ninguna sesión suya."""
    while True:
        time.sleep(2.0)
        try:
            with LOCK:
                prepared = GUEST_PREPARED_AT
            if time.monotonic() - prepared < 20.0:
                continue
            if not (user_exists(GUEST_USER) or home_of(GUEST_USER).exists()):
                continue
            if not guest_in_use():
                cleanup_guest_session()
        except Exception as exc:  # noqa: BLE001
            log(f"guest worker: {exc}")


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
        arch = archive_file(local_user)
        # Conservar la copia anterior hasta que la nueva esté completa: si se
        # interrumpe el sellado (corte de luz, apagado forzado) no se pierde.
        try:
            old_size = arch.stat().st_size if arch.exists() else 0
        except OSError:
            old_size = 0
        need = max(old_size, 512 * 1024 * 1024) + 64 * 1024 * 1024
        try:
            free = shutil.disk_usage(STORAGE_DIR).free
        except OSError:
            free = 0
        if free < need:
            log(f"espacio insuficiente para sellar {local_user} (libre={free}, necesita~{need}); se conserva la copia anterior")
            return False
        encrypt_home_archive(home, arch, profile_id)
        remove_linux_account(local_user)
        meta["sealed"] = True
        meta["last_seen"] = now_iso()
        write_meta(meta)
        log(f"datos cifrados y cuenta local retirada: {local_user}")
        return True


def open_local_archive(profile_id: str, username: str, display_name: str) -> str:
    local_user = local_user_for(profile_id)
    arch = archive_file(local_user)
    tmpdir = Path(tempfile.mkdtemp(prefix="aso-open-", dir=str(STORAGE_DIR)))
    try:
        tar_path = tmpdir / "home.tar.zst"
        try:
            decrypt_file(arch, tar_path, profile_id)
            create_linux_user(profile_id, username, display_name)
            extract_home_tar(tar_path, local_user)
        except Exception as exc:  # noqa: BLE001
            raise DataAccessError(str(exc)) from exc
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

def prepare_session(profile_id: str, username: str = "", display_name: str = "", avatar_path: str = "", fresh: bool = False) -> dict[str, Any]:
    if not profile_id:
        return {"ok": False, "error": "profile_id_vacio"}
    with LOCK:
        gc()
        if fresh:
            purge_local(profile_id)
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
            install_avatar(local_user, avatar_path)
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
        local_exists = bool(meta and arch.exists())

        # Reunir todas las copias disponibles (local + otros PCs) para detectar
        # conflictos de roaming.
        peer_candidates: list[tuple[str, dict[str, Any]]] = []
        for peer in peers():
            status, data = peer_json("GET", peer, f"/peer/user/{quote(profile_id)}")
            if status != 200 or not data.get("exists"):
                continue
            if data.get("node_id") == NODE_ID:
                continue
            if data.get("active"):
                continue
            peer_candidates.append((peer, data))

        sources: list[dict[str, Any]] = []
        tmpdir: Path | None = None
        try:
            if local_exists:
                sources.append({"kind": "local", "path": arch, "peer": None, "token": ""})
            if peer_candidates:
                tmpdir = Path(tempfile.mkdtemp(prefix="aso-sync-", dir=str(STORAGE_DIR)))
                for idx, (peer, _data) in enumerate(peer_candidates):
                    dest = tmpdir / f"peer{idx}.enc"
                    try:
                        token = download_archive_from_peer(peer, profile_id, dest)
                        sources.append({"kind": "peer", "path": dest, "peer": peer, "token": token})
                    except Exception as exc:  # noqa: BLE001
                        log(f"no se pudo descargar copia de {profile_id} desde {peer}: {exc}")

            if local_exists and not peer_candidates:
                open_local_archive(
                    profile_id,
                    username or (meta or {}).get("username", ""),
                    display_name or (meta or {}).get("display_name", ""),
                )
                source = "local-archive"
            elif local_exists and not any(s["kind"] == "peer" for s in sources):
                # Había copias en peers pero no se pudo bajar ninguna: abrir local.
                open_local_archive(
                    profile_id,
                    username or (meta or {}).get("username", ""),
                    display_name or (meta or {}).get("display_name", ""),
                )
                source = "local-archive"
            elif not sources:
                if peer_candidates:
                    remove_linux_account(local_user)
                    return {"ok": False, "error": "transfer_failed", "detail": "sin copia accesible"}
                if meta:
                    purge_local(profile_id)
                create_linux_user(profile_id, username, display_name)
            elif len(sources) == 1 and sources[0]["kind"] == "peer":
                peer = str(sources[0]["peer"])
                token = str(sources[0]["token"])
                shutil.copy2(sources[0]["path"], arch)
                try:
                    open_local_archive(
                        profile_id,
                        username or (meta or {}).get("username", ""),
                        display_name or (meta or {}).get("display_name", ""),
                    )
                    peer_json(
                        "POST",
                        peer,
                        f"/peer/transfer_complete/{quote(profile_id)}",
                        {"token": token},
                    )
                    source = f"peer:{peer}"
                except Exception as exc:  # noqa: BLE001
                    log(f"fallo abriendo {profile_id} desde {peer}: {exc}")
                    arch.unlink(missing_ok=True)
                    remove_linux_account(local_user)
                    return {"ok": False, "error": "transfer_failed", "detail": str(exc)}
            elif len(sources) == 1 and sources[0]["kind"] == "local":
                open_local_archive(
                    profile_id,
                    username or (meta or {}).get("username", ""),
                    display_name or (meta or {}).get("display_name", ""),
                )
                source = "local-archive"
            else:
                # Conflicto: varias copias del mismo perfil. Fusionar ajustes
                # (gana el más viejo) y datos (duplicados con fecha).
                try:
                    merge_conflict_sources(
                        profile_id,
                        [Path(str(s["path"])) for s in sources],
                        username or (meta or {}).get("username", ""),
                        display_name or (meta or {}).get("display_name", ""),
                    )
                except Exception as exc:  # noqa: BLE001
                    log(f"fallo fusionando copias de {profile_id}: {exc}")
                    remove_linux_account(local_user)
                    return {"ok": False, "error": "merge_failed", "detail": str(exc)}
                for s in sources:
                    if s["kind"] == "peer" and s["peer"] and s["token"]:
                        try:
                            peer_json(
                                "POST",
                                str(s["peer"]),
                                f"/peer/transfer_complete/{quote(profile_id)}",
                                {"token": str(s["token"])},
                            )
                        except Exception as exc:  # noqa: BLE001
                            log(f"no se pudo purgar la copia de {profile_id} en {s['peer']}: {exc}")
                source = "merge"
        finally:
            if tmpdir is not None:
                shutil.rmtree(tmpdir, ignore_errors=True)

        install_avatar(local_user, avatar_path)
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


# ── Red, Bluetooth y acceso de emergencia ────────────────────────────────────

ROOT_AUTH_LOCK = threading.Lock()
ROOT_AUTH_STATE: dict[str, Any] = {"fails": [], "blocked_until": 0.0}


def _strip_ansi(text: str) -> str:
    return re.sub(r"\x1b\[[0-9;?]*[ -/]*[@-~]", "", text)


def _run_cmd(args: list[str], timeout: float = 20.0, input_text: str | None = None) -> tuple[int, str]:
    env = os.environ.copy()
    env["LC_ALL"] = "C"
    env["LANG"] = "C"
    try:
        proc = subprocess.run(
            args,
            input=input_text,
            text=True,
            capture_output=True,
            timeout=timeout,
            env=env,
        )
        return proc.returncode, (proc.stdout or "") + (proc.stderr or "")
    except Exception as exc:  # noqa: BLE001
        return 1, str(exc)


def _nmcli_split(line: str) -> list[str]:
    fields: list[str] = []
    cur: list[str] = []
    escaped = False
    for ch in line:
        if escaped:
            cur.append(ch)
            escaped = False
        elif ch == "\\":
            escaped = True
        elif ch == ":":
            fields.append("".join(cur))
            cur = []
        else:
            cur.append(ch)
    fields.append("".join(cur))
    return fields


def wifi_overview() -> dict[str, Any]:
    wifi: dict[str, Any] = {"available": False, "connected": False, "ssid": "", "ethernet": False}
    rc, out = _run_cmd(["nmcli", "-t", "-f", "DEVICE,TYPE,STATE", "device"], timeout=6)
    if rc == 0:
        for line in out.splitlines():
            parts = _nmcli_split(line)
            if len(parts) < 3:
                continue
            _dev, typ, state = parts[0], parts[1], parts[2]
            if typ == "wifi":
                wifi["available"] = True
                if state.startswith("connected"):
                    wifi["connected"] = True
            elif typ == "ethernet" and state.startswith("connected"):
                wifi["ethernet"] = True
    if wifi["available"]:
        rc2, out2 = _run_cmd(["nmcli", "-t", "-f", "ACTIVE,SSID", "device", "wifi"], timeout=6)
        if rc2 == 0:
            for line in out2.splitlines():
                parts = _nmcli_split(line)
                if len(parts) >= 2 and parts[0].lower().startswith("yes") and parts[1]:
                    wifi["ssid"] = parts[1]
                    wifi["connected"] = True
                    break
    return wifi


def bt_overview() -> dict[str, Any]:
    info: dict[str, Any] = {"available": False, "powered": False}
    rc, out = _run_cmd(["bluetoothctl", "show"], timeout=5)
    text = _strip_ansi(out)
    if rc == 0 and "Controller" in text:
        info["available"] = True
        info["powered"] = "Powered: yes" in text
    return info


def network_status() -> dict[str, Any]:
    return {"ok": True, "wifi": wifi_overview(), "bluetooth": bt_overview()}


def wifi_scan() -> dict[str, Any]:
    wifi = wifi_overview()
    if not wifi["available"]:
        return {"ok": False, "error": "No se encontró adaptador Wi-Fi", "networks": []}
    _run_cmd(["nmcli", "device", "wifi", "rescan"], timeout=8)
    rc, out = _run_cmd(
        ["nmcli", "-t", "-f", "SSID,SIGNAL,SECURITY", "device", "wifi", "list", "--rescan", "yes"],
        timeout=30,
    )
    if rc != 0:
        msg = out.strip().splitlines()[-1] if out.strip() else "No se pudieron escanear redes"
        return {"ok": False, "error": msg, "networks": []}
    active_ssid = wifi_overview().get("ssid", "")
    seen: dict[str, dict[str, Any]] = {}
    for line in out.splitlines():
        parts = _nmcli_split(line)
        if len(parts) < 3:
            continue
        ssid, signal_s, security = parts[0], parts[1], parts[2]
        if not ssid:
            continue
        try:
            signal = int(signal_s)
        except ValueError:
            signal = 0
        entry = {
            "ssid": ssid,
            "signal": signal,
            "security": security or "",
            "connected": ssid == active_ssid,
        }
        old = seen.get(ssid)
        if old is None or signal > int(old["signal"]):
            seen[ssid] = entry
    networks = sorted(
        seen.values(),
        key=lambda n: (0 if n["connected"] else 1, -int(n["signal"]), str(n["ssid"]).lower()),
    )
    return {"ok": True, "networks": networks}


def wifi_connect(ssid: str, password: str) -> dict[str, Any]:
    ssid = ssid.strip()
    if not ssid:
        return {"ok": False, "error": "SSID vacío"}
    args = ["nmcli", "--wait", "50", "device", "wifi", "connect", ssid]
    if password:
        args += ["password", password]
    rc, out = _run_cmd(args, timeout=70)
    if rc != 0:
        lines = [ln.strip() for ln in _strip_ansi(out).splitlines() if ln.strip()]
        msg = lines[-1] if lines else "No se pudo conectar"
        msg = re.sub(r"^Error:\s*", "", msg)
        return {"ok": False, "error": msg[:220]}
    return {"ok": True}


def bt_scan() -> dict[str, Any]:
    info = bt_overview()
    if not info["available"]:
        return {"ok": False, "error": "No se encontró adaptador Bluetooth", "devices": []}
    _run_cmd(["bluetoothctl", "power", "on"], timeout=8)
    devices: dict[str, str] = {}
    mac_re = re.compile(r"^[0-9A-Fa-f]{2}(?:[-:][0-9A-Fa-f]{2}){5}$")

    def _collect(text: str) -> None:
        for line in _strip_ansi(text).splitlines():
            m = re.search(r"Device\s+([0-9A-Fa-f]{2}(?::[0-9A-Fa-f]{2}){5})\s*(.*)$", line)
            if not m:
                continue
            mac = m.group(1).upper()
            name = m.group(2).strip()
            if not name or name.lower() == "device":
                continue
            # Descartar dispositivos sin nombre real (BlueZ a veces usa la MAC).
            if mac_re.match(name) or name.upper().replace("-", ":") == mac:
                continue
            devices[mac] = name

    rc, scanned = _run_cmd(["bluetoothctl", "--timeout", "9", "scan", "on"], timeout=18)
    _collect(scanned)
    if rc != 0 and not devices:
        return {"ok": False, "error": "No se pudo escanear Bluetooth", "devices": []}
    result = [{"mac": mac, "name": name} for mac, name in devices.items()]
    result.sort(key=lambda d: d["name"].lower())
    return {"ok": True, "devices": result}


def bt_pair(mac: str) -> dict[str, Any]:
    mac = mac.strip().upper()
    if not re.fullmatch(r"[0-9A-F]{2}(?::[0-9A-F]{2}){5}", mac):
        return {"ok": False, "error": "Dirección Bluetooth inválida"}
    info = bt_overview()
    if not info["available"]:
        return {"ok": False, "error": "No se encontró adaptador Bluetooth"}
    script = (
        "power on\n"
        "agent NoInputNoOutput\n"
        "default-agent\n"
        f"pair {mac}\n"
        f"trust {mac}\n"
        f"connect {mac}\n"
        "quit\n"
    )
    rc, out = _run_cmd(["bluetoothctl"], timeout=45, input_text=script)
    text = _strip_ansi(out)
    ok = any(
        token in text
        for token in (
            "Pairing successful",
            "AlreadyExists",
            "Connection successful",
            "Connected: yes",
        )
    )
    if not ok and rc == 0 and "Failed" not in text and "not available" not in text:
        ok = True
    if not ok:
        lines = [ln.strip() for ln in text.splitlines() if ln.strip()]
        err = next((ln for ln in lines if "Failed" in ln or "not available" in ln), None)
        return {"ok": False, "error": (err or "No se pudo emparejar")[:200]}
    return {"ok": True}


def verify_root_password(password: str) -> bool:
    stored = ""
    try:
        with open("/etc/shadow", encoding="utf-8") as fh:
            for line in fh:
                parts = line.rstrip("\n").split(":")
                if parts and parts[0] == "root":
                    stored = parts[1] if len(parts) > 1 else ""
                    break
    except OSError:
        return False
    if not stored or stored[0] in ("!", "*", "x"):
        return False
    candidates = []
    libenv = os.environ.get("ASO_LIBCRYPT", "")
    if libenv:
        candidates.append(libenv)
    candidates.extend(["libcrypt.so.2", "libcrypt.so.1"])
    for cand in candidates:
        try:
            lib = ctypes.CDLL(cand)
            lib.crypt.argtypes = [ctypes.c_char_p, ctypes.c_char_p]
            lib.crypt.restype = ctypes.c_char_p
            result = lib.crypt(password.encode("utf-8"), stored.encode("utf-8"))
            if result is not None and hmac.compare_digest(result.decode("utf-8", "replace"), stored):
                return True
            return False
        except OSError:
            continue
        except Exception:  # noqa: BLE001
            continue
    return False


def root_auth(password: str) -> dict[str, Any]:
    now = time.monotonic()
    with ROOT_AUTH_LOCK:
        if now < ROOT_AUTH_STATE["blocked_until"]:
            return {"ok": False, "error": "Demasiados intentos. Espera un momento."}
        fails = [t for t in ROOT_AUTH_STATE["fails"] if now - t < 300]
        ROOT_AUTH_STATE["fails"] = fails
    ok = verify_root_password(password)
    with ROOT_AUTH_LOCK:
        if ok:
            ROOT_AUTH_STATE["fails"] = []
            ROOT_AUTH_STATE["blocked_until"] = 0.0
            log("acceso de emergencia root autenticado")
            return {"ok": True}
        fails = [t for t in ROOT_AUTH_STATE["fails"] if now - t < 300]
        fails.append(now)
        ROOT_AUTH_STATE["fails"] = fails
        if len(fails) >= 5:
            ROOT_AUTH_STATE["blocked_until"] = now + 60
            log("bloqueo temporal de acceso root por intentos fallidos")
        return {"ok": False, "error": "Contraseña incorrecta"}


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
            global PREPARE_ACTIVE
            with PREPARE_LOCK:
                PREPARE_ACTIVE += 1
            try:
                res = prepare_session(
                    str(req.get("profile_id", "")),
                    str(req.get("username", "")),
                    str(req.get("name", "")),
                    str(req.get("avatar_path", "")),
                    bool(req.get("fresh", False)),
                )
            except DataAccessError as exc:
                log(f"datos locales inaccesibles: {exc}")
                res = {"ok": False, "error": "data_unavailable", "detail": str(exc)}
            except Exception as exc:  # noqa: BLE001
                log(f"error preparando sesión: {exc}")
                res = {"ok": False, "error": f"No se pudo preparar la cuenta ({exc})."}
            finally:
                with PREPARE_LOCK:
                    PREPARE_ACTIVE -= 1
        elif action == "guest_prepare":
            res = prepare_guest_session()
        elif action == "gc":
            res = {"ok": True, "removed": gc()}
        elif action == "seal":
            profile_id = str(req.get("profile_id", ""))
            res = {"ok": True, "sealed": seal_user(profile_id, force=bool(req.get("force")))}
        elif action == "seal_inactive":
            with PREPARE_LOCK:
                busy = PREPARE_ACTIVE > 0
            if busy:
                res = {"ok": True, "sealed": 0, "skipped": "preparando_sesion"}
            else:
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
        elif action == "network_status":
            res = network_status()
        elif action == "wifi_scan":
            res = wifi_scan()
        elif action == "wifi_connect":
            res = wifi_connect(str(req.get("ssid", "")), str(req.get("password", "")))
        elif action == "bt_scan":
            res = bt_scan()
        elif action == "bt_pair":
            res = bt_pair(str(req.get("mac", "")))
        elif action == "root_auth":
            res = root_auth(str(req.get("password", "")))
        elif action in ("poweroff", "restart"):
            # Apagado/reinicio oculto del greeter: se para el roaming y se apaga o reinicia.
            mode = "reboot" if action == "restart" else "poweroff"
            def _do_power() -> None:
                time.sleep(0.6)
                try:
                    run(["systemctl", mode])
                except Exception as exc:  # noqa: BLE001
                    log(f"fallo en systemctl {mode}: {exc}")
            log(f"{'reinicio' if action == 'restart' else 'apagado'} solicitado desde el greeter")
            threading.Thread(target=_do_power, daemon=True).start()
            res = {"ok": True}
        else:
            res = {"ok": False, "error": "accion_desconocida"}
        try:
            self.wfile.write(json.dumps(res, ensure_ascii=False).encode() + b"\n")
        except OSError:
            pass


class ControlServer(socketserver.ThreadingMixIn, socketserver.UnixStreamServer):
    daemon_threads = True
    allow_reuse_address = True


class SessionEndHandler(socketserver.StreamRequestHandler):
    def handle(self) -> None:
        try:
            peer_uid = struct.unpack("3i", self.connection.getsockopt(socket.SOL_SOCKET, socket.SO_PEERCRED, struct.calcsize("3i")))[1]
        except Exception:
            return
        req: dict[str, Any] = {}
        try:
            raw = self.rfile.readline(4096)
            if raw:
                parsed = json.loads(raw.decode() or "{}")
                if isinstance(parsed, dict):
                    req = parsed
        except Exception:
            pass
        with LOCK:
            meta = next((m for m in list_meta() if user_exists(m.get("local_user", "")) and pwd.getpwnam(m.get("local_user", "")).pw_uid == peer_uid), None)
            guest_uid = None
            if user_exists(GUEST_USER):
                try:
                    guest_uid = pwd.getpwnam(GUEST_USER).pw_uid
                except KeyError:
                    guest_uid = None
        action = str(req.get("action") or "session_end")
        if action == "destroy_account":
            res: dict[str, Any]
            if meta:
                profile_id = str(meta["profile_id"])
                local_user = str(meta["local_user"])

                def _destroy_local_account() -> None:
                    time.sleep(0.25)
                    try:
                        with LOCK:
                            purge_local(profile_id)
                        log(f"cuenta local destruida: {local_user}")
                    except Exception as exc:  # noqa: BLE001
                        log(f"error destruyendo cuenta local ({local_user}): {exc}")

                threading.Thread(target=_destroy_local_account, daemon=True).start()
                res = {"ok": True}
            elif guest_uid is not None and peer_uid == guest_uid:
                res = {"ok": True}
                threading.Thread(target=cleanup_guest_session, daemon=True).start()
            else:
                res = {"ok": False, "error": "cuenta_local_no_encontrada"}
            try:
                self.wfile.write(json.dumps(res).encode() + b"\n")
                self.wfile.flush()
            except Exception:
                pass
            return
        if meta:
            # Cifrar en segundo plano: cerrar sesión debe devolver el greeter
            # al instante, sin dejar la pantalla de consola mientras se sella.
            profile_id = str(meta["profile_id"])
            local_user = str(meta["local_user"])

            def _seal_after_logout() -> None:
                try:
                    seal_user(profile_id, force=True)
                    log(f"sesión terminada: {local_user}")
                except Exception as exc:  # noqa: BLE001
                    log(f"error sellando al cerrar sesión ({local_user}): {exc}")

            threading.Thread(target=_seal_after_logout, daemon=True).start()
        elif guest_uid is not None and peer_uid == guest_uid:
            log("sesión de invitado terminada; limpiando")
            def _cleanup_guest_delayed() -> None:
                time.sleep(1.0)
                cleanup_guest_session()
            threading.Thread(target=_cleanup_guest_delayed, daemon=True).start()
        try:
            self.wfile.write(b'{"ok":true}\n')
            self.wfile.flush()
        except Exception:
            pass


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
    threading.Thread(target=guest_worker, daemon=True).start()
    # Al arrancar, limpiar cualquier invitado colgado y sellar homes inactivos.
    def _startup_cleanup() -> None:
        time.sleep(2)
        try:
            cleanup_guest_session()
        except Exception as exc:  # noqa: BLE001
            log(f"no se pudo limpiar invitado: {exc}")
        if os.environ.get("ASO_NO_STARTUP_SEAL", "") != "1":
            seal_inactive()

    threading.Thread(target=_startup_cleanup, daemon=True).start()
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
        def _fast_exit(*_args: Any) -> None:
            # No esperar a hilos bloqueados (descargas/cifrado) al apagar.
            os._exit(0)
        signal.signal(signal.SIGTERM, _fast_exit)
        signal.signal(signal.SIGINT, _fast_exit)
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
