#!/usr/bin/env bash
# instalar.sh — instalación sencilla de ASOLinux en un PC amd64 con UEFI.
#
# Se ejecuta desde el ISO mínimo de NixOS (amd64) como root:
#
#   curl -fsSL https://asolinux.aedm.org.es/os/instalar.sh | bash -s -- \
#     --disco /dev/nvme0n1 --nombre aula-01
#
# Opciones:
#   --disco /dev/XXX     disco a formatear (OBLIGATORIO; se borra todo)
#   --nombre NOMBRE      hostname del PC (por defecto asolinux)
#   --clave /ruta/key    copia esta cluster.key a /etc/aso-roaming/cluster.key
#   --comprobar-sectores analiza los sectores en lectura (no destructivo) y
#                        marca los dañados en los sistemas de archivos para no usarlos
#   --si                 no pedir confirmación de borrado
#
# Particiona en GPT: ESP 512 MiB, raíz ext4 35 % (máx. 30 GiB) y /ASO ext4
# con todo el espacio restante (siempre mayor que la raíz).

set -euo pipefail

DISK=""
HOSTNAME_ARG="asolinux"
CLUSTER_KEY_SRC=""
ASSUME_YES=0
CHECK_SECTORS=0
REPO_TARBALL="${ASO_REPO_TARBALL:-https://github.com/aedmadrid/OrdenadorASO/archive/refs/heads/main.tar.gz}"
MNT="/mnt"

log() { echo "==> $*"; }
die() { echo "[ERROR] $*" >&2; exit 1; }

while [ $# -gt 0 ]; do
  case "$1" in
    --disco) DISK="${2:-}"; shift 2 ;;
    --nombre) HOSTNAME_ARG="${2:-}"; shift 2 ;;
    --clave) CLUSTER_KEY_SRC="${2:-}"; shift 2 ;;
    --comprobar-sectores) CHECK_SECTORS=1; shift ;;
    --si) ASSUME_YES=1; shift ;;
    -h|--help) sed -n '1,28p' "$0"; exit 0 ;;
    *) die "opción desconocida: $1 (usa --help)" ;;
  esac
done

[ "$(id -u)" = "0" ] || die "debe ejecutarse como root"
[ -b "$DISK" ] || die "pasa un disco válido con --disco /dev/... (ej. /dev/sda o /dev/nvme0n1)"
[ -d /sys/firmware/efi ] || die "este instalador necesita arrancar el ISO en modo UEFI"
command -v nixos-install >/dev/null || die "no parece el ISO de NixOS (falta nixos-install)"
command -v nixos-generate-config >/dev/null || die "falta nixos-generate-config"
[[ "$HOSTNAME_ARG" =~ ^[a-zA-Z0-9][a-zA-Z0-9-]{0,31}$ ]] || die "hostname inválido: $HOSTNAME_ARG"
if [ -n "$CLUSTER_KEY_SRC" ] && [ ! -f "$CLUSTER_KEY_SRC" ]; then
  die "no existe la clave indicada en --clave: $CLUSTER_KEY_SRC"
fi

if mount | grep -q " $MNT "; then
  die "$MNT ya está montado; desmóntalo antes o reinicia el ISO"
fi

log "Disco seleccionado: $DISK"
lsblk -o NAME,SIZE,TYPE,MODEL "$DISK" || true
if [ "$ASSUME_YES" -ne 1 ]; then
  echo ""
  echo "ATENCIÓN: se van a BORRAR TODOS los datos de $DISK."
  read -r -p "Escribe SI (mayúsculas) para continuar: " CONFIRM
  [ "$CONFIRM" = "SI" ] || die "instalación cancelada"
fi

DISK_BYTES="$(blockdev --getsize64 "$DISK")"
TOTAL_MIB="$((DISK_BYTES / 1024 / 1024))"
ROOT_START_MIB=513
AVAIL_MIB="$((TOTAL_MIB - ROOT_START_MIB))"
[ "$AVAIL_MIB" -ge 8192 ] || die "disco demasiado pequeño para ASOLinux (se necesitan al menos ~9 GiB)"
ROOT_MIB="$((AVAIL_MIB * 35 / 100))"
MAX_ROOT_MIB="$((30 * 1024))"
if [ "$ROOT_MIB" -gt "$MAX_ROOT_MIB" ]; then ROOT_MIB="$MAX_ROOT_MIB"; fi
ROOT_END_MIB="$((ROOT_START_MIB + ROOT_MIB))"
ASO_MIB="$((AVAIL_MIB - ROOT_MIB))"

