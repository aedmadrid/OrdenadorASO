# ASOLinux — rEFInd como gestor de arranque por defecto.
#
# systemd-boot sigue siendo el que copia kernel/initrd y las entradas de las
# dos últimas generaciones a la ESP (boot.loader.systemd-boot). Encima,
# instalamos rEFInd y le generamos las entradas de arranque directas, de modo
# que el firmware arranca rEFInd (primero en BootOrder y también como
# EFI/BOOT/BOOTX64.EFI por si se pierde la NVRAM).
#
# El comportamiento pedido:
#   - bootloader oculto (pantalla en blanco hasta pulsar tecla; luego menú con etiquetas)
#   - espera 2 s y arranca la última opción usada (default_selection "+,ASOLinux")
#   - /boot/EFI/refind/refind.conf es editable y las actualizaciones NO lo
#     sobrescriben; solo se regenera aso-menuentries.conf con las generaciones.

{ config, lib, pkgs, ... }:

let
  cfg = config.aso.refind;

  refind = pkgs.callPackage ./refind.nix { };

  refindConfig = pkgs.writeText "aso-refind.conf" ''
    # ASOLinux — configuración de rEFInd.
    #
    # Este archivo es editable: las actualizaciones del sistema NO lo
    # sobrescriben. Está en /boot/EFI/refind/refind.conf (ESP).
    # Las entradas de las generaciones se regeneran aparte en
    # aso-menuentries.conf (incluido al final de este archivo).

    # Espera 2 segundos antes de arrancar automáticamente la opción por defecto.
    timeout 2

    # Menú limpio (sin banner ni adornos) pero visible con la cuenta atrás de
    # 2 s: cualquier tecla cancela el arranque automático y deja elegir otra
    # entrada (generaciones, «Instalar ASOLinux» o herramientas).
    hideui banner,arrows,hints,editor,badges
    screensaver 0

    # Modo texto del firmware: evita los cambios de modo gráfico (GOP) que
    # provocan en algunas pantallas HDMI un bucle de conexión/desconexión.
    # El menú sigue siendo navegable con flechas y Enter, con todas las
    # entradas (generaciones, instalar y herramientas).
    textonly

    # Guardar el estado de rEFInd (última opción, etiquetas ocultas) en la ESP.
    use_nvram false

    # Solo las entradas manuales generadas por ASOLinux (nada de escanear
    # otros cargadores de la ESP y duplicar opciones).
    scanfor manual

    # Arranca la última opción usada; si no hay historial, la primera entrada
    # ASOLinux, que es la generación más reciente.
    default_selection "+,ASOLinux"

    # Entradas de las generaciones NixOS (archivo generado automáticamente).
    include aso-menuentries.conf
  '';

  genMenuEntries = pkgs.writeText "aso-refind-menuentries.py" ''
    import pathlib
    import sys

    esp = pathlib.Path(sys.argv[1])
    out_path = pathlib.Path(sys.argv[2])
    limit = int(sys.argv[3]) if len(sys.argv) > 3 else 2

    installer = len(sys.argv) > 4 and sys.argv[4] == "1"
    tools = len(sys.argv) > 5 and sys.argv[5] == "1"
    entries = []
    entries_dir = esp / "loader" / "entries"
    if entries_dir.is_dir():
        for path in entries_dir.glob("*.conf"):
            fields = {}
            initrds = []
            options = []
            try:
                lines = path.read_text(errors="replace").splitlines()
            except OSError:
                continue
            for raw in lines:
                line = raw.strip()
                if not line or line.startswith("#") or " " not in line:
                    continue
                key, value = line.split(None, 1)
                value = value.strip()
                if key == "initrd":
                    initrds.append(value)
                elif key == "options":
                    options.append(value)
                elif key not in fields:
                    fields[key] = value
            if not fields.get("linux"):
                continue
            try:
                version = int(fields.get("version", "0"))
            except ValueError:
                version = 0
            entries.append((version, fields.get("title", path.stem), fields, initrds, " ".join(options)))

    entries.sort(key=lambda item: (-item[0], item[1]))
    installer_source = entries[0] if entries else None
    if limit > 0:
        entries = entries[:limit]

    def quoted(text):
        return text.replace("\\", "\\\\").replace('"', '\\"')

    def efi_path(path):
        return path.replace("\\", "/")

    lines = [
        "# Generado automáticamente por ASOLinux (aso-refind.nix).",
        "# No editar a mano: se regenera en cada actualización del sistema.",
    ]
    for version, title, fields, initrds, options in entries:
        # rEFInd usa una fuente integrada sin acentos: título ASCII.
        label = "ASOLinux - Generacion " + str(version) if version else "ASOLinux - " + title
        lines.append('menuentry "' + quoted(label) + '" {')
        lines.append("    icon /EFI/refind/icons/os_linux.png")
        lines.append("    loader " + efi_path(fields["linux"]))
        for initrd in initrds:
            lines.append("    initrd " + efi_path(initrd))
        if options:
            lines.append('    options "' + quoted(options) + '"')
        lines.append("}")
    if installer and installer_source is not None:
        _version, _title, fields, initrds, options = installer_source

        def installer_entry(label, extra):
            lines.append('menuentry "' + label + '" {')
            lines.append("    icon /EFI/refind/icons/func_install.png")
            lines.append("    loader " + efi_path(fields["linux"]))
            for initrd in initrds:
                lines.append("    initrd " + efi_path(initrd))
            opts = (options + " " + extra).strip()
            lines.append('    options "' + quoted(opts) + '"')
            lines.append("}")

        installer_entry("Instalar ASOLinux", "aso.installer=1")
        installer_entry("Instalar ASOLinux (auto en sda)",
                        "aso.installer=1 aso.installer.auto=1")
        installer_entry("Instalar ASOLinux (analizar sectores)",
                        "aso.installer=1 aso.installer.check=1")
    if tools and installer_source is not None:
        _version, _title, fields, initrds, options = installer_source

        def tool_entry(label, icon, extra):
            lines.append('menuentry "' + label + '" {')
            lines.append("    icon " + icon)
            lines.append("    loader " + efi_path(fields["linux"]))
            for initrd in initrds:
                lines.append("    initrd " + efi_path(initrd))
            opts = (options + " " + extra).strip()
            lines.append('    options "' + quoted(opts) + '"')
            lines.append("}")

        tool_entry("Comprobar disco", "/EFI/refind/icons/func_reset.png", "aso.tool=disk-check")
        tool_entry("Reparar disco (sectores)", "/EFI/refind/icons/tool_rescue.png", "aso.tool=disk-repair")
        tool_entry("Limpiar paquetes NixOS", "/EFI/refind/icons/func_install.png", "aso.tool=nix-gc")
    lines.append("")

    out_path.write_text("\n".join(lines))

    if not entries:
        print("aso-refind: aviso: no hay entradas de arranque en " + str(entries_dir), file=sys.stderr)
  '';

  installRefind = pkgs.writeShellScript "install-aso-refind" ''
    set -euo pipefail

    export PATH=${lib.makeBinPath [
      pkgs.coreutils
      pkgs.util-linux
      pkgs.efibootmgr
      pkgs.python3
      pkgs.gnugrep
      pkgs.gnused
      pkgs.gawk
      pkgs.findutils
    ]}:$PATH

    ESP=${lib.escapeShellArg config.boot.loader.efi.efiSysMountPoint}
    REFIND_DIR="$ESP/EFI/refind"
    BOOT_DIR="$ESP/EFI/BOOT"

    mkdir -p "$REFIND_DIR" "$BOOT_DIR"

    # Binario oficial y soporte de rEFInd. Sin preservar permisos del store
    # (0555) para que la próxima actualización pueda reemplazarlos.
    cp -f ${refind}/refind_x64.efi "$REFIND_DIR/refind_x64.efi"
    rm -rf "$REFIND_DIR/icons" "$REFIND_DIR/drivers_x64"
    cp -r ${refind}/icons "$REFIND_DIR/icons"
    cp -r ${refind}/drivers_x64 "$REFIND_DIR/drivers_x64"
    chmod -R u+rwX,go+rX,go-w "$REFIND_DIR/icons" "$REFIND_DIR/drivers_x64"

    # La configuración editable solo se crea la primera vez; nunca se pisa.
    if [ ! -f "$REFIND_DIR/refind.conf" ]; then
      install -m 0644 ${refindConfig} "$REFIND_DIR/refind.conf"
    fi

    # Entradas de las generaciones NixOS actuales (se regeneran siempre).
    ${pkgs.python3}/bin/python3 ${genMenuEntries} "$ESP" "$REFIND_DIR/aso-menuentries.conf" ${toString cfg.generationsLimit} ${if cfg.installer then "1" else "0"} ${if cfg.tools then "1" else "0"}

    # Copia de respaldo para cuando el firmware no encuentre la entrada NVRAM
    # (p. ej. SSD externo en otro PC): EFI/BOOT/BOOTX64.EFI también es rEFInd.
    cp -f ${refind}/refind_x64.efi "$BOOT_DIR/BOOTX64.EFI"
    cp -f "$REFIND_DIR/refind.conf" "$BOOT_DIR/refind.conf"
    cp -f "$REFIND_DIR/aso-menuentries.conf" "$BOOT_DIR/aso-menuentries.conf"
    # rEFInd busca la carpeta icons junto a su binario: al arrancar desde el
    # respaldo EFI/BOOT/BOOTX64.EFI también debe existir EFI/BOOT/icons.
    rm -rf "$BOOT_DIR/icons"
    cp -r ${refind}/icons "$BOOT_DIR/icons"
    chmod -R u+rwX,go+rX,go-w "$BOOT_DIR/icons"

    # Registrar rEFInd como primera opción de arranque en la NVRAM.
    TOUCH_EFI=${if config.boot.loader.efi.canTouchEfiVariables then "1" else "0"}
    if [ "$TOUCH_EFI" = "1" ] && [ -d /sys/firmware/efi/efivars ]; then
      EFI_OUT="$(efibootmgr -v 2>/dev/null || true)"
      ENTRY="$(printf '%s\n' "$EFI_OUT" | sed -n 's/^Boot\([0-9A-Fa-f]\{4\}\)[* ] \(.*\)/\1 \2/p' | awk '/rEFInd|refind_x64\.efi/{print $1; exit}')"

      if [ -z "$ENTRY" ]; then
        SRC="$(findmnt -no SOURCE "$ESP" 2>/dev/null | head -1 || true)"
        DISK=""
        PART=""
        if [[ "$SRC" =~ ^/dev/(nvme[0-9]+n[0-9]+|mmcblk[0-9]+)p([0-9]+)$ ]]; then
          DISK="/dev/''${BASH_REMATCH[1]}"
          PART="''${BASH_REMATCH[2]}"
        elif [[ "$SRC" =~ ^/dev/([a-zA-Z]+)([0-9]+)$ ]]; then
          DISK="/dev/''${BASH_REMATCH[1]}"
          PART="''${BASH_REMATCH[2]}"
        fi
        if [ -n "$DISK" ] && [ -n "$PART" ]; then
          CREATE_OUT="$(efibootmgr --create --disk "$DISK" --part "$PART" \
            --loader '\EFI\refind\refind_x64.efi' --label 'rEFInd' 2>&1 || true)"
          ENTRY="$(printf '%s\n' "$CREATE_OUT" | sed -n 's/^Boot\([0-9A-Fa-f]\{4\}\).*/\1/p' | head -1 || true)"
        fi
      fi

      if [ -n "$ENTRY" ]; then
        ORDER="$(efibootmgr 2>/dev/null | sed -n 's/^BootOrder: //p' | head -1 | tr -d '[:space:]' || true)"
        REST="$(printf '%s' "$ORDER" | tr ',' '\n' | grep -v -i "^''${ENTRY}$" | paste -sd, - || true)"
        if [ -n "$REST" ]; then
          efibootmgr -o "''${ENTRY},''${REST}" >/dev/null 2>&1 || true
        else
          efibootmgr -o "''${ENTRY}" >/dev/null 2>&1 || true
        fi
      fi
    fi
  '';
