#!/usr/bin/env python3
"""aso-greeter — backend de la pantalla de login de ASOLinux.

Corre dentro de `cage` como usuario `greeter`. El UI nativo (Skia + SDL) se
comunica con este proceso por un socket Unix local. Este backend habla con:
  - VerificASO: POST /api/desktop/qr/start y /api/desktop/qr/status
  - aso-roaming: socket /run/aso-roaming/control.sock (cuenta, red, BT, root)
  - greetd: IPC por $GREETD_SOCK para lanzar Cutefish Wayland
"""
from __future__ import annotations

import hmac
import json
import os
import secrets
import socket
import socketserver
import struct
import subprocess
import sys
import tempfile
import threading
import time
import urllib.error
import urllib.parse
import urllib.request
from typing import Any

VERIFICASO_URL = os.environ.get("ASO_VERIFICASO_URL", "https://verificaso.aedm.org.es").rstrip("/")
CONTROL_SOCKET = os.environ.get("ASO_ROAMING_SOCKET", "/run/aso-roaming/control.sock")
SESSION_CMD = os.environ.get("ASO_SESSION_CMD", "/run/current-system/sw/bin/aso-session")
ROOT_GUI_CMD = os.environ.get("ASO_ROOT_GUI_CMD", "/run/current-system/sw/bin/aso-root-gui")
ROOT_TTY_CMD = os.environ.get("ASO_ROOT_TTY_CMD", "/run/current-system/sw/bin/aso-root-tty")
UI_SOCKET = os.environ.get("ASO_GREETER_SOCKET") or os.path.join(
    tempfile.gettempdir(), f"aso-greeter-{os.getuid()}.sock"
)
AVATAR_FILE = os.path.join(tempfile.gettempdir(), f"aso-greeter-avatar-{os.getuid()}.png")
HOSTNAME = os.environ.get("ASO_GREETER_HOSTNAME") or socket.gethostname()

LOCK = threading.RLock()
STATE: dict[str, Any] = {
    "phase": "starting",  # starting | waiting | starting_session | starting_session_error
    "session": None,
    "qr_matrix": [],
    "error": "",
    "approved_user": None,
    "stage": "",
    "error_code": "",
    "pending_user": None,
    "net": {
        "wifi": {"available": False, "connected": False, "ssid": "", "ethernet": False},
        "bluetooth": {"available": False, "powered": False},
    },
}
ROOT_TOKENS: dict[str, float] = {}
ROOT_TOKEN_TTL = 180.0


def log(msg: str) -> None:
    print(f"[aso-greeter] {msg}", flush=True)


STAGE_LINES = [
    "Moviendo usuario…",
    "Desencriptando tus datos…",
    "Obteniendo identidad…",
    "Preparando el escritorio…",
    "Recuperando tus archivos…",
    "Cargando tus aplicaciones…",
]


def set_stage(text: str) -> None:
    with LOCK:
        STATE["stage"] = text


def stage_cycler(stop: threading.Event) -> None:
    idx = 0
    while not stop.wait(4.0):
        idx = (idx + 1) % len(STAGE_LINES)
        set_stage(STAGE_LINES[idx])


def fetch_avatar(profile_id: str) -> str:
    """Descarga la foto de perfil pública de VerificASO para el greeter."""
    if not profile_id:
        return ""
    url = f"{VERIFICASO_URL}/api/avatar/{urllib.parse.quote(profile_id)}?format=png"
    req = urllib.request.Request(url, headers={"User-Agent": "ASOLinux-Greeter/1.0"})
    try:
        with urllib.request.urlopen(req, timeout=8) as resp:
            data = resp.read(3 * 1024 * 1024)
        if not data.startswith(b"\x89PNG\r\n\x1a\n"):
            log(f"avatar con formato inválido ({len(data)} bytes)")
            return ""
        tmp = AVATAR_FILE + ".tmp"
        with open(tmp, "wb") as fh:
            fh.write(data)
        os.chmod(tmp, 0o600)
        os.replace(tmp, AVATAR_FILE)
        return AVATAR_FILE
    except Exception as exc:  # noqa: BLE001
        log(f"no se pudo descargar la foto de perfil: {exc}")
        return ""


def control_request(req: dict[str, Any], timeout: float = 30.0) -> dict[str, Any]:
    with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as sock:
        sock.settimeout(timeout)
        sock.connect(CONTROL_SOCKET)
        sock.sendall(json.dumps(req).encode() + b"\n")
        data = b""
        while not data.endswith(b"\n"):
            chunk = sock.recv(65536)
            if not chunk:
                break
            data += chunk
    return json.loads(data.decode() or "{}")


