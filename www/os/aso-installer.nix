# ASOLinux — instalador portátil en TUI.
#
# La entrada «Instalar ASOLinux» de rEFInd arranca el kernel con el parámetro
# `aso.installer=1`. Este módulo instala un servicio de systemd que, solo en
# ese arranque y si el disco tiene /etc/aso-instalador, toma la tty1 y ejecuta
# el instalador portátil con los valores secretos ya precolocados en el disco
# (cluster.key, contraseñas root/aedm y roaming cifrado de /ASO).

{ config, lib, pkgs, ... }:

let
  installerTui = pkgs.writeShellScript "aso-installer-tui" ''
    #!${pkgs.bash}/bin/bash
    set -u
    export PATH=/run/current-system/sw/bin:/run/wrappers/bin:/nix/var/nix/profiles/default/bin
    export HOME=/root USER=root LOGNAME=root
    export LANG=es_ES.UTF-8 LANGUAGE=es_ES:es
    export TERM=linux

    printf '\033[2J\033[H'
    echo "================================================================"
    echo "  ASOLinux — Instalador portátil (TUI)"
    echo "================================================================"
    echo "  Valores secretos de este disco:"
    if [ -f /etc/aso-instalador/cluster.key ]; then
      echo "   · cluster.key de la sede: sí"
    else
      echo "   · cluster.key de la sede: NO"
    fi
    if [ -s /etc/aso-instalador/password-hashes ]; then
      echo "   · contraseñas root/aedm: sí"
    else
      echo "   · contraseñas root/aedm: NO"
    fi
    if [ -d /ASO/roaming ]; then
      echo "   · roaming cifrado (/ASO/roaming): sí"
    else
      echo "   · roaming cifrado (/ASO/roaming): no"
    fi
    echo "================================================================"
    echo ""

    AUTO=0
    CHECK_ARGS=()
    for arg in $(cat /proc/cmdline); do
      case "$arg" in
        aso.installer.auto=1) AUTO=1 ;;
        aso.installer.check=1) CHECK_ARGS=(--comprobar-sectores) ;;
      esac
    done
    if [ "$AUTO" -eq 1 ]; then
      echo "  MODO AUTOMÁTICO: se instalará en /dev/sda"
      echo "  ATENCIÓN: se BORRA TODO /dev/sda sin pedir confirmación."
      echo ""
      if [ ! -b /dev/sda ]; then
        echo "ERROR: no existe /dev/sda en este equipo."
        echo "Pulsa Enter para apagar el ordenador..."
        read -r _ || true
        systemctl poweroff || true
        exit 1
      fi
      lsblk -d -o NAME,SIZE,MODEL /dev/sda 2>/dev/null | sed 's/^/  /'
      echo ""
      NAME=""
      while true; do
        read -r -p "Nombre del equipo (hostname, ej. aula-01): " NAME || NAME=""
        NAME="$(printf '%s' "$NAME" | tr '[:upper:]' '[:lower:]' | tr -d '[:space:]')"
        if [[ "$NAME" =~ ^[a-z0-9][a-z0-9-]{0,31}$ ]]; then break; fi
        echo "Nombre inválido: usa minúsculas, números y guiones (máx. 32)."
      done
      echo ""
      echo "Iniciando instalación automática en /dev/sda como '$NAME'..."
      /etc/aso-instalador/instalar.sh --disco /dev/sda --nombre "$NAME" --si "''${CHECK_ARGS[@]}"
      rc=$?
      echo ""
      if [ "$rc" -eq 0 ]; then
        echo "Instalación automática completada en /dev/sda ($NAME)."
        echo "Ya puedes retirar el disco instalador y reiniciar el equipo."
      else
        echo "El instalador automático terminó con error (código $rc)."
      fi
      echo "Pulsa Enter para apagar el ordenador..."
      read -r _ || true
      systemctl poweroff || true
      exit "$rc"
    fi

    /etc/aso-instalador/instalar.sh "''${CHECK_ARGS[@]}"
    rc=$?
    echo ""
    if [ "$rc" -eq 0 ]; then
      echo "Instalación completada. Ya puedes retirar el disco instalador."
    else
      echo "El instalador terminó con error (código $rc)."
    fi
    echo "Pulsa Enter para apagar el ordenador..."
    read -r _ || true
    systemctl poweroff || true
  '';
in
{
  systemd.services.aso-installer-tui = {
    description = "ASOLinux — instalador portátil (TUI)";
    unitConfig = {
      ConditionKernelCommandLine = "aso.installer=1";
      ConditionPathExists = "/etc/aso-instalador/instalar.sh";
    };

    # Solo en el arranque del disco instalador; en un arranque normal la
    # condición no se cumple y el sistema arranca con normalidad.
    wantedBy = [ "multi-user.target" ];
    wants = [ "local-fs.target" ];
    after = [ "local-fs.target" "systemd-udevd.service" ];
    # Solo ordenar antes (sin Conflicts=): con Conflicts= estático,
    # systemd descarta greetd en el arranque normal aunque la condición
    # de esta unidad no se cumpla.
    before = [ "greetd.service" "display-manager.service" "getty@tty1.service" ];

    serviceConfig = {
      Type = "oneshot";
      ExecStart = "${installerTui}";
      TTYPath = "/dev/tty1";
      StandardInput = "tty";
      StandardOutput = "tty";
      StandardError = "tty";
      TTYReset = true;
      TTYVHangup = true;
      TTYVTDisallocate = true;
      TimeoutStartSec = "infinity";
      TimeoutStopSec = "infinity";
      Environment = [ "TERM=linux" "LANG=es_ES.UTF-8" "LANGUAGE=es_ES:es" ];
    };
  };
}