log "Creando particiones GPT (ESP 512 MiB, raíz ${ROOT_MIB} MiB, /ASO ${ASO_MIB} MiB)..."
wipefs -a "$DISK" || true
parted --script "$DISK" \
  mklabel gpt \
  mkpart ESP fat32 1MiB 513MiB \
  set 1 esp on \
  mkpart root ext4 513MiB "${ROOT_END_MIB}MiB" \
  mkpart ASO ext4 "${ROOT_END_MIB}MiB" 100%
partprobe "$DISK" || true
udevadm settle || sleep 2

if [[ "$DISK" =~ [0-9]$ ]]; then
  P1="${DISK}p1"; P2="${DISK}p2"; P3="${DISK}p3"
else
  P1="${DISK}1"; P2="${DISK}2"; P3="${DISK}3"
fi
[ -b "$P1" ] && [ -b "$P2" ] && [ -b "$P3" ] || die "no se encontraron las particiones $P1/$P2/$P3"

if [ "$CHECK_SECTORS" -eq 1 ]; then
  command -v badblocks >/dev/null || die "falta badblocks (paquete e2fsprogs)"
  BB="$(mktemp -d /tmp/aso-badblocks.XXXXXX)"
  log "Analizando sectores del disco en lectura (una pasada, no destructiva; puede tardar)..."
  if command -v smartctl >/dev/null; then
    smartctl -H -A "$DISK" > "$BB/smart.txt" 2>&1 || true
    grep -E "SMART overall-health|Reallocated_Sector_Ct|Current_Pending_Sector|Offline_Uncorrectable|Power_On_Hours" "$BB/smart.txt" 2>/dev/null || true
  fi
  log "Comprobando la ESP (marcando sectores dañados)..."
  mkfs.fat -F 32 -n ESP -c "$P1" >/dev/null
  log "Comprobando la raíz (badblocks -b 4096 -sv)..."
  badblocks -b 4096 -sv -o "$BB/root.txt" "$P2" || true
  log "Comprobando /ASO (badblocks -b 4096 -sv)..."
  badblocks -b 4096 -sv -o "$BB/aso.txt" "$P3" || true
  ROOT_BAD="$(wc -l < "$BB/root.txt" 2>/dev/null || echo 0)"
  ASO_BAD="$(wc -l < "$BB/aso.txt" 2>/dev/null || echo 0)"
  log "Sectores dañados encontrados: raíz=$ROOT_BAD, /ASO=$ASO_BAD (se aislarán)"
  if [ -s "$BB/root.txt" ]; then
    mkfs.ext4 -F -L root -b 4096 -l "$BB/root.txt" "$P2" >/dev/null
  else
    mkfs.ext4 -F -L root "$P2" >/dev/null
  fi
  if [ -s "$BB/aso.txt" ]; then
    mkfs.ext4 -F -L ASO -b 4096 -l "$BB/aso.txt" "$P3" >/dev/null
  else
    mkfs.ext4 -F -L ASO "$P3" >/dev/null
  fi
  rm -rf "$BB"
else
  log "Formateando particiones..."
  mkfs.fat -F 32 -n ESP "$P1" >/dev/null
  mkfs.ext4 -F -L root "$P2" >/dev/null
  mkfs.ext4 -F -L ASO "$P3" >/dev/null
fi

log "Montando en $MNT..."
mount "$P2" "$MNT"
mkdir -p "$MNT/boot" "$MNT/ASO"
mount "$P1" "$MNT/boot"
mount "$P3" "$MNT/ASO"

TMP="$(mktemp -d /tmp/aso-install.XXXXXX)"
cleanup() {
  rm -rf "$TMP"
  if mountpoint -q "$MNT/boot"; then umount "$MNT/boot" || true; fi
  if mountpoint -q "$MNT/ASO"; then umount "$MNT/ASO" || true; fi
  if mountpoint -q "$MNT"; then umount "$MNT" || true; fi
}
trap cleanup EXIT