def verificado_request(path: str, payload: dict[str, Any] | None = None, timeout: float = 8) -> dict[str, Any]:
    data = json.dumps(payload or {}).encode()
    req = urllib.request.Request(
        f"{VERIFICASO_URL}{path}",
        data=data,
        method="POST",
        headers={"Content-Type": "application/json", "User-Agent": "ASOLinux-Greeter/1.0"},
    )
    try:
        with urllib.request.urlopen(req, timeout=timeout) as resp:
            return json.loads(resp.read().decode())
    except urllib.error.HTTPError as exc:
        # Un QR caducado/desconocido puede responder 404/410 con JSON
        # {"status":"unknown"}; hay que devolverlo para que el QR se renueve.
        try:
            body = exc.read().decode()
            parsed = json.loads(body)
            if isinstance(parsed, dict):
                return parsed
        except Exception:
            pass
        raise


def make_qr_matrix(text: str) -> list[str]:
    res = subprocess.run(
        ["qrencode", "-t", "ASCII", "-s", "1", "-m", "4", "-o", "-", text],
        text=True,
        capture_output=True,
        timeout=5,
    )
    if res.returncode != 0:
        raise RuntimeError(res.stderr.strip() or "qrencode falló")
    rows: list[str] = []
    for line in res.stdout.splitlines():
        if not line:
            continue
        # qrencode ASCII: 2 caracteres por módulo ("##" oscuro, "  " claro).
        bits = []
        for i in range(0, len(line), 2):
            bits.append("1" if line[i : i + 2] == "##" else "0")
        rows.append("".join(bits))
    if not rows:
        raise RuntimeError("qrencode no generó matriz")
    return rows


def greetd_ipc(req: dict[str, Any], sock_path: str, timeout: float = 20.0) -> dict[str, Any]:
    with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as sock:
        sock.settimeout(timeout)
        sock.connect(sock_path)
        payload = json.dumps(req).encode()
        sock.sendall(struct.pack("=I", len(payload)) + payload)
        raw_len = b""
        while len(raw_len) < 4:
            chunk = sock.recv(4 - len(raw_len))
            if not chunk:
                raise RuntimeError("greetd cerró la conexión")
            raw_len += chunk
        length = struct.unpack("=I", raw_len)[0]
        body = b""
        while len(body) < length:
            chunk = sock.recv(length - len(body))
            if not chunk:
                break
            body += chunk
        return json.loads(body.decode())


def greetd_start(username: str, cmd: list[str], env: list[str], timeout: float = 20.0) -> None:
    sock_path = os.environ.get("GREETD_SOCK", "")
    if not sock_path:
        raise RuntimeError("GREETD_SOCK no definido")
    resp = greetd_ipc({"type": "create_session", "username": username}, sock_path, timeout=timeout)
    if resp.get("type") != "success":
        raise RuntimeError(f"create_session: {resp}")
    resp = greetd_ipc(
        {"type": "start_session", "cmd": cmd, "env": env},
        sock_path,
        timeout=timeout,
    )
    if resp.get("type") != "success":
        raise RuntimeError(f"start_session: {resp}")


def launch_desktop(local_user: str) -> None:
    greetd_start(
        local_user,
        [SESSION_CMD],
        [
            "PATH=/run/current-system/sw/bin:/run/wrappers/bin",
            "LANG=es_ES.UTF-8",
            "LANGUAGE=es_ES:es",
            "LC_ALL=es_ES.UTF-8",
            "XDG_SESSION_TYPE=wayland",
            "XDG_CURRENT_DESKTOP=Cutefish",
            "QT_QPA_PLATFORM=wayland",
        ],
    )


def launch_root_session(mode: str) -> None:
    if mode not in ("gui", "tty"):
        raise RuntimeError("modo de sesión root inválido")
    cmd = [ROOT_GUI_CMD if mode == "gui" else ROOT_TTY_CMD]
    env = [
        "PATH=/run/current-system/sw/bin:/run/wrappers/bin",
        "LANG=es_ES.UTF-8",
        "LANGUAGE=es_ES:es",
        "LC_ALL=es_ES.UTF-8",
        "HOME=/root",
        "USER=root",
        "LOGNAME=root",
    ]
    if mode == "gui":
        env += [
            "XDG_SESSION_TYPE=wayland",
            "XDG_CURRENT_DESKTOP=Cutefish",
            "QT_QPA_PLATFORM=wayland",
        ]
    else:
        env += ["TERM=linux"]
    greetd_start("root", cmd, env)


