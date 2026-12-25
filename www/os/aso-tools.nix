# ASOLinux — herramientas de mantenimiento accesibles desde rEFInd.
#
# Entradas del menú de rEFInd (generadas en aso-refind.nix):
#   - «Comprobar disco»        (aso.tool=disk-check)
#   - «Reparar disco»          (aso.tool=disk-repair)
#   - «Limpiar paquetes NixOS» (aso.tool=nix-gc)
#
# Las dos primeras se ejecutan en el initrd, antes de montar la raíz, para
# poder pasar e2fsck/badblocks a las particiones ext4 (raíz y /ASO) sin que
# estén montadas: comprobar (solo lectura), reparar el sistema de archivos y
# marcar/desactivar los sectores dañados con e2fsck -c. La de limpieza se
# ejecuta en tty1 antes del greeter y borra generaciones antiguas y paquetes
# no usados con nix-collect-garbage -d.

{ config, lib, pkgs, utils, ... }:

let
  cfg = config.aso.tools;

  # systemd monta la raíz en /sysroot y le pasa su propio fsck a través de
  # systemd-fsck@<dispositivo>.service; hay que ejecutar la herramienta antes
  # o los dos e2fsck se pisan.
  rootFsckUnit = "systemd-fsck@${utils.escapeSystemdPath config.fileSystems."/".device}.service";

  # rEFInd guarda la última opción usada (PreviousBoot) en la ESP; si el
  # usuario arranca una herramienta, hay que borrarla antes de reiniciar para
  # que el siguiente arranque vuelva a ASOLinux y no repita la herramienta.
  bootDevice = if config.fileSystems ? "/boot" then config.fileSystems."/boot".device else "";

  # Particiones ext4 que se pueden comprobar sin montar (raíz y /ASO).
  ext4Specs = lib.mapAttrsToList (
    mount: fs: "${mount}|${fs.device}"
  ) (lib.filterAttrs (_: fs: fs.fsType == "ext4") config.fileSystems);

  deviceSpecs = lib.concatMapStrings (spec: "  ${lib.escapeShellArg spec}\n") ext4Specs;

  diskScript = mode: ''
    set -u
    export PATH=/bin:/sbin
    export HOME=/root
    export TERM=linux
    MODE="${mode}"

    # Dejar terminar udev y los reinicios de vconsole (que escriben en la
    # misma consola) antes de limpiar la pantalla.
    sleep 1
    udevadm settle --timeout=5 2>/dev/null || true
    sleep 1

    printf '\033[2J\033[H'
    echo "================================================================"
    if [ "$MODE" = "check" ]; then
      echo "  ASOLinux - Comprobar disco (solo lectura)"
    else
      echo "  ASOLinux - Reparar disco y desactivar sectores danados"
    fi
    echo "================================================================"
    echo "  No apagues ni reinicies el ordenador durante la comprobacion."
    if [ "$MODE" = "check" ]; then
      echo "  Se leen los datos sin modificarlos; puede tardar bastante."
    else
      echo "  Se reparara el sistema de archivos y se probaran los sectores sin"
      echo "  destruir datos; los defectuosos se aislaran y el sistema se"
      echo "  reconstruira en los sectores buenos."
    fi
    echo ""

    wait_dev() {
      local d="$1" n=0
      while [ ! -b "$d" ] && [ "$n" -lt 60 ]; do
        sleep 0.5
        n=$((n + 1))
      done
      [ -b "$d" ]
    }

    devices=(
    ${deviceSpecs})

    clear_previous_boot() {
      local spec="${bootDevice}"
      [ -n "$spec" ] || return 0
      case "$spec" in
        UUID=*) spec="/dev/disk/by-uuid/''${spec#UUID=}" ;;
        LABEL=*) spec="/dev/disk/by-label/''${spec#LABEL=}" ;;
        PARTUUID=*) spec="/dev/disk/by-partuuid/''${spec#PARTUUID=}" ;;
      esac
      if ! wait_dev "$spec"; then
        echo "[AVISO] No se encuentra la particion de arranque ($spec);"
        echo "        elige ASOLinux en el menu de rEFInd al reiniciar."
        return 0
      fi
      mkdir -p /esp
      if mount -t vfat -o rw "$spec" /esp 2>/dev/null; then
        rm -f /esp/EFI/refind/vars/PreviousBoot \
              /esp/EFI/BOOT/vars/PreviousBoot \
              /esp/refind-vars/PreviousBoot 2>/dev/null || true
        umount /esp 2>/dev/null || true
      else
        echo "[AVISO] No se pudo montar la ESP para limpiar PreviousBoot;"
        echo "        elige ASOLinux en el menu de rEFInd al reiniciar."
      fi
    }

    any=0
    for spec in "''${devices[@]}"; do
      mount="''${spec%%|*}"
      dev="''${spec#*|}"
      case "$dev" in
        UUID=*) dev="/dev/disk/by-uuid/''${dev#UUID=}" ;;
        LABEL=*) dev="/dev/disk/by-label/''${dev#LABEL=}" ;;
        PARTUUID=*) dev="/dev/disk/by-partuuid/''${dev#PARTUUID=}" ;;
      esac
      if ! wait_dev "$dev"; then
        echo "[AVISO] No se encuentra el dispositivo $dev ($mount); se omite."
        continue
      fi
      real="$(readlink -f "$dev" 2>/dev/null || echo "$dev")"
      any=1
      echo "----------------------------------------------------------------"
      echo "Particion $mount -> $real"
      echo "----------------------------------------------------------------"
      if [ "$MODE" = "check" ]; then
        echo "==> e2fsck en modo solo lectura..."
        e2fs_out="$(${pkgs.e2fsprogs}/bin/e2fsck -fn "$real" 2>&1)"
        rc=$?
        printf '%s\n' "$e2fs_out"
        if [ "$rc" -eq 0 ] && [[ "$e2fs_out" != *"Fix? no"* ]]; then
          echo "[OK] El sistema de archivos no tiene errores."
        elif [ "$rc" -lt 8 ] || [[ "$e2fs_out" == *"Fix? no"* ]]; then
          echo "[AVISO] e2fsck encontro errores o diferencias (codigo $rc). Usa «Reparar disco»."
        else
          echo "[ERROR] e2fsck devolvio el codigo $rc."
        fi
        echo "==> Buscando sectores danados (solo lectura, puede tardar)..."
        ${pkgs.e2fsprogs}/bin/badblocks -sv "$real"
        brc=$?
        if [ "$brc" -eq 0 ]; then
          echo "[OK] No se detectaron sectores danados en esta particion."
        else
          echo "[AVISO] badblocks encontro sectores danados (codigo $brc). Usa «Reparar disco»."
        fi
        disk="$(${pkgs.util-linux}/bin/lsblk -ndo PKNAME "$real" 2>/dev/null | head -n 1 || true)"
        if [ -z "$disk" ]; then
          disk="''${real##*/}"
        fi
        if [ -n "$disk" ] && [ -b "/dev/$disk" ]; then
          echo "==> Estado SMART del disco /dev/$disk:"
          smart="$(${pkgs.smartmontools}/sbin/smartctl -H -A "/dev/$disk" 2>/dev/null || true)"
          smart_lines="$(printf '%s\n' "$smart" | while IFS= read -r line; do
            case "$line" in
              *"SMART overall-health"*|*"Reallocated_Sector_Ct"*|*"Current_Pending_Sector"*|*"Offline_Uncorrectable"*|*"Command_Timeout"*|*"Power_On_Hours"*|*"ID#"*|*"=== Start"*)
                echo "$line" ;;
            esac
          done)"
          if [ -z "$smart_lines" ]; then
            echo "    (SMART no disponible en este disco)"
          else
            printf '%s\n' "$smart_lines" | while IFS= read -r line; do
              echo "    $line"
            done
          fi
        fi
      else
        echo "==> e2fsck -fy -c -c (reparar, probar sectores sin destruir datos y aislar los danados)..."
        echo "    Puede tardar bastante; no lo interrumpas."
        ${pkgs.e2fsprogs}/bin/e2fsck -fy -c -c "$real"
        rc=$?
        if [ "$rc" -ne 0 ] && [ "$rc" -lt 8 ]; then
          echo "==> Segunda pasada e2fsck -fy para terminar de reconstruir el sistema..."
          ${pkgs.e2fsprogs}/bin/e2fsck -fy "$real"
          rc2=$?
          if [ "$rc2" -gt "$rc" ]; then rc=$rc2; fi
        fi
        if [ "$rc" -eq 0 ]; then
          echo "[OK] El sistema de archivos no tenia errores."
        elif [ "$rc" -le 3 ]; then
          echo "[OK] Sectores malos aislados y sistema reparado en los sectores buenos (codigo $rc)."
        else
          echo "[ERROR] Quedan errores sin corregir o fallo la operacion (codigo $rc)."
        fi
      fi
    done

    echo ""
    echo "================================================================"
    if [ "$any" -eq 0 ]; then
      echo "  No se pudo acceder a ninguna particion ext4."
    elif [ "$MODE" = "check" ]; then
      echo "  Comprobacion terminada."
    else
      echo "  Reparacion terminada."
    fi
    echo "  Pulsa Enter para reiniciar el ordenador..."
    echo "================================================================"
    read -r _ || true
    clear_previous_boot
    sync
    if ! systemctl reboot --force 2>/dev/null; then
      echo "Reiniciando..."
      sleep 1
      echo b > /proc/sysrq-trigger 2>/dev/null || true
    fi
  '';

  nixGcTui = pkgs.writeShellScript "aso-nix-gc-tui" ''
    #!${pkgs.bash}/bin/bash
    set -u
    export PATH=${config.nix.package}/bin:/run/current-system/sw/bin:/run/wrappers/bin:/nix/var/nix/profiles/default/bin
    export HOME=/root USER=root LOGNAME=root
    export LANG=es_ES.UTF-8 LANGUAGE=es_ES:es
    export TERM=linux

    clear_previous_boot() {
      rm -f /boot/EFI/refind/vars/PreviousBoot \
            /boot/EFI/BOOT/vars/PreviousBoot \
            /boot/refind-vars/PreviousBoot 2>/dev/null || true
    }

    printf '\033[2J\033[H'
    echo "================================================================"
    echo "  ASOLinux — Limpiar paquetes de NixOS"
    echo "================================================================"
    before="$(du -sh /nix/store 2>/dev/null | cut -f1 || true)"
    echo "  Espacio ocupado ahora en /nix/store: ''${before:-?}"
    echo ""
    echo "  Se borraran las generaciones antiguas del sistema y los paquetes"
    echo "  que ya no use. La generacion actual se conserva y el ordenador"
    echo "  seguira arrancando con normalidad."
    echo ""
    printf "  ¿Continuar? [s/N] "
    read -r resp || resp=""
    case "$resp" in
      s|S|si|sí|Si|Sí|y|Y) ;;
      *)
        echo ""
        echo "  Cancelado. No se ha borrado nada."
        echo ""
        echo "  Pulsa Enter para reiniciar el ordenador..."
        read -r _ || true
        clear_previous_boot
        systemctl reboot || true
        exit 0
        ;;
    esac

    echo ""
    echo "==> Borrando generaciones antiguas y recolectando basura..."
    ${config.nix.package}/bin/nix-collect-garbage -d
    rc=$?
    if [ "$rc" -eq 0 ]; then
      echo "[OK] Limpieza completada."
    else
      echo "[AVISO] nix-collect-garbage termino con codigo $rc."
    fi

    echo "==> Actualizando las entradas de arranque..."
    if [ -x /run/current-system/bin/switch-to-configuration ]; then
      /run/current-system/bin/switch-to-configuration boot || true
    fi

    after="$(du -sh /nix/store 2>/dev/null | cut -f1 || true)"
    echo ""
    echo "  Espacio en /nix/store antes: ''${before:-?}  |  ahora: ''${after:-?}"
    echo ""
    echo "  Pulsa Enter para reiniciar el ordenador..."
    read -r _ || true
    clear_previous_boot
    systemctl reboot || true
  '';