in
{
  options.aso.refind = {
    enable = lib.mkEnableOption "rEFInd como arranque por defecto de ASOLinux";

    generationsLimit = lib.mkOption {
      type = lib.types.ints.positive;
      default = 2;
      description = ''
        Número de generaciones NixOS que se muestran en el menú de rEFInd.
        Debe coincidir con boot.loader.systemd-boot.configurationLimit.
      '';
    };

    installer = lib.mkOption {
      type = lib.types.bool;
      default = false;
      description = ''
        Añade al menú de rEFInd una opción «Instalar ASOLinux» que arranca el
        mismo kernel con aso.installer=1 para abrir el instalador TUI portátil
        (usa /etc/aso-instalador del disco instalador).
      '';
    };

    tools = lib.mkOption {
      type = lib.types.bool;
      default = true;
      description = ''
        Añade al menú de rEFInd las herramientas de mantenimiento
        «Comprobar disco», «Reparar disco (sectores)» y «Limpiar paquetes
        NixOS» (implementadas en aso-tools.nix).
      '';
    };
  };

  config = lib.mkIf cfg.enable {
    assertions = [
      {
        assertion = config.boot.loader.systemd-boot.enable;
        message = "aso.refind necesita boot.loader.systemd-boot.enable = true para copiar kernel/initrd y las entradas NixOS a la ESP.";
      }
    ];

    # Después de que systemd-boot copie kernel/initrd y las entradas, se
    # instala/actualiza rEFInd y sus entradas manuales.
    boot.loader.systemd-boot.extraInstallCommands = lib.mkAfter ''
      ${installRefind}
    '';
  };
}
