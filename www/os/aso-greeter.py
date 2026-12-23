#!/usr/bin/env python3
"""aso-greeter — pantalla de login de ASOLinux con QR de VerificASO.

Corre dentro de `cage` como usuario `greeter`. Sirve una página local a
Chromium y habla con:
  - VerificASO: POST /api/desktop/qr/start y /api/desktop/qr/status
  - aso-roaming: socket /run/aso-roaming/control.sock (preparar cuenta local)
  - greetd: IPC por $GREETD_SOCK para lanzar Cutefish Wayland
"""
from __future__ import annotations

import json
import os
import socket
import struct
import subprocess
import sys
import threading
import time
import urllib.error
import urllib.request
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from typing import Any

VERIFICASO_URL = os.environ.get("ASO_VERIFICASO_URL", "https://verificaso.aedm.org.es").rstrip("/")
CONTROL_SOCKET = os.environ.get("ASO_ROAMING_SOCKET", "/run/aso-roaming/control.sock")
SESSION_CMD = os.environ.get("ASO_SESSION_CMD", "/run/current-system/sw/bin/aso-session")
LISTEN_PORT = int(os.environ.get("ASO_GREETER_PORT", "8788"))
HOSTNAME = os.environ.get("ASO_GREETER_HOSTNAME") or socket.gethostname()

LOCK = threading.RLock()
STATE: dict[str, Any] = {
    "session": None,  # {id, secret, qr_url, expires_at}
    "qr_svg": "",
    "error": "",
    "approved_user": None,
    "phase": "starting",  # starting | waiting | starting_session | starting_session_error
}


def log(msg: str) -> None:
    print(f"[aso-greeter] {msg}", flush=True)


def control_request(req: dict[str, Any], timeout: float = 120) -> dict[str, Any]:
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


def verificado_request(path: str, payload: dict[str, Any] | None = None, timeout: float = 10) -> dict[str, Any]:
    data = json.dumps(payload or {}).encode()
    req = urllib.request.Request(
        f"{VERIFICASO_URL}{path}",
        data=data,
        method="POST",
        headers={"Content-Type": "application/json", "User-Agent": "ASOLinux-Greeter/1.0"},
    )
    with urllib.request.urlopen(req, timeout=timeout) as resp:
        return json.loads(resp.read().decode())


def make_qr_svg(text: str) -> str:
    res = subprocess.run(
        ["qrencode", "-t", "SVG", "-s", "8", "-m", "4", "-o", "-", text],
        text=True,
        capture_output=True,
        timeout=5,
    )
    if res.returncode != 0:
        raise RuntimeError(res.stderr.strip() or "qrencode falló")
    return res.stdout


def start_session() -> None:
    with LOCK:
        try:
            data = verificado_request("/api/desktop/qr/start", {"hostname": HOSTNAME}, timeout=12)
            if not data.get("ok"):
                raise RuntimeError("respuesta inválida")
            url = str(data["qr_url"])
            STATE["session"] = {
                "id": str(data["id"]),
                "secret": str(data["secret"]),
                "qr_url": url,
                "expires_at": str(data.get("expires_at", "")),
                "device_label": str(data.get("device_label", "")),
            }
            STATE["qr_svg"] = make_qr_svg(url)
            STATE["error"] = ""
            STATE["approved_user"] = None
            STATE["phase"] = "waiting"
        except Exception as exc:
            STATE["session"] = None
            STATE["qr_svg"] = ""
            STATE["error"] = "Sin conexión con VerificASO. Reintentando…"
            STATE["phase"] = "starting"
            log(f"no se pudo crear QR: {exc}")


def greetd_ipc(req: dict[str, Any], sock_path: str, timeout: float = 20) -> dict[str, Any]:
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


