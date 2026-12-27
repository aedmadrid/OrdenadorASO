#!/usr/bin/env bash
# aso-update — actualización remota de ASOLinux.
#
# 1. Descarga el repositorio público OrdenadorASO (www/os).
# 2. Valida la sintaxis y sustituye archivos + cutefish-nixos con copia de
#    seguridad (hardware-configuration.nix, claves y /ASO no se tocan).
# 3. Actualiza el flake (nixpkgs = parches de seguridad) y ejecuta
#    nixos-rebuild switch. Si algo falla, restaura la configuración anterior.
#
# Uso: aso-update [--check]
#   --check: solo descarga, valida e informa de cambios; no modifica nada.

set -euo pipefail

CHECK_ONLY=0
if [ "${1:-}" = "--check" ]; then
  CHECK_ONLY=1
fi

DEST="${ASO_NIXOS_DIR:-/etc/nixos}"
REPO_TARBALL="${ASO_UPDATE_TARBALL:-https://github.com/aedmadrid/OrdenadorASO/archive/refs/heads/main.tar.gz}"
FILES=(flake.nix configuration.nix aso-login.nix aso-apps.nix aso-refind.nix refind.nix aso-installer.nix aso-tools.nix aso-instalador.sh aso-update.sh aso-roaming.py aso-greeter.py aso-session-end.py helium.nix)
TREES=(cutefish-nixos assets)
BACKUP_ROOT="$DEST/backups"
TIMESTAMP="$(date +%Y%m%d_%H%M%S)"
BACKUP_DIR="$BACKUP_ROOT/asoupdate_$TIMESTAMP"

log() { echo "[aso-update] $*"; }

