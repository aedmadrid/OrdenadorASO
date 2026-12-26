#!/usr/bin/env bash
# aso-instalar-local — instala ASOLinux en otro disco usando este disco como
# instalador (sin descargar el repo, con cluster.key, contraseñas y roaming
# cifrado ya precolocados).
#
# Uso (como root, arrancando desde este disco):
#   /etc/aso-instalador/instalar.sh --disco /dev/sdX --nombre mi-equipo [--si] [--comprobar-sectores]
#
# --comprobar-sectores: comprueba la superficie del disco en modo lectura
# (badblocks) y formatea marcando los sectores dañados para que no se usen.
#
set -euo pipefail
export PATH=/run/current-system/sw/bin:/run/wrappers/bin:/nix/var/nix/profiles/default/bin:/usr/bin:/bin:/usr/sbin:/sbin

PAYLOAD="/etc/aso-instalador"
CONFIG_SRC="$PAYLOAD/config"
KEY_SRC="$PAYLOAD/cluster.key"
[ -f "$KEY_SRC" ] || KEY_SRC="/etc/aso-roaming/cluster.key"
HASHES_SRC="$PAYLOAD/password-hashes"
MNT="/mnt"

log() { echo "==> $*"; }
die() { echo "[ERROR] $*" >&2; exit 1; }

DISK=""
HOSTNAME_ARG=""
ASSUME_YES=0
COPY_ROAMING=1
CHECK_SECTORS=0
NO_ARGS=0
[ "$#" -eq 0 ] && NO_ARGS=1
while [ $# -gt 0 ]; do
  case "$1" in
    --disco) DISK="${2:-}"; shift 2 ;;
    --nombre) HOSTNAME_ARG="${2:-}"; shift 2 ;;
    --sin-roaming) COPY_ROAMING=0; shift ;;
    --comprobar-sectores) CHECK_SECTORS=1; shift ;;
    --si) ASSUME_YES=1; shift ;;
    -h|--help) sed -n '1,20p' "$0"; exit 0 ;;
    *) die "opción desconocida: $1" ;;
  esac
done

[ "$(id -u)" = "0" ] || die "debe ejecutarse como root"
[ -d "$CONFIG_SRC" ] && [ -f "$CONFIG_SRC/flake.nix" ] || die "falta la configuración en $CONFIG_SRC"

if [ "$NO_ARGS" -eq 1 ] && [ "$CHECK_SECTORS" -eq 0 ] && [ -t 0 ]; then
  clear 2>/dev/null || true
  echo "================================================================"
  echo "  ASOLinux — Instalador portátil (TUI)"
  echo "================================================================"
  echo ""
  echo "  1) Instalar ASOLinux"
  echo "  2) Verificar disco físico (lectura), aislar sectores malos e instalar"
  echo "  3) Salir"
  echo ""
  printf "Opción [1]: "
  read -r opt || opt=""
  case "${opt:-1}" in
    1) ;;
    2) CHECK_SECTORS=1 ;;
    3|q|Q) echo "Instalación cancelada."; exit 0 ;;
    *) die "opción inválida" ;;
  esac
  echo ""
fi
[ -f "$KEY_SRC" ] || die "falta cluster.key en $KEY_SRC"
command -v nixos-install >/dev/null || die "falta nixos-install"
command -v nixos-generate-config >/dev/null || die "falta nixos-generate-config"
command -v sfdisk >/dev/null || die "falta sfdisk"
command -v mkfs.ext4 >/dev/null || die "falta mkfs.ext4"
command -v mkfs.fat >/dev/null || die "falta mkfs.fat"