def launch_desktop(local_user: str) -> None:
    sock_path = os.environ.get("GREETD_SOCK", "")
    if not sock_path:
        raise RuntimeError("GREETD_SOCK no definido")
    resp = greetd_ipc({"type": "create_session", "username": local_user}, sock_path)
    if resp.get("type") != "success":
        raise RuntimeError(f"create_session: {resp}")
    resp = greetd_ipc(
        {
            "type": "start_session",
            "cmd": [SESSION_CMD],
            "env": [
                "PATH=/run/current-system/sw/bin:/run/wrappers/bin",
                "LANG=es_ES.UTF-8",
                "LANGUAGE=es_ES:es",
                "LC_ALL=es_ES.UTF-8",
                "XDG_SESSION_TYPE=wayland",
                "XDG_CURRENT_DESKTOP=Cutefish",
                "QT_QPA_PLATFORM=wayland",
            ],
        },
        sock_path,
    )
    if resp.get("type") != "success":
        raise RuntimeError(f"start_session: {resp}")


def activate_user(user: dict[str, Any]) -> None:
    profile_id = str(user.get("id") or "")
    username = str(user.get("username") or "")
    full_name = " ".join(x for x in (user.get("nombre"), user.get("apellido")) if x).strip() or username
    res = control_request(
        {"action": "prepare", "profile_id": profile_id, "username": username, "name": full_name},
        timeout=120,
    )
    if not res.get("ok"):
        if res.get("error") == "active_elsewhere":
            raise RuntimeError(f"Esta cuenta ya tiene una sesión abierta en {res.get('active_on', 'otro PC')}.")
        raise RuntimeError(f"No se pudo preparar la cuenta: {res.get('error', 'error')}")
    local_user = str(res["local_user"])
    STATE["approved_user"] = {"name": full_name or username, "local_user": local_user}
    STATE["phase"] = "starting_session"
    try:
        launch_desktop(local_user)
    except Exception as exc:
        STATE["phase"] = "starting_session_error"
        STATE["error"] = f"No se pudo iniciar Cutefish: {exc}"
        log(str(exc))
        return
    # greetd arranca la sesión cuando termina el greeter.
    log(f"sesión lanzada para {local_user} ({profile_id})")
    threading.Timer(0.8, lambda: os._exit(0)).start()


def poll() -> dict[str, Any]:
    with LOCK:
        if STATE["phase"] in ("starting_session", "starting_session_error"):
            return public_state()
        if STATE["phase"] == "starting" or not STATE["session"]:
            start_session()
            return public_state()
        s = STATE["session"]
        try:
            data = verificado_request(
                "/api/desktop/qr/status",
                {"id": s["id"], "secret": s["secret"]},
                timeout=8,
            )
            status = data.get("status")
            if status == "approved" and data.get("user"):
                user = data["user"]
                STATE["phase"] = "starting_session"
                STATE["approved_user"] = {
                    "name": " ".join(x for x in (user.get("nombre"), user.get("apellido")) if x).strip() or user.get("username", ""),
                }
                try:
                    activate_user(user)
                except Exception as exc:
                    STATE["phase"] = "starting_session_error"
                    STATE["error"] = str(exc)
                return public_state()
            if status in ("expired", "cancelled", "consumed", "unknown"):
                start_session()
                return public_state()
        except Exception as exc:
            STATE["error"] = "Comprobando conexión…"
            log(f"poll error: {exc}")
            return public_state()
        return public_state()


def public_state() -> dict[str, Any]:
    with LOCK:
        session = STATE["session"]
        return {
            "phase": STATE["phase"],
            "qr_svg": STATE["qr_svg"],
            "qr_url": session.get("qr_url") if session else None,
            "device_label": session.get("device_label") if session else None,
            "error": STATE["error"],
            "approved_user": STATE["approved_user"],
            "expires_at": session.get("expires_at") if session else None,
        }