log "Descargando ASOLinux desde el repositorio público..."
curl -fsSL --connect-timeout 15 --max-time 180 --retry 3 "$REPO_TARBALL" | tar -xz -C "$TMP"
OS_SRC="$(find "$TMP" -maxdepth 4 -type d -path '*/www/os' | head -1)"
[ -n "$OS_SRC" ] && [ -f "$OS_SRC/flake.nix" ] || die "no se encontró www/os en el archivo descargado"

log "Generando hardware-configuration.nix..."
nixos-generate-config --root "$MNT" >/dev/null
log "Copiando configuración de ASOLinux..."
cp -a "$OS_SRC"/. "$MNT/etc/nixos/"
chmod 0644 "$MNT/etc/nixos/"*.nix "$MNT/etc/nixos/"*.py "$MNT/etc/nixos/"*.sh 2>/dev/null || true

sed -i "s/networking.hostName = \"asolinux\";/networking.hostName = \"$HOSTNAME_ARG\";/" "$MNT/etc/nixos/configuration.nix"
grep -q "networking.hostName = \"$HOSTNAME_ARG\";" "$MNT/etc/nixos/configuration.nix" || die "no se pudo ajustar el hostname"

log "Configurando cluster.key..."
mkdir -p "$MNT/etc/aso-roaming"
chmod 700 "$MNT/etc/aso-roaming"
if [ -n "$CLUSTER_KEY_SRC" ]; then
  cp "$CLUSTER_KEY_SRC" "$MNT/etc/aso-roaming/cluster.key"
else
  head -c 32 /dev/urandom | od -An -tx1 | tr -d ' \n' > "$MNT/etc/aso-roaming/cluster.key"
  echo "" >> "$MNT/etc/aso-roaming/cluster.key"
  echo "Se ha generado una cluster.key nueva. Cópiala al resto de PCs de la sede:"
  echo "  /etc/aso-roaming/cluster.key"
fi
chmod 600 "$MNT/etc/aso-roaming/cluster.key"

# Contraseña de emergencia (root y aedm) — nunca se guarda en el repo.
EMERGENCY_PASSWORD="${ASO_EMERGENCY_PASSWORD:-}"
if [ -z "$EMERGENCY_PASSWORD" ]; then
  while true; do
    read -rs -p "Contraseña de emergencia para root y aedm: " P1 < /dev/tty
    echo ""
    read -rs -p "Repítela: " P2 < /dev/tty
    echo ""
    [ -n "$P1" ] && [ "$P1" = "$P2" ] && break
    echo "No coinciden o está vacía; prueba otra vez."
  done
  EMERGENCY_PASSWORD="$P1"
fi
[ -n "$EMERGENCY_PASSWORD" ] || die "la contraseña de emergencia no puede estar vacía"

log "Instalando NixOS + Cutefish + ASOLinux (puede tardar bastante)..."
export NIX_CONFIG="experimental-features = nix-command flakes"
nixos-install --flake "$MNT/etc/nixos#asolinux" --no-root-password

log "Estableciendo contraseñas de emergencia (root y aedm)..."
printf 'root:%s\naedm:%s\n' "$EMERGENCY_PASSWORD" "$EMERGENCY_PASSWORD" | \
  nixos-enter --root "$MNT" -c "/nix/var/nix/profiles/system/sw/bin/chpasswd"
unset EMERGENCY_PASSWORD

cleanup
trap - EXIT

echo ""
echo "############################################################"
echo "#  ASOLinux instalado correctamente                         #"
echo "############################################################"
echo "  PC: $HOSTNAME_ARG"
echo "  Arranque: UEFI (rEFInd, oculto; 1 min y última opción)"
echo "  Datos de usuarios: /ASO (cifrados en reposo)"
echo "  Acceso al escritorio: QR con ASO.app"
echo "  Emergencia: root / aedm con la contraseña que pusiste"
echo ""
echo "Copia /etc/aso-roaming/cluster.key al resto de PCs para el roaming."
echo "Ya puedes retirar el USB y reiniciar."