def activate_user(user: dict[str, Any], avatar: str = "", fresh: bool = False) -> None:
    profile_id = str(user.get("id") or "")
    username = str(user.get("username") or "")
    full_name = " ".join(x for x in (user.get("nombre"), user.get("apellido")) if x).strip() or username
    started = time.monotonic()
    log(f"preparando cuenta {profile_id} ({username}) fresh={fresh}…")
    set_stage("Moviendo usuario…")
    stop_cycle = threading.Event()
    threading.Thread(target=stage_cycler, args=(stop_cycle,), daemon=True).start()
    try:
        res = control_request(
            {
                "action": "prepare",
                "profile_id": profile_id,
                "username": username,
                "name": full_name,
                "avatar_path": avatar,
                "fresh": fresh,
            },
            timeout=600,
        )
    finally:
        stop_cycle.set()
    log(f"cuenta preparada en {time.monotonic() - started:.1f}s: {res.get('source', '')}")
    if not res.get("ok"):
        if res.get("error") == "data_unavailable":
            with LOCK:
                STATE["phase"] = "starting_session_error"
                STATE["stage"] = ""
                STATE["error"] = "No se puede acceder a tus datos. Se creará una cuenta nueva."
                STATE["error_code"] = "data_unavailable"
                STATE["approved_user"] = {"name": full_name or username, "avatar": avatar}
                STATE["pending_user"] = dict(user)
            log("datos cifrados inaccesibles; se ofrece crear cuenta nueva")
            return
        if res.get("error") == "active_elsewhere":
            raise RuntimeError(f"Esta cuenta ya tiene una sesión abierta en {res.get('active_on', 'otro PC')}.")
        raise RuntimeError(f"No se pudo preparar la cuenta: {res.get('error', 'error')}")
    local_user = str(res["local_user"])
    with LOCK:
        STATE["approved_user"] = {"name": full_name or username, "local_user": local_user, "avatar": avatar}
        STATE["phase"] = "starting_session"
        STATE["stage"] = "Preparando el escritorio…"
        STATE["error"] = ""
        STATE["error_code"] = ""
        STATE["pending_user"] = None
    try:
        launch_desktop(local_user)
    except Exception as exc:
        with LOCK:
            STATE["phase"] = "starting_session_error"
            STATE["stage"] = ""
            STATE["error"] = f"No se pudo iniciar Cutefish: {exc}"
            STATE["error_code"] = ""
        log(str(exc))
        return
    log(f"sesión lanzada para {local_user} ({profile_id})")
    threading.Timer(0.9, lambda: os._exit(0)).start()


def _run_activate(user: dict[str, Any], avatar: str, fresh: bool = False) -> None:
    try:
        activate_user(user, avatar, fresh)
    except Exception as exc:
        msg = str(exc)
        if isinstance(exc, (TimeoutError, socket.timeout)) or msg == "timed out":
            msg = "La preparación de la cuenta tardó demasiado. Vuelve atrás e inténtalo de nuevo."
        with LOCK:
            STATE["phase"] = "starting_session_error"
            STATE["stage"] = ""
            STATE["error"] = msg
            STATE["error_code"] = ""
        log(f"error preparando sesión: {exc}")


def activate_guest() -> None:
    with LOCK:
        STATE["approved_user"] = {"name": "Invitado", "avatar": ""}
        STATE["phase"] = "starting_session"
        STATE["stage"] = "Preparando la sesión de invitado…"
        STATE["error"] = ""
    res = control_request({"action": "guest_prepare"}, timeout=60)
    if not res.get("ok"):
        raise RuntimeError(f"No se pudo preparar la sesión de invitado: {res.get('error', 'error')}")
    local_user = str(res.get("local_user") or "invitado")
    with LOCK:
        STATE["stage"] = "Preparando el escritorio…"
    try:
        launch_desktop(local_user)
    except Exception as exc:
        with LOCK:
            STATE["phase"] = "starting_session_error"
            STATE["stage"] = ""
            STATE["error"] = f"No se pudo iniciar Cutefish: {exc}"
        log(f"guest session error: {exc}")
        raise RuntimeError(f"No se pudo iniciar Cutefish: {exc}") from exc
    log(f"sesión de invitado lanzada para {local_user}")
    threading.Timer(0.9, lambda: os._exit(0)).start()


