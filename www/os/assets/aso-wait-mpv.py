#!/usr/bin/env python3
"""Espera a que mpv tenga el vídeo realmente dibujado (vo-configured y con
tiempo de reproducción avanzando) y crea el fichero marcador que desbloquea
el arranque del escritorio Cutefish.

Uso: aso-wait-mpv.py <socket-ipc-mpv> <fichero-marcador> [timeout_segundos]
"""
import json
import os
import socket
import sys
import time


def get_prop(sock_path, prop):
    s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    s.settimeout(0.4)
    try:
        s.connect(sock_path)
        s.sendall((json.dumps({"command": ["get_property", prop]}) + "\n").encode())
        buf = b""
        deadline = time.monotonic() + 0.5
        while time.monotonic() < deadline:
            chunk = s.recv(4096)
            if not chunk:
                break
            buf += chunk
            for line in buf.split(b"\n"):
                if not line.strip():
                    continue
                try:
                    msg = json.loads(line)
                except Exception:
                    continue
                if msg.get("event") is not None:
                    continue
                if "data" in msg or "error" in msg:
                    return msg.get("data") if msg.get("error") == "success" else None
        return None
    except Exception:
        return None
    finally:
        try:
            s.close()
        except Exception:
            pass


def main():
    if len(sys.argv) < 3:
        return 1
    sock_path = sys.argv[1]
    marker = sys.argv[2]
    timeout = float(sys.argv[3]) if len(sys.argv) > 3 else 20.0
    deadline = time.monotonic() + timeout
    visible = False
    vc_since = None
    while time.monotonic() < deadline:
        if os.path.exists(sock_path):
            if get_prop(sock_path, "vo-configured") is True:
                tp = get_prop(sock_path, "time-pos")
                if isinstance(tp, (int, float)) and tp >= 0.05:
                    visible = True
                    break
                if vc_since is None:
                    vc_since = time.monotonic()
                elif time.monotonic() - vc_since > 0.8:
                    # vo-configured activo pero time-pos aún no disponible
                    visible = True
                    break
            else:
                vc_since = None
        time.sleep(0.05)
    if visible:
        # Margen mínimo para que el primer fotograma esté ya pintado.
        time.sleep(0.25)
    else:
        # Si mpv no llega a arrancar/dibujar, no bloquear el escritorio.
        time.sleep(0.1)
    try:
        with open(marker, "w") as fh:
            fh.write("1\n")
        os.chmod(marker, 0o600)
    except Exception:
        pass
    return 0


if __name__ == "__main__":
    sys.exit(main())
