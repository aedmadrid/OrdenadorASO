#!/run/current-system/sw/bin/bash
# actualizar.sh — actualización manual de ASOLinux (config + cutefish-nixos).

skip_checks=false
if [[ "$1" == "--fuerza" ]]; then
    skip_checks=true
fi
clear

echo "##########################################"
echo "#      Actualizar/Instalar ASOLinux      #"
echo "##########################################"
echo ""
if ! $skip_checks; then
echo "Vamos a verificar tu sistema..."
echo "__________________________________________"

if [ ! -d "/ASO" ]; then
    echo "[ERROR] El directorio /ASO no existe."
    echo "Sigue las instrucciones en https://asolinux.aedm.org.es/install para continuar."
    exit 1
else
    echo "[OK] El directorio /ASO existe"
fi

if [ ! -f "/etc/nixos/configuration.nix" ]; then
    echo "[ERROR] Este sistema no tiene un archivo de configuración de nixOS."
    echo "Sigue las instrucciones en https://asolinux.aedm.org.es/install para continuar."
    exit 1
else
    echo "[OK] Este sistema base es nixOS"
fi

if [[ ! "$(nixos-version)" =~ ^2[5-9]\.(05|11) ]]; then
    echo "[ERROR] Este sistema no tiene una versión compatible de nixOS."
    echo "Sigue las instrucciones en https://asolinux.aedm.org.es/install para continuar."
    exit 1
else
    echo "[OK] Este sistema tiene una versión compatible de nixOS"
fi

if [ "$(id -u)" != "0" ]; then
    echo "[ERROR] Este script debe ser ejecutado como root."
    echo "Sigue las instrucciones en https://asolinux.aedm.org.es/install para continuar."
    exit 1
else
    echo "[OK] Se tiene permiso de root"
fi
fi

echo "Todo está listo para actualizar/instalar ASOLinux"
echo "Presiona Enter para continuar..."
read -p ""
clear

echo "##########################################"
echo "#      Actualizar/Instalar ASOLinux      #"
echo "##########################################"
echo ""
echo "Borrando archivos temporales..."
rm -rf /tmp/aso-manual.* 2>/dev/null || true
echo "[OK] Archivos temporales borrados"
echo ""

DEST="/etc/nixos"
REPO_TARBALL="${ASO_REPO_TARBALL:-https://github.com/aedmadrid/OrdenadorASO/archive/refs/heads/main.tar.gz}"
BACKUP_DIR="/etc/nixos/backups/manual_$(date +%Y%m%d_%H%M%S)"
TMP="$(mktemp -d /tmp/aso-manual.XXXXXX)"
trap 'rm -rf "$TMP"' EXIT

mkdir -p "$BACKUP_DIR"
chmod 700 "$BACKUP_DIR" 2>/dev/null || true
for f in flake.nix flake.lock configuration.nix aso-login.nix aso-apps.nix aso-refind.nix refind.nix aso-installer.nix aso-tools.nix aso-instalador.sh aso-update.sh aso-roaming.py aso-greeter.py aso-session-end.py helium.nix; do
    [ -f "$DEST/$f" ] && cp -a "$DEST/$f" "$BACKUP_DIR/$f"
done
for d in cutefish-nixos assets; do
    [ -d "$DEST/$d" ] && cp -a "$DEST/$d" "$BACKUP_DIR/$d"
done
echo "[OK] Copia de seguridad en $BACKUP_DIR"

restore_backup() {
    echo "Restaurando configuración anterior..."
    cp -a "$BACKUP_DIR"/. "$DEST"/ 2>/dev/null || true
}

echo "Descargando ASOLinux del repositorio público..."
if ! curl -fsSL --connect-timeout 10 --max-time 180 --retry 3 --retry-delay 5 -o "$TMP/repo.tar.gz" "$REPO_TARBALL"; then
    echo "[ERROR] Fallo al descargar el repositorio. Abortando."
    exit 1
fi
tar -xzf "$TMP/repo.tar.gz" -C "$TMP"
OS_SRC="$(find "$TMP" -maxdepth 4 -type d -path '*/www/os' | head -1)"
if [ -z "$OS_SRC" ] || [ ! -f "$OS_SRC/flake.nix" ] || [ ! -d "$OS_SRC/cutefish-nixos" ] || [ ! -d "$OS_SRC/assets" ]; then
    echo "[ERROR] El archivo descargado no contiene www/os completo. Abortando."
    exit 1
fi

for nixfile in flake.nix configuration.nix aso-login.nix aso-apps.nix aso-refind.nix refind.nix aso-installer.nix aso-tools.nix helium.nix; do
    if ! nix-instantiate --parse "$OS_SRC/$nixfile" > /dev/null 2>&1; then
        echo "[ERROR] $nixfile tiene errores de sintaxis. Abortando."
        exit 1
    fi
done
bash -n "$OS_SRC/aso-instalador.sh" || { echo "[ERROR] aso-instalador.sh tiene errores de sintaxis. Abortando."; exit 1; }
for pyfile in aso-roaming.py aso-greeter.py aso-session-end.py; do
    if ! python3 -m py_compile "$OS_SRC/$pyfile"; then
        echo "[ERROR] $pyfile no compila. Abortando."
        exit 1
    fi
done
rm -rf "$OS_SRC/__pycache__"
bash -n "$OS_SRC/actualizar.sh"
bash -n "$OS_SRC/aso-update.sh"
bash -n "$OS_SRC/instalar.sh"
echo "[OK] Configuración descargada y validada"

cp -a "$OS_SRC"/. "$DEST"/
echo "Reconstruyendo sistema con las nuevas actualizaciones..."

if nixos-rebuild switch --flake "$DEST#asolinux" --upgrade; then
    echo "[OK] Sistema reconstruido y actualizado exitosamente."
else
    echo "[ERROR] Fallo en la reconstrucción del sistema. Restaurando configuración."
    restore_backup
    nixos-rebuild switch --flake "$DEST#asolinux" || true
    exit 1
fi

clear
echo "##########################################"
echo "#      Actualizar/Instalar ASOLinux      #"
echo "##########################################"
echo ""
echo "Se ha actualizado el sistema."
echo ""
echo "Puedes reiniciar el sistema presionando cualquier tecla."
echo "Si no deseas reiniciar, presiona CTRL + C."
echo "--------------------------------------------"

read -n 1 -s -r -p ""
echo "Reiniciando el sistema..."
reboot
