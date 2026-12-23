#!/usr/bin/env python3
"""Avisa a aso-roaming de que la sesión del usuario ha terminado (se cifra su home)."""
import socket

try:
    sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    sock.connect("/run/aso-roaming/session.sock")
    sock.sendall(b'{"action":"session_end"}\n')
    sock.shutdown(socket.SHUT_WR)
    sock.recv(1024)
    sock.close()
except OSError:
    pass