in
{
  options.aso.tools.enable = lib.mkOption {
    type = lib.types.bool;
    default = true;
    description = ''
      Instala las herramientas de mantenimiento que arranca rEFInd
      (comprobar/reparar disco y limpiar paquetes de NixOS).
    '';
  };

  config = lib.mkIf cfg.enable {
    # Necesario para montar la ESP desde el initrd y limpiar PreviousBoot.
    boot.initrd.supportedFilesystems = [ "vfat" ];

    # Binarios extra en el initrd para las herramientas de disco.
    boot.initrd.systemd.extraBin = {
      e2fsck = "${pkgs.e2fsprogs}/bin/e2fsck";
      badblocks = "${pkgs.e2fsprogs}/bin/badblocks";
      smartctl = "${pkgs.smartmontools}/sbin/smartctl";
      lsblk = "${pkgs.util-linux}/bin/lsblk";
    };
    boot.initrd.systemd.storePaths = [
      pkgs.e2fsprogs
      pkgs.smartmontools
      pkgs.util-linux
    ];

    boot.initrd.systemd.services = lib.listToAttrs (map (mode: {
      name = "aso-disk-${mode}";
      value = {
        description = if mode == "check"
          then "ASOLinux - comprobar disco (solo lectura)"
          else "ASOLinux - reparar disco y desactivar sectores danados";
        wantedBy = [ "initrd-root-fs.target" ];
        # Ejecutar antes de que systemd haga su fsck automático de la raíz
        # (systemd-fsck-root.service) y antes de montar /sysroot: si no, los
        # dos e2fsck se pisan y el de systemd escribe mensajes en la pantalla.
        before = [
          rootFsckUnit
          "systemd-fsck-root.service"
          "sysroot.mount"
          "initrd-root-fs.target"
          "initrd-switch-root.target"
        ];
        after = [
          "systemd-vconsole-setup.service"
          "systemd-udevd.service"
          "systemd-udev-trigger.service"
        ];
        unitConfig = {
          DefaultDependencies = false;
          ConditionKernelCommandLine = "aso.tool=disk-${mode}";
        };
        path = [
          pkgs.e2fsprogs
          pkgs.smartmontools
          pkgs.util-linux
          pkgs.coreutils
          pkgs.systemd
          pkgs.bash
        ];
        script = diskScript mode;
        serviceConfig = {
          Type = "oneshot";
          StandardInput = "tty";
          StandardOutput = "tty";
          StandardError = "tty";
          TTYPath = "/dev/tty1";
          TTYReset = true;
          TTYVHangup = true;
          TTYVTDisallocate = true;
          TimeoutStartSec = "infinity";
          TimeoutStopSec = "infinity";
          Environment = [ "TERM=linux" ];
        };
      };
    }) [ "check" "repair" ]);

    systemd.services.aso-nix-gc = {
      description = "ASOLinux — limpiar paquetes de NixOS";
      unitConfig = {
        ConditionKernelCommandLine = "aso.tool=nix-gc";
        ConditionPathExists = "/nix/var/nix/profiles/system";
      };
      wantedBy = [ "multi-user.target" ];
      wants = [ "local-fs.target" ];
      after = [ "local-fs.target" "systemd-udevd.service" ];
      # Solo ordenar antes (sin Conflicts=): con Conflicts= estático,
      # systemd descarta greetd en el arranque normal aunque la condición
      # de esta unidad no se cumpla.
      before = [ "greetd.service" "display-manager.service" "getty@tty1.service" ];
      serviceConfig = {
        Type = "oneshot";
        ExecStart = "${nixGcTui}";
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
  };
}