HTML = """<!doctype html>
<html lang="es"><head><meta charset="utf-8"><meta name="viewport" content="width=device-width,initial-scale=1">
<title>ASOLinux</title>
<style>
:root{color-scheme:light;--verde:#36e452;--negro:#111}
*{box-sizing:border-box}
html,body{margin:0;height:100%;background:#fff;color:var(--negro);font-family:system-ui,-apple-system,"Segoe UI",sans-serif}
body{display:flex;align-items:center;justify-content:center;padding:24px}
.card{width:min(92vw,760px);text-align:center}
h1{font-size:46px;font-weight:300;margin:0 0 8px;letter-spacing:-1px}
h1 span{color:var(--verde)}
p{margin:8px 0;font-size:18px;line-height:1.4}
.qr{width:min(62vw,360px);max-height:52vh;margin:20px auto 14px;background:#fff;display:flex;align-items:center;justify-content:center}
.qr svg{width:100%;height:auto;display:block}
.status{color:#666;font-size:15px;min-height:22px}
.error{color:#b00020;font-size:15px;min-height:20px}
.url{font-family:ui-monospace,monospace;font-size:12px;color:#777;word-break:break-all}
.done{font-size:26px;font-weight:600}
.footer{position:fixed;bottom:18px;left:0;right:0;font-size:12px;color:#888}
</style></head>
<body><main class="card">
<h1>ASO<span>Linux</span></h1>
<p>Escanea el código con <strong>ASO.app</strong> y desliza para confirmar el acceso.</p>
<div id="qr" class="qr"></div>
<p id="status" class="status">Conectando con VerificASO…</p>
<p id="error" class="error"></p>
<p id="url" class="url"></p>
<p class="footer">Cada persona usa su propia cuenta. Los datos se borran tras 30 días sin entrar.</p>
</main>
<script>
const qr=document.getElementById('qr'), statusEl=document.getElementById('status'), errEl=document.getElementById('error'), urlEl=document.getElementById('url');
let lastSvg='';
async function tick(){
  try{
    const res=await fetch('/api/poll',{cache:'no-store'});
    const s=await res.json();
    if(s.phase==='starting_session'){
      qr.innerHTML=''; urlEl.textContent='';
      statusEl.innerHTML='<span class="done">Entrando como '+(s.approved_user?.name||'')+'…</span>';
      errEl.textContent='';
      clearInterval(timer);
      return;
    }
    if(s.phase==='starting_session_error'){
      statusEl.textContent=''; errEl.textContent=s.error||'Error al iniciar sesión';
      return;
    }
    if(s.qr_svg && s.qr_svg!==lastSvg){ qr.innerHTML=s.qr_svg; lastSvg=s.qr_svg; }
    if(s.error){ errEl.textContent=s.error; } else { errEl.textContent=''; }
    if(s.phase==='waiting'){ statusEl.textContent='Esperando confirmación en ASO.app…'; urlEl.textContent=s.qr_url||''; }
    else { statusEl.textContent='Conectando con VerificASO…'; urlEl.textContent=''; }
  }catch(e){
    statusEl.textContent='Sin conexión con el servicio de login…';
  }
}
tick();
const timer=setInterval(tick,2000);
</script></body></html>"""


class Handler(BaseHTTPRequestHandler):
    def log_message(self, fmt: str, *args: Any) -> None:
        return

    def do_GET(self) -> None:  # noqa: N802
        if self.path in ("/", "/index.html"):
            body = HTML.encode()
            self.send_response(200)
            self.send_header("Content-Type", "text/html; charset=utf-8")
            self.send_header("Content-Length", str(len(body)))
            self.send_header("Cache-Control", "no-store")
            self.end_headers()
            self.wfile.write(body)
            return
        if self.path == "/health":
            body = b"ok"
            self.send_response(200)
            self.send_header("Content-Length", "2")
            self.end_headers()
            self.wfile.write(body)
            return
        if self.path == "/api/poll":
            self._json(poll())
            return
        self.send_error(404)

    def _json(self, data: dict[str, Any]) -> None:
        raw = json.dumps(data, ensure_ascii=False).encode()
        self.send_response(200)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(raw)))
        self.send_header("Cache-Control", "no-store")
        self.end_headers()
        self.wfile.write(raw)


def main() -> None:
    threading.Thread(target=start_session, daemon=True).start()
    httpd = ThreadingHTTPServer(("127.0.0.1", LISTEN_PORT), Handler)
    httpd.daemon_threads = True
    log(f"greeter en http://127.0.0.1:{LISTEN_PORT}")
    httpd.serve_forever()


if __name__ == "__main__":
    main()