# El hostname lo fija el instalador en cada PC; no debe perderse al copiar la
# configuration.nix del repo (que trae el valor por defecto "asolinux").
CURRENT_HOST="$(sed -n 's/^[[:space:]]*networking\.hostName = "\([^"]*\)";.*/\1/p' "$DEST/configuration.nix" 2>/dev/null | head -1)"
[ -n "$CURRENT_HOST" ] || CURRENT_HOST="asolinux"
normalize_config() {
  sed -E 's/^([[:space:]]*networking\.hostName = )"[^"]*";/\1"ASO_HOSTNAME";/' "$1"
}

mkdir -p /run/lock
exec 9>/run/lock/aso-update.lock
if ! flock -n 9; then
  log "ya hay otra actualización en curso; salgo"
  exit 0
fi

if [ "$CHECK_ONLY" -ne 1 ] && [ "$(id -u)" != "0" ]; then
  log "debe ejecutarse como root"
  exit 1
fi

TMP="$(mktemp -d /tmp/aso-update.XXXXXX)"
trap 'rm -rf "$TMP"' EXIT

log "descargando repositorio remoto ($REPO_TARBALL)"
if ! curl -fsSL --connect-timeout 10 --max-time 180 --retry 3 --retry-delay 5 \
  -o "$TMP/repo.tar.gz" "$REPO_TARBALL"; then
  log "ERROR: no se pudo descargar el repositorio; no se cambia nada"
  exit 1
fi
tar -xzf "$TMP/repo.tar.gz" -C "$TMP"
OS_SRC="$(find "$TMP" -maxdepth 4 -type d -path '*/www/os' | head -1)"
if [ -z "$OS_SRC" ] || [ ! -f "$OS_SRC/flake.nix" ] || [ ! -d "$OS_SRC/cutefish-nixos" ] || [ ! -d "$OS_SRC/assets" ]; then
  log "ERROR: el archivo descargado no contiene www/os completo; no se cambia nada"
  exit 1
fi

# Validar antes de tocar /etc/nixos.
for f in flake.nix configuration.nix aso-login.nix aso-apps.nix aso-refind.nix refind.nix aso-installer.nix aso-tools.nix aso-instalador.sh helium.nix; do
  if [ ! -s "$OS_SRC/$f" ]; then
    log "ERROR: falta $f; no se cambia nada"
    exit 1
  fi
  if [ "$f" = "aso-instalador.sh" ]; then
    bash -n "$OS_SRC/$f" || { log "ERROR: $f tiene errores de sintaxis; no se cambia nada"; exit 1; }
  elif ! nix-instantiate --parse "$OS_SRC/$f" >/dev/null 2>&1; then
    log "ERROR: $f no tiene sintaxis Nix válida; no se cambia nada"
    exit 1
  fi
done
for f in aso-roaming.py aso-greeter.py aso-session-end.py; do
  if [ ! -s "$OS_SRC/$f" ] || ! python3 -m py_compile "$OS_SRC/$f"; then
    log "ERROR: $f no compila; no se cambia nada"
    exit 1
  fi
done
rm -rf "$OS_SRC/__pycache__"
bash -n "$OS_SRC/aso-update.sh"

CHANGED=0
for f in "${FILES[@]}"; do
  if [ ! -f "$DEST/$f" ]; then
    CHANGED=1
    log "cambio detectado: $f"
  elif [ "$f" = "configuration.nix" ]; then
    if ! diff -q <(normalize_config "$OS_SRC/$f") <(normalize_config "$DEST/$f") >/dev/null; then
      CHANGED=1
      log "cambio detectado: $f"
    fi
  elif ! cmp -s "$OS_SRC/$f" "$DEST/$f"; then
    CHANGED=1
    log "cambio detectado: $f"
  fi
done
for tree in "${TREES[@]}"; do
  if [ ! -d "$DEST/$tree" ] || ! diff -qr "$OS_SRC/$tree" "$DEST/$tree" >/dev/null 2>&1; then
    CHANGED=1
    log "cambio detectado: $tree/"
  fi
done

if [ "$CHECK_ONLY" -eq 1 ]; then
  if [ "$CHANGED" -eq 1 ]; then
    log "check OK: hay cambios pendientes (no se aplican en --check)"
  else
    log "check OK: configuración idéntica a la remota"
  fi
  exit 0
fi

mkdir -p "$BACKUP_DIR"
chmod 700 "$BACKUP_ROOT" "$BACKUP_DIR"
for f in "${FILES[@]}" flake.lock; do
  if [ -f "$DEST/$f" ]; then
    cp -a "$DEST/$f" "$BACKUP_DIR/$f"
  fi
done
for tree in "${TREES[@]}"; do
  if [ -d "$DEST/$tree" ]; then
    cp -a "$DEST/$tree" "$BACKUP_DIR/$tree"
  fi
done

restore_backup() {
  log "restaurando configuración anterior desde $BACKUP_DIR"
  for f in "${FILES[@]}" flake.lock; do
    if [ -f "$BACKUP_DIR/$f" ]; then
      cp -a "$BACKUP_DIR/$f" "$DEST/$f"
    fi
  done
  for tree in "${TREES[@]}"; do
    if [ -d "$BACKUP_DIR/$tree" ]; then
      rm -rf "$DEST/$tree"
      cp -a "$BACKUP_DIR/$tree" "$DEST/$tree"
    fi
  done
}

restore_and_fail() {
  restore_backup
  exit 1
}

# Mantener solo las 10 últimas copias.
find "$BACKUP_ROOT" -mindepth 1 -maxdepth 1 -type d -name 'asoupdate_*' -printf '%T@ %p\n' \
  | sort -nr | tail -n +11 | cut -d' ' -f2- | xargs -r rm -rf

OLD_LOCK_HASH=""
if [ -f "$DEST/flake.lock" ]; then
  OLD_LOCK_HASH="$(sha256sum "$DEST/flake.lock" | awk '{print $1}')"
fi

for f in "${FILES[@]}"; do
  install -m 0644 "$OS_SRC/$f" "$DEST/$f"
done
if [ "$CURRENT_HOST" != "asolinux" ]; then
  sed -i "s/networking.hostName = \"asolinux\";/networking.hostName = \"$CURRENT_HOST\";/" "$DEST/configuration.nix"
fi
for tree in "${TREES[@]}"; do
  rm -rf "$DEST/$tree"
  cp -a "$OS_SRC/$tree" "$DEST/$tree"
  chmod -R u+rwX,go+rX "$DEST/$tree"
done

log "actualizando inputs del flake (nixpkgs y parches de seguridad)"
if ! nix --extra-experimental-features "nix-command flakes" flake update --flake "$DEST"; then
  log "ERROR: falló la actualización del flake"
  restore_and_fail
fi

NEW_LOCK_HASH=""
if [ -f "$DEST/flake.lock" ]; then
  NEW_LOCK_HASH="$(sha256sum "$DEST/flake.lock" | awk '{print $1}')"
fi

if [ "$CHANGED" -eq 0 ] && [ "$OLD_LOCK_HASH" = "$NEW_LOCK_HASH" ]; then
  log "sin cambios de configuración ni actualizaciones; nada que reconstruir"
  exit 0
fi

log "reconstruyendo el sistema (nixos-rebuild switch)"
if ! nixos-rebuild switch --flake "$DEST#asolinux"; then
  log "ERROR: falló nixos-rebuild switch"
  restore_and_fail
fi

log "manteniendo como máximo 2 generaciones del sistema"
nix-env --delete-generations +2 --profile /nix/var/nix/profiles/system >/dev/null 2>&1 || true
nix-collect-garbage --delete-older-than 7d >/dev/null 2>&1 || true

log "sistema actualizado correctamente (los cambios de kernel se aplican al reiniciar)"