if [ -z "$DISK" ]; then
  echo "Discos disponibles:"
  lsblk -d -o NAME,SIZE,MODEL,TRAN | sed 's/^/  /'
  read -r -p "Disco destino (ej. sda, nvme0n1; se BORRA entero): " ans
  [ -n "$ans" ] || die "no se indicó disco"
  case "$ans" in /dev/*) DISK="$ans" ;; *) DISK="/dev/$ans" ;; esac
fi
[ -b "$DISK" ] || die "no existe el disco $DISK"

if [ -z "$HOSTNAME_ARG" ]; then
  read -r -p "Nombre del equipo (hostname, ej. aula-01): " HOSTNAME_ARG
fi
HOSTNAME_ARG="$(echo "$HOSTNAME_ARG" | tr '[:upper:]' '[:lower:]')"
[[ "$HOSTNAME_ARG" =~ ^[a-z0-9][a-z0-9-]{0,31}$ ]] || die "hostname inválido: $HOSTNAME_ARG"

# Evitar instalar sobre el propio disco de arranque.
SRC_ROOT="$(findmnt -no SOURCE / 2>/dev/null || true)"
SRC_DISK=""
if [ -n "$SRC_ROOT" ]; then
  SRC_DISK="$(lsblk -no PKNAME "$SRC_ROOT" 2>/dev/null | head -1 || true)"
fi
TGT_NAME="$(basename "$DISK")"
if [ -n "$SRC_DISK" ] && [ "$SRC_DISK" = "$TGT_NAME" ]; then
  die "el disco destino ($DISK) es el mismo desde el que has arrancado; usa otro disco"
fi

log "Disco destino: $DISK ($TGT_NAME) — hostname: $HOSTNAME_ARG"
lsblk -o NAME,SIZE,TYPE,MODEL "$DISK" || true
if [ "$ASSUME_YES" -ne 1 ]; then
  echo ""
  echo "ATENCIÓN: se van a BORRAR TODOS los datos de $DISK."
  read -r -p "Escribe SI (mayúsculas) para continuar: " confirm
  [ "$confirm" = "SI" ] || die "instalación cancelada"
fi

if mount | grep -q " $MNT "; then
  die "$MNT ya está montado; desmóntalo antes o reinicia"
fi

# Desmontar particiones previas del destino si las hubiera.
for p in "${DISK}"?* "${DISK}p"*; do
  [ -b "$p" ] || continue
  if findmnt -no TARGET "$p" >/dev/null 2>&1; then umount "$p" 2>/dev/null || true; fi
done
swapoff "${DISK}"?* "${DISK}p"* 2>/dev/null || true

TOTAL="$(blockdev --getsz "$DISK")"
ESP_START=2048
ESP_SIZE=1048576
ROOT_START=$((ESP_START + ESP_SIZE))
USABLE_END=$((TOTAL - 34))
REMAIN=$((USABLE_END - ROOT_START))
# Raíz: 35 % del espacio usable, con máximo de 30 GiB; /ASO el resto (mayor).
ROOT_MAX=$((30 * 1024 * 1024 * 1024 / 512))
ROOT_PCT=$((REMAIN * 35 / 100))
ROOT_SIZE=$ROOT_PCT
[ "$ROOT_SIZE" -gt "$ROOT_MAX" ] && ROOT_SIZE=$ROOT_MAX
ROOT_SIZE=$((ROOT_SIZE / 2048 * 2048))
ASO_START=$((ROOT_START + ROOT_SIZE))
ASO_SIZE=$((USABLE_END - ASO_START))
[ "$ROOT_SIZE" -gt 4194304 ] || die "disco demasiado pequeño"
BB=""
if [ "$CHECK_SECTORS" -eq 1 ]; then
  command -v badblocks >/dev/null || die "falta badblocks (e2fsprogs)"
  BB="$(mktemp -d /tmp/aso-badblocks.XXXXXX)"
  log "Verificando el disco físico $DISK en lectura (una pasada, no destructiva; en discos grandes puede tardar)..."
  if command -v smartctl >/dev/null; then
    smartctl -H -A "$DISK" > "$BB/smart.txt" 2>&1 || true
    grep -E "SMART overall-health|Reallocated_Sector_Ct|Current_Pending_Sector|Offline_Uncorrectable|Power_On_Hours" "$BB/smart.txt" 2>/dev/null || true
  fi
  : > "$BB/disk.txt"
  badblocks -b 4096 -sv -o "$BB/disk.txt" "$DISK" || true
  DISK_BAD="$(wc -l < "$BB/disk.txt" 2>/dev/null || echo 0)"
  log "Sectores dañados detectados en el disco: $DISK_BAD"
fi

log "Particionando GPT (ESP 512 MiB, raíz $((ROOT_SIZE * 512 / 1024 / 1024)) MiB, /ASO $((ASO_SIZE * 512 / 1024 / 1024)) MiB)..."

wipefs -a "$DISK" >/dev/null 2>&1 || true
sfdisk --wipe always --wipe-partitions always "$DISK" >/dev/null <<PART
label: gpt
unit: sectors
start=$ESP_START, size=$ESP_SIZE, type=C12A7328-F81F-11D2-BA4B-00A0C93EC93B, name="ESP"
start=$ROOT_START, size=$ROOT_SIZE, type=0FC63DAF-8483-4772-8E79-3D69D8477DE4, name="root"
start=$ASO_START, size=$ASO_SIZE, type=0FC63DAF-8483-4772-8E79-3D69D8477DE4, name="ASO"
PART
blockdev --rereadpt "$DISK" 2>/dev/null || true
udevadm settle 2>/dev/null || sleep 2
if [[ "$DISK" =~ [0-9]$ ]]; then P1="${DISK}p1"; P2="${DISK}p2"; P3="${DISK}p3"; else P1="${DISK}1"; P2="${DISK}2"; P3="${DISK}3"; fi
for i in $(seq 1 20); do [ -b "$P1" ] && [ -b "$P2" ] && [ -b "$P3" ] && break; sleep 0.5; done
[ -b "$P1" ] && [ -b "$P2" ] && [ -b "$P3" ] || die "no aparecieron las particiones $P1/$P2/$P3"

filter_blocks() {
  local src="$1" start_sec="$2" size_sec="$3" out="$4"
  : > "$out"
  [ -f "$src" ] || return 0
  local start_blk=$((start_sec / 8))
  local end_blk=$(((start_sec + size_sec + 7) / 8))
  while IFS= read -r b; do
    [ -n "$b" ] || continue
    if [ "$b" -ge "$start_blk" ] && [ "$b" -lt "$end_blk" ]; then
      echo "$((b - start_blk))" >> "$out"
    fi
  done < "$src"
}

if [ "$CHECK_SECTORS" -eq 1 ]; then
  filter_blocks "$BB/disk.txt" "$ROOT_START" "$ROOT_SIZE" "$BB/root.txt"
  filter_blocks "$BB/disk.txt" "$ASO_START" "$ASO_SIZE" "$BB/aso.txt"
  ROOT_BAD="$(wc -l < "$BB/root.txt" 2>/dev/null || echo 0)"
  ASO_BAD="$(wc -l < "$BB/aso.txt" 2>/dev/null || echo 0)"
  log "Sectores dañados a aislar: raíz=$ROOT_BAD, /ASO=$ASO_BAD"
  log "Formateando la ESP (marcando sectores dañados)..."
  mkfs.fat -F 32 -n ESP -c "$P1" >/dev/null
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
  BB=""
else
  log "Formateando particiones..."
  mkfs.fat -F 32 -n ESP "$P1" >/dev/null
  mkfs.ext4 -F -L root "$P2" >/dev/null
  mkfs.ext4 -F -L ASO "$P3" >/dev/null
fi

log "Montando destino en $MNT..."
mount "$P2" "$MNT"
mkdir -p "$MNT/boot" "$MNT/ASO" "$MNT/etc/nixos"
mount "$P1" "$MNT/boot"
mount "$P3" "$MNT/ASO"

TMP="$(mktemp -d /tmp/aso-install.XXXXXX)"
cleanup() {
  rm -rf "$TMP" 2>/dev/null || true
  [ -n "${BB:-}" ] && rm -rf "$BB" 2>/dev/null || true
  if mountpoint -q "$MNT/boot"; then umount "$MNT/boot" || true; fi
  if mountpoint -q "$MNT/ASO"; then umount "$MNT/ASO" || true; fi
  if mountpoint -q "$MNT"; then umount "$MNT" || true; fi
}
trap cleanup EXIT

log "Copiando configuración ASOLinux..."
cp -a "$CONFIG_SRC"/. "$MNT/etc/nixos/"
rm -f "$MNT/etc/nixos/install-overrides.nix"
# hostname del equipo destino
sed -i -E "s/networking\.hostName = \"[^\"]*\";/networking.hostName = \"$HOSTNAME_ARG\";/" "$MNT/etc/nixos/configuration.nix"
grep -q "networking.hostName = \"$HOSTNAME_ARG\";" "$MNT/etc/nixos/configuration.nix" || die "no se pudo ajustar el hostname"
chmod 0644 "$MNT/etc/nixos/"*.nix "$MNT/etc/nixos/"*.py "$MNT/etc/nixos/"*.sh 2>/dev/null || true

log "Generando hardware-configuration.nix del equipo destino..."
nixos-generate-config --root "$MNT" >/dev/null

log "Colocando cluster.key y configuración de roaming..."
mkdir -p "$MNT/etc/aso-roaming"
chmod 700 "$MNT/etc/aso-roaming"
install -m 600 "$KEY_SRC" "$MNT/etc/aso-roaming/cluster.key"
if [ -f /etc/aso-roaming/config.json ]; then
  install -m 600 /etc/aso-roaming/config.json "$MNT/etc/aso-roaming/config.json"
fi

if [ "$COPY_ROAMING" -eq 1 ] && [ -d /ASO/roaming ]; then
  log "Copiando almacén de roaming cifrado (/ASO/roaming)..."
  mkdir -p "$MNT/ASO/roaming"
  rsync -a /ASO/roaming/ "$MNT/ASO/roaming/"
  chown -R root:root "$MNT/ASO/roaming"
  chmod 700 "$MNT/ASO/roaming"
fi

SRC_SYSTEM="$(readlink -f /nix/var/nix/profiles/system)"
log "Copiando cierre del sistema al destino (delta local, sin red)..."
nix copy --extra-experimental-features nix-command --no-check-sigs --to "local?root=$MNT" "$SRC_SYSTEM" >/dev/null 2>&1 || true

log "Instalando NixOS + Cutefish + ASOLinux (puede tardar unos minutos)..."
export NIX_CONFIG="experimental-features = nix-command flakes"
if ! nixos-install --root "$MNT" --flake "$MNT/etc/nixos#asolinux" --no-root-password; then
  log "Reintentando con el sistema precompilado del disco instalador..."
  nixos-install --root "$MNT" --system "$SRC_SYSTEM" --no-root-password --no-channel-copy
  log "AVISO: se instaló el sistema precompilado; ejecuta 'nixos-rebuild switch --flake /etc/nixos#asolinux' tras el primer arranque para fijar el hostname."
fi

if [ -s "$HASHES_SRC" ]; then
  log "Restaurando contraseñas de emergencia (root y aedm)..."
  cp "$HASHES_SRC" "$MNT/tmp/aso-pw-hashes"
  chmod 600 "$MNT/tmp/aso-pw-hashes"
  nixos-enter --root "$MNT" -c "/nix/var/nix/profiles/system/sw/bin/chpasswd -e < /tmp/aso-pw-hashes"
  rm -f "$MNT/tmp/aso-pw-hashes"
else
  log "AVISO: no hay hashes de contraseña en $HASHES_SRC; define la contraseña tras instalar."
fi

# Guardar copia del instalador también en el sistema destino para poder reutilizarlo.
mkdir -p "$MNT/etc/aso-instalador"
cp -a "$PAYLOAD"/. "$MNT/etc/aso-instalador/"
chown -R root:root "$MNT/etc/aso-instalador"
chmod -R go-rwx "$MNT/etc/aso-instalador"
chmod 755 "$MNT/etc/aso-instalador/instalar.sh"
if [ "$COPY_ROAMING" -eq 1 ] && [ -d /ASO/roaming ]; then
  rsync -a /ASO/roaming/ "$MNT/ASO/roaming/" 2>/dev/null || true
fi

sync
cleanup
trap - EXIT

echo ""
echo "############################################################"
echo "#  ASOLinux instalado correctamente                         #"
echo "############################################################"
echo "  Disco: $DISK"
echo "  PC: $HOSTNAME_ARG"
echo "  Emergencia: root / aedm con la contraseña de este disco"
echo "  Roaming: cluster.key y almacén cifrado precolocados"
echo "  Acceso al escritorio: QR con ASO.app"
echo "Ya puedes retirar el disco instalador y arrancar el equipo."