def qr_worker() -> None:
    """Hilo único que gestiona el ciclo de vida del QR sin bloquear el UI."""
    while True:
        with LOCK:
            phase = STATE["phase"]
            session = STATE["session"]
        if phase in ("starting_session", "starting_session_error"):
            time.sleep(0.5)
            continue

        if phase == "starting" or not session:
            try:
                data = verificado_request("/api/desktop/qr/start", {"hostname": HOSTNAME}, timeout=6)
                if not data.get("ok"):
                    raise RuntimeError("respuesta inválida")
                url = str(data["qr_url"])
                matrix = make_qr_matrix(url)
                new_session = {
                    "id": str(data["id"]),
                    "secret": str(data["secret"]),
                    "expires_at": str(data.get("expires_at", "")),
                    "device_label": str(data.get("device_label", "")),
                }
                with LOCK:
                    STATE["session"] = new_session
                    STATE["qr_matrix"] = matrix
                    STATE["error"] = ""
                    STATE["approved_user"] = None
                    STATE["phase"] = "waiting"
                log("QR creado")
            except Exception as exc:
                with LOCK:
                    STATE["session"] = None
                    STATE["qr_matrix"] = []
                    STATE["error"] = "Sin conexión. Reintentando…"
                    STATE["phase"] = "starting"
                log(f"no se pudo crear QR: {exc}")
                time.sleep(2.5)
            continue

        try:
            data = verificado_request(
                "/api/desktop/qr/status",
                {"id": session["id"], "secret": session["secret"]},
                timeout=5,
            )
            status = data.get("status")
            if status == "approved" and data.get("user"):
                user = data["user"]
                full_name = " ".join(x for x in (user.get("nombre"), user.get("apellido")) if x).strip()
                avatar = fetch_avatar(str(user.get("id") or ""))
                with LOCK:
                    # Mantener la tarjeta visible mientras se obtiene la foto.
                    STATE["phase"] = "starting_session"
                    STATE["approved_user"] = {
                        "name": full_name or str(user.get("username", "")),
                        "avatar": avatar,
                    }
                    STATE["stage"] = "Moviendo usuario…"
                    STATE["error"] = ""
                _run_activate(user, avatar, False)
                continue
            if status in ("expired", "cancelled", "consumed", "unknown"):
                with LOCK:
                    STATE["session"] = None
                    STATE["qr_matrix"] = []
                    STATE["phase"] = "starting"
                continue
            with LOCK:
                if STATE["error"] and STATE["phase"] == "waiting":
                    STATE["error"] = ""
        except Exception as exc:
            with LOCK:
                STATE["error"] = "Sin conexión. Reintentando…"
            log(f"poll error: {exc}")
            time.sleep(1.5)
            continue
        time.sleep(1.0)


def net_worker() -> None:
    while True:
        try:
            res = control_request({"action": "network_status"}, timeout=5)
            if res.get("ok"):
                with LOCK:
                    STATE["net"] = {
                        "wifi": res.get("wifi", STATE["net"]["wifi"]),
                        "bluetooth": res.get("bluetooth", STATE["net"]["bluetooth"]),
                    }
        except Exception:
            pass
        time.sleep(5.0)


def public_state() -> dict[str, Any]:
    with LOCK:
        return {
            "ok": True,
            "phase": STATE["phase"],
            "qr_matrix": STATE["qr_matrix"],
            "error": STATE["error"],
            "approved_user": STATE["approved_user"],
            "stage": STATE["stage"],
            "error_code": STATE["error_code"],
            "net": STATE["net"],
        }


def handle_ui_request(req: dict[str, Any]) -> dict[str, Any]:
    cmd = req.get("cmd")
    if cmd == "state":
        return public_state()

    if cmd == "wifi_scan":
        return control_request({"action": "wifi_scan"}, timeout=35)

    if cmd == "wifi_connect":
        ssid = str(req.get("ssid", "")).strip()
        password = str(req.get("password", ""))
        if not ssid:
            return {"ok": False, "error": "SSID vacío"}
        log(f"conectando Wi-Fi: {ssid}")
        res = control_request(
            {"action": "wifi_connect", "ssid": ssid, "password": password},
            timeout=75,
        )
        if res.get("ok"):
            log(f"Wi-Fi conectado: {ssid}")
        return res

    if cmd == "bt_scan":
        return control_request({"action": "bt_scan"}, timeout=35)

    if cmd == "bt_pair":
        mac = str(req.get("mac", "")).strip()
        if not mac:
            return {"ok": False, "error": "Dispositivo vacío"}
        return control_request({"action": "bt_pair", "mac": mac}, timeout=45)

    # Confirmar creación de cuenta nueva cuando los datos cifrados no se pueden abrir.
    if cmd == "session_new_account":
        with LOCK:
            user = STATE.get("pending_user")
            approved = STATE.get("approved_user") or {}
            avatar = str(approved.get("avatar") or "")
            name = str(approved.get("name") or "")
            if not isinstance(user, dict) or not user.get("id"):
                return {"ok": False, "error": "No hay ninguna cuenta pendiente"}
            STATE["phase"] = "starting_session"
            STATE["stage"] = "Moviendo usuario…"
            STATE["error"] = ""
            STATE["error_code"] = ""
            STATE["approved_user"] = {"name": name, "avatar": avatar}
        threading.Thread(target=_run_activate, args=(user, avatar, True), daemon=True).start()
        log("usuario confirma crear cuenta nueva")
        return {"ok": True}

    # Acceso de invitado oculto: escribir «invitado» en el greeter.
    # Volver atrás desde la pantalla de error: descartar el intento y generar
    # un QR nuevo sin reiniciar el greeter.
    if cmd == "session_reset":
        with LOCK:
            STATE["phase"] = "starting"
            STATE["error"] = ""
            STATE["error_code"] = ""
            STATE["stage"] = ""
            STATE["approved_user"] = None
            STATE["pending_user"] = None
            STATE["session"] = None
            STATE["qr_matrix"] = []
        try:
            os.unlink(AVATAR_FILE)
        except OSError:
            pass
        log("sesión cancelada por el usuario; generando QR nuevo")
        return {"ok": True}

    if cmd == "guest_start":
        try:
            activate_guest()
        except Exception as exc:
            with LOCK:
                STATE["phase"] = "starting_session_error"
                STATE["error"] = str(exc)
            return {"ok": False, "error": str(exc)}
        return {"ok": True}

    # Apagado oculto del greeter: detener el roaming y apagar.
    if cmd == "poweroff":
        return control_request({"action": "poweroff"}, timeout=5)

    # Reinicio oculto del greeter: escribir «reiniciar» + Enter.
    if cmd == "restart":
        return control_request({"action": "restart"}, timeout=5)

    if cmd == "root_auth":
        password = str(req.get("password", ""))
        res = control_request({"action": "root_auth", "password": password}, timeout=10)
        if not res.get("ok"):
            return {"ok": False, "error": str(res.get("error") or "Contraseña incorrecta")}
        token = secrets.token_urlsafe(24)
        now = time.monotonic()
        with LOCK:
            for k in [k for k, ts in ROOT_TOKENS.items() if now - ts > ROOT_TOKEN_TTL]:
                ROOT_TOKENS.pop(k, None)
            ROOT_TOKENS[token] = now
        log("contraseña root correcta")
        return {"ok": True, "token": token}

    if cmd == "root_start":
        token = str(req.get("token", ""))
        mode = str(req.get("mode", ""))
        now = time.monotonic()
        valid = False
        with LOCK:
            ts = ROOT_TOKENS.pop(token, None)
            valid = ts is not None and (now - ts) <= ROOT_TOKEN_TTL
        if not valid:
            return {"ok": False, "error": "Sesión de emergencia caducada"}
        try:
            launch_root_session(mode)
        except Exception as exc:
            log(f"root session error: {exc}")
            return {"ok": False, "error": str(exc)}
        log(f"sesión root lanzada: {mode}")
        threading.Timer(0.9, lambda: os._exit(0)).start()
        return {"ok": True}

    return {"ok": False, "error": "comando desconocido"}


class UIHandler(socketserver.StreamRequestHandler):
    def handle(self) -> None:
        try:
            raw = self.rfile.readline(1024 * 1024)
            req = json.loads(raw.decode() or "{}")
            res = handle_ui_request(req)
        except Exception as exc:
            res = {"ok": False, "error": str(exc)}
        try:
            self.wfile.write(json.dumps(res, ensure_ascii=False).encode() + b"\n")
        except Exception:
            pass


class UIServer(socketserver.ThreadingMixIn, socketserver.UnixStreamServer):
    daemon_threads = True
    allow_reuse_address = True


def main() -> None:
    try:
        os.unlink(UI_SOCKET)
    except FileNotFoundError:
        pass
    server = UIServer(UI_SOCKET, UIHandler)
    os.chmod(UI_SOCKET, 0o600)
    threading.Thread(target=qr_worker, daemon=True).start()
    threading.Thread(target=net_worker, daemon=True).start()
    log(f"backend listo en {UI_SOCKET}")
    try:
        server.serve_forever()
    finally:
        try:
            os.unlink(UI_SOCKET)
        except FileNotFoundError:
            pass


if __name__ == "__main__":
    main()
