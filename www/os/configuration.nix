# ASOLinux — configuración NixOS con Cutefish (Wayland) y login por QR de
# VerificASO. Los usuarios locales se crean al iniciar sesión (uno por persona
# de VerificASO) y sus datos se mueven entre los PCs de la sede por la red
# local con `aso-roaming`. Se borran pasados 30 días sin iniciar sesión.

{ config, lib, pkgs, ... }:

let
  aso = pkgs.callPackage ./aso-login.nix { };
  apps = pkgs.callPackage ./aso-apps.nix { };
  helium = pkgs.callPackage ./helium.nix { };

  # Tema Plymouth de ASOLinux: logo Nokiko + barra de progreso estilo Apple.
  plymouthTheme = pkgs.runCommand "aso-plymouth-theme" { } ''
    mkdir -p $out/share/plymouth/themes/asolinux
    cp ${./assets/plymouth/nokiko-logo.png} $out/share/plymouth/themes/asolinux/nokiko-logo.png
    cp ${./assets/plymouth/bar-track.png} $out/share/plymouth/themes/asolinux/bar-track.png
    cp ${./assets/plymouth/bar-fill.png} $out/share/plymouth/themes/asolinux/bar-fill.png
    cp ${./assets/plymouth/asolinux.script} $out/share/plymouth/themes/asolinux/asolinux.script
    cat > $out/share/plymouth/themes/asolinux/asolinux.plymouth <<EOF
    [Plymouth Theme]
    Name=ASOLinux
    Description=ASOLinux Nokiko boot splash
    ModuleName=script

    [script]
    ImageDir=$out/share/plymouth/themes/asolinux
    ScriptFile=$out/share/plymouth/themes/asolinux/asolinux.script
    EOF
  '';

  # Mantenimiento automático mientras el PC está en el greeter sin uso:
  # limpia paquetes sueltos del nix store y comprueba/instala actualizaciones.
  greeterMaintenance = pkgs.writeShellScript "aso-greeter-maintenance" ''
    #!${pkgs.runtimeShell}
    export PATH=${lib.makeBinPath [
      config.nix.package
      config.systemd.package
      pkgs.coreutils
      pkgs.procps
      pkgs.gnugrep
      pkgs.gawk
    ]}:/run/current-system/sw/bin:/run/wrappers/bin
    export HOME=/root
    log() { echo "[aso-mantenimiento] $*"; }

    greeter_idle() {
      # El greeter (cage + aso-greeter) debe estar en pantalla...
      pgrep -u greeter -f aso-greeter >/dev/null 2>&1 || return 1
      # ...y no puede haber ninguna sesión de usuario real iniciada.
      local users
      users="$(loginctl list-sessions --no-legend 2>/dev/null | awk '{print $3}' | \
        grep -v -E '^(greeter|root)?$' | sort -u || true)"
      [ -z "$users" ] || return 1
      return 0
    }

    if ! greeter_idle; then
      log "el PC está en uso; no toca mantenimiento"
      exit 0
    fi

    STAMP_DIR=/var/lib/aso-maintenance
    STAMP="$STAMP_DIR/last"
    mkdir -p "$STAMP_DIR"
    now="$(date +%s)"
    last=0
    [ -f "$STAMP" ] && last="$(cat "$STAMP" 2>/dev/null || echo 0)"
    # Como mucho una pasada cada 6 horas aunque el timer se ejecute antes.
    if [ "$last" -gt 0 ] && [ $((now - last)) -lt 21600 ]; then
      exit 0
    fi

    log "limpiando generaciones antiguas y paquetes sueltos del nix store"
    ${config.nix.package.out}/bin/nix-env --delete-generations +2 --profile /nix/var/nix/profiles/system >/dev/null 2>&1 || true
    for prof in /nix/var/nix/profiles/per-user/*/profile; do
      [ -e "$prof" ] || continue
      ${config.nix.package.out}/bin/nix-env --delete-generations +2 --profile "$prof" >/dev/null 2>&1 || true
    done
    ${config.nix.package.out}/bin/nix-collect-garbage --delete-older-than 7d >/dev/null 2>&1 || true

    if ! greeter_idle; then
      log "el PC se ha empezado a usar; no se comprueban actualizaciones"
      date +%s > "$STAMP"
      exit 0
    fi

    log "comprobando actualizaciones del sistema"
    ${aso.aso-update}/bin/aso-update || true
    date +%s > "$STAMP"
  '';
in
{
  imports = [
    ./hardware-configuration.nix
    ./aso-refind.nix
    ./aso-installer.nix
    ./aso-tools.nix
  ];

  # Menos escrituras innecesarias de atime en discos lentos (sin discard
  # continuo: usamos fstrim periódico).
  fileSystems."/".options = [ "noatime" ];
  fileSystems."/ASO".options = [ "noatime" ];

  system.nixos.distroName = "ASOLinux";
  system.nixos.distroId = "asolinux";
  system.nixos.vendorName = "AEDM";

  nix.settings.experimental-features = [ "nix-command" "flakes" ];

  # Cargador de arranque: systemd-boot mantiene las entradas/kernels en la ESP
  # y rEFInd (aso-refind.nix) es el gestor por defecto, oculto, que arranca
  # automáticamente la última opción tras 1 minuto. Su refind.conf es editable.
  boot.loader.systemd-boot.enable = true;
  boot.loader.systemd-boot.configurationLimit = 2;
  boot.loader.efi.canTouchEfiVariables = true;

  # Plymouth + arranque silencioso: splash de ASOLinux durante el inicio y
  # sin mensajes del kernel/initrd/systemd en pantalla.
  boot.plymouth.enable = true;
  boot.plymouth.theme = "asolinux";
  boot.plymouth.themePackages = [ plymouthTheme ];
  boot.plymouth.logo = ./assets/plymouth/nokiko-logo.png;
  boot.consoleLogLevel = 0;
  boot.kernelParams = [
    "quiet"
    "udev.log_level=3"
    "udev.log_priority=3"
    "rd.udev.log_level=3"
    "vt.global_cursor_default=0"
    "plymouth.ignore-serial-consoles"
    "systemd.show_status=0"
  ];
  # El greeter espera a que Plymouth suelte la pantalla antes de dibujar.
  systemd.services.greetd = {
    after = [ "plymouth-quit-wait.service" ];
    wants = [ "plymouth-quit-wait.service" ];
  };
  # Deja la consola virtual en negro antes de que arranque el greeter: así no
  # se ve texto de arranque en los cambios Plymouth -> greeter -> sesión.
  systemd.services.aso-clear-console = {
    description = "Limpiar la consola virtual antes del greeter";
    wantedBy = [ "multi-user.target" ];
    before = [ "greetd.service" "plymouth-quit.service" "plymouth-quit-wait.service" ];
    after = [ "systemd-vconsole-setup.service" ];
    serviceConfig = {
      Type = "oneshot";
      ExecStart = "${pkgs.writeShellScript "aso-clear-console" ''
        for t in /dev/tty1 /dev/tty2; do
          printf '\\033[2J\\033[H\\033[3J' > "$t" 2>/dev/null || true
        done
      ''}";
    };
  };
  aso.refind.enable = true;
  aso.refind.generationsLimit = 2;
  # Las entradas de rEFInd que no son generaciones (Instalar ASOLinux,
  # Comprobar/Reparar disco, Limpiar paquetes NixOS) solo van en el SSD de
  # administración/instalador, cuyo hostname es «sede-aso». Los PC instalados
  # normales solo muestran las generaciones de ASOLinux.
  aso.refind.installer = config.networking.hostName == "sede-aso";
  aso.refind.tools = config.networking.hostName == "sede-aso";
  aso.tools.enable = config.networking.hostName == "sede-aso";

  # Cambia el hostname en cada PC (se muestra en ASO.app al confirmar el QR).
  networking.hostName = "asolinux";
  networking.networkmanager.enable = true;
  systemd.services.NetworkManager-wait-online.enable = true;
  # Si no hay red al arrancar, no bloquear el inicio más de lo necesario.
  systemd.services.NetworkManager-wait-online.serviceConfig.TimeoutStartSec = "15s";

  # Necesario para el descubrimiento mDNS de otros PCs de la sede.
  services.avahi = {
    enable = true;
    nssmdns4 = true;
    openFirewall = true;
    settings.publish = {
      "disable-publishing" = false;
      "publish-addresses" = true;
    };
  };
  networking.firewall.allowedTCPPorts = [ 8787 ];
  environment.etc."avahi/services/aso-roaming.service".text = ''
    <?xml version="1.0" standalone='no'?>
    <!DOCTYPE service-group SYSTEM "avahi-service.dtd">
    <service-group>
      <name replace-wildcards="yes">ASO Roaming on %h</name>
      <service>
        <type>_aso-roaming._tcp</type>
        <port>8787</port>
      </service>
    </service-group>
  '';

  time.timeZone = "Europe/Madrid";
  i18n.defaultLocale = "es_ES.UTF-8";
  environment.sessionVariables = {
    LANG = "es_ES.UTF-8";
    LANGUAGE = "es_ES:es";
    # Decoraciones de ventana del compositor Cutefish (estilo ASOLinux) en
    # apps GTK/Qt nativas; en Flatpak se aplica además con flatpak override.
    GTK_CSD = "0";
    QT_WAYLAND_DISABLE_WINDOWDECORATION = "1";
  };
  i18n.supportedLocales = [ "en_US.UTF-8/UTF-8" "es_ES.UTF-8/UTF-8" ];
  # Fusiona en /run/current-system/sw/share/locale los catálogos .mo de todos
  # los paquetes de Cutefish (el toolkit los busca ahí tras nuestro parche).
  environment.pathsToLink = [ "/share/locale" ];
  i18n.extraLocaleSettings = {
    LC_ADDRESS = "es_ES.UTF-8";
    LC_IDENTIFICATION = "es_ES.UTF-8";
    LC_MEASUREMENT = "es_ES.UTF-8";
    LC_MONETARY = "es_ES.UTF-8";
    LC_NAME = "es_ES.UTF-8";
    LC_NUMERIC = "es_ES.UTF-8";
    LC_PAPER = "es_ES.UTF-8";
    LC_TELEPHONE = "es_ES.UTF-8";
    LC_TIME = "es_ES.UTF-8";
  };

  # X11 solo como soporte de teclado/XWayland; el escritorio es Wayland.
  services.xserver.enable = true;
  services.xserver.xkb = {
    layout = "es";
    variant = "";
  };
  console.keyMap = "es";

  # Cutefish (módulo de cutefish-nixos). Su propio display manager se apaga:
  # usamos greetd con nuestro greeter QR.
  services.desktopManager.cutefish.enable = true;
  services.desktopManager.cutefish.displayManager.enable = false;

  services.greetd = {
    enable = true;
    settings = {
      default_session = {
        command = "${pkgs.cage}/bin/cage -- ${aso.aso-greeter}/bin/aso-greeter";
        user = "greeter";
      };
    };
  };

  # greetd inicia la sesión de un usuario ya autenticado por nuestro greeter
  # (QR de VerificASO). La autenticación por contraseña de PAM no se usa aquí;
  # el acceso de emergencia sigue por TTY con `aedm`/root y contraseña.
  security.pam.services.greetd.text = lib.mkForce ''
    auth required ${pkgs.pam}/lib/security/pam_permit.so
    account include login
    password required ${pkgs.pam}/lib/security/pam_permit.so
    session include login
  '';

  users.mutableUsers = true;
  # Shell por defecto en ASOLinux: fish (también para cuentas nuevas de roaming y el invitado).
  programs.fish.enable = true;
  users.defaultUserShell = pkgs.fish;
  environment.shells = [ pkgs.fish ];
  users.users.greeter = {
    isSystemUser = true;
    group = "greeter";
    home = "/var/lib/greeter";
    createHome = true;
    extraGroups = [ "video" "render" "input" ];
  };

  # Cuenta compartida de emergencia/mantenimiento (sin acceso al escritorio
  # por QR; entra por TTY con contraseña). Define su contraseña con `passwd aedm`
  # y la de root con `passwd root`.
  users.users.aedm = {
    isNormalUser = true;
    description = "Asociación de Estudiantes de Diseño de Madrid (emergencia)";
    extraGroups = [ "networkmanager" "wheel" ];
    packages = with pkgs; [ ];
  };

  # Impresión desactivada (el acceso de impresión queda oculto): ahorra CUPS y
  # cups-browsed en equipos muy justos de RAM.
  services.printing.enable = false;
  # Flatpak (las apps se instalan siempre en ámbito usuario con --user).
  services.flatpak.enable = true;
  # AppImages descargadas por «Buscar e Instalar» (appimage-run + binfmt).
  programs.appimage.enable = true;
  # Audio por ALSA directo: sin PipeWire/WirePlumber (ahorra ~20 MB en reposo
  # en equipos de 4 GB; el módulo de Cutefish los activaba por defecto).
  services.pulseaudio.enable = false;
  security.rtkit.enable = false;
  services.pipewire.enable = false;

  nixpkgs.config.allowUnfree = true;
  # Broadcom BCM4360 (Wi-Fi 802.11ac del Mac mini 2014 / Macmini7,1) solo lo
  # soporta el driver propietario broadcom-sta (wl), marcado como inseguro en
  # nixpkgs por vulnerabilidades conocidas del driver. Lo permitimos solo a él.
  nixpkgs.config.allowInsecurePredicate = pkg: (pkg.pname or pkg.name or "") == "broadcom-sta";
  # Firmware y aceleración gráfica para hardware real (Wi-Fi Broadcom de Mac
  # mini, Bluetooth, GPU Intel/AMD…).
  hardware.enableAllFirmware = true;
  hardware.bluetooth.enable = true;
  hardware.bluetooth.powerOnBoot = true;
  hardware.graphics.enable = true;
  # VA-API Haswell (Mac mini 2014) y también iHD para Intel más nuevos (HP).
  hardware.graphics.extraPackages = with pkgs; [
    intel-vaapi-driver
    intel-media-driver
    libvdpau-va-gl
  ];

  # Memoria: zram como swap comprimida y ajustes de reclaim para 4 GB.
  zramSwap.enable = true;
  zramSwap.algorithm = "zstd";
  zramSwap.memoryPercent = 50;
  boot.kernel.sysctl = {
    "vm.swappiness" = 180;
    "vm.page-cluster" = 0;
    "vm.watermark_boost_factor" = 0;
    # 10 (valor por defecto) en vez de 125: reduce el agua reservada del
    # kernel y deja más memoria disponible en equipos de 4 GB.
    "vm.watermark_scale_factor" = 10;
  };
  services.fstrim.enable = true;

  # Evitar cuelgues por thrashing en equipos públicos: earlyoom mata un
  # proceso pesado concreto y protege compositor/sesión/roaming/greeter.
  services.earlyoom.enable = true;
  services.earlyoom.freeMemThreshold = 10;
  services.earlyoom.freeMemKillThreshold = 5;
  services.earlyoom.freeSwapThreshold = 10;
  services.earlyoom.freeSwapKillThreshold = 5;
  services.earlyoom.extraArgs = [
    "--avoid" "(cutefish|cage|aso-roaming|aso-greeter|python3|Xwayland|greetd|systemd|dbus-daemon)"
  ];
  systemd.oomd.enable = false;

  boot.kernelModules = [ "wl" ];
  boot.extraModulePackages = [ config.boot.kernelPackages.broadcom_sta ];
  boot.blacklistedKernelModules = [ "b43" "b43legacy" "bcma" "ssb" "brcmsmac" "brcmfmac" ];
  hardware.cpu.intel.updateMicrocode = true;
  hardware.cpu.amd.updateMicrocode = true;
  environment.systemPackages = with pkgs; [
    curl
    vim
    fish
    bluez
    e2fsprogs
    smartmontools
    parted
    dosfstools
    helium
    notion-electron
    apps.notion-electron-aso
    apps.affinity-studio
    apps.artcraft-launcher
    apps.buscar-e-instalar
    apps.aso-buscar-data
    apps.aso-hotkey
    aso.aso-destroy-user
    appimage-run
    (lib.hiPrio apps.aso-branding)
    (lib.hiPrio apps.aso-hidden-apps)
  ] ++ [
    # Necesarios para que buildEnv fusione sus catálogos .mo en
    # /run/current-system/sw/share/locale.
    pkgs.cutefish.cutefish-toolkit
    pkgs.cutefish.cutefish-framework
    pkgs.cutefish.cutefish-compositor
  ];

  # Carpetas XDG siempre en español para cada usuario nuevo.
  # Política global de Helium (Chromium): Memory Saver / ahorro de RAM.
  environment.etc."opt/chrome/policies/managed/aso.json".text = ''
    { "HighEfficiencyModeEnabled": true }
  '';
  environment.etc."chromium/policies/managed/aso.json".text = ''
    { "HighEfficiencyModeEnabled": true }
  '';

  environment.etc."xdg/user-dirs.defaults".text = ''
    DESKTOP=Escritorio
    DOWNLOAD=Descargas
    TEMPLATES=Plantillas
    PUBLICSHARE=Público
    DOCUMENTS=Documentos
    MUSIC=Música
    PICTURES=Imágenes
    VIDEOS=Vídeos
  '';

  # Recordatorios de calendario no arrancan solos (ahorro de RAM).
  environment.etc."xdg/autostart/cutefish-calendar-reminders.desktop".text = ''
    [Desktop Entry]
    Type=Application
    Name=Calendario (recordatorios desactivados)
    Exec=/bin/true
    Hidden=true
    X-GNOME-Autostart-enabled=false
  '';

  # Catálogo e iconos de «Buscar e Instalar» en /etc (siempre enlazados).
  environment.etc."aso-buscar/apps.json".source = ./assets/buscar-apps.json;
  environment.etc."aso-buscar/icons".source = ./assets/buscar-icons;

  # Arranque automático de «Buscar e Instalar» en segundo plano (Win/Cmd+Espacio y pulsación larga).
  environment.etc."xdg/autostart/aso-buscar-autostart.desktop".source =
    ./assets/aso-buscar-autostart.desktop;

  # Atajo global Win/Cmd+Espacio: demonio raíz que solo reenvía el aviso.
  # La pulsación larga de Win/Cmd la detecta el compositor (aso-compositor-meta).
  # ArtCraft Launcher se actualiza solo a la última release de GitHub.
  systemd.services.aso-artcraft-update = {
    description = "Actualizar ArtCraft Launcher a la última versión";
    wants = [ "network-online.target" ];
    after = [ "network-online.target" ];
    serviceConfig = {
      Type = "oneshot";
      ExecStart = "${apps.artcraft-updater}/bin/aso-artcraft-update";
      TimeoutStartSec = "15min";
    };
  };
  systemd.timers.aso-artcraft-update = {
    wantedBy = [ "timers.target" ];
    timerConfig = {
      OnBootSec = "15min";
      OnCalendar = "daily";
      RandomizedDelaySec = "20min";
      Persistent = false;
    };
  };

  systemd.services.aso-hotkey = {
    description = "ASO hotkey (Win/Cmd+Espacio abre Buscar e Instalar) y Meta pulsado (compositor)";
    wantedBy = [ "multi-user.target" ];
    serviceConfig = {
      ExecStart = "${apps.aso-hotkey}/bin/aso-hotkey";
      Restart = "always";
      RestartSec = 2;
    };
  };

  # Directorios persistentes de ASOLinux.
  systemd.tmpfiles.rules = [
    "d /ASO 0755 root root -"
    # Escritorio, Documentos y Descargas son por usuario dentro de
    # /ASO/usuarios/<u_...> (home 0700, cifrado en reposo); no hay carpetas
    # compartidas en /ASO.
    "d /ASO/roaming 0700 root root -"
    "d /ASO/usuarios 0711 root root -"
    "d /etc/aso-roaming 0700 root root -"
    "d /run/aso-roaming 0755 root root -"
    "d /var/lib/greeter 0700 greeter greeter -"
    "d /etc/NetworkManager/system-connections 0700 root root -"
  ];

  # Demonio de cuentas locales + roaming P2P.
  systemd.services.aso-roaming = {
    description = "ASO roaming (cuentas locales y sincronización P2P)";
    wantedBy = [ "multi-user.target" ];
    after = [ "network.target" ];
    serviceConfig = {
      ExecStart = "${aso.aso-roaming}/bin/aso-roaming serve";
      Restart = "always";
      RestartSec = 2;
      IOSchedulingClass = "idle";
      TimeoutStopSec = 10;
    };
  };

  # Actualizaciones automáticas: sincroniza la configuración desde el repo
  # público de GitHub y actualiza nixpkgs (parches de seguridad). Se lanza
  # desde el mantenimiento del greeter (o a mano con systemctl start).
  systemd.services.aso-update = {
    description = "Actualización remota de ASOLinux (config + parches de seguridad)";
    wants = [ "network-online.target" ];
    after = [ "network-online.target" ];
    serviceConfig = {
      Type = "oneshot";
      ExecStart = "${aso.aso-update}/bin/aso-update";
      TimeoutStartSec = "4h";
      TimeoutStopSec = "15s";
      Nice = 10;
      IOSchedulingClass = "idle";
    };
  };
  # Mantenimiento periódico solo si el PC está en el greeter sin uso:
  # borra paquetes sueltos no usados del nix store y comprueba actualizaciones.
  systemd.services.aso-greeter-maintenance = {
    description = "Mantenimiento en el greeter (limpiar nix store y comprobar actualizaciones)";
    wants = [ "network-online.target" ];
    after = [ "network-online.target" ];
    serviceConfig = {
      Type = "oneshot";
      ExecStart = "${greeterMaintenance}";
      TimeoutStartSec = "4h";
      TimeoutStopSec = "15s";
      Nice = 10;
      IOSchedulingClass = "idle";
    };
  };
  systemd.timers.aso-greeter-maintenance = {
    wantedBy = [ "timers.target" ];
    timerConfig = {
      OnBootSec = "10min";
      OnUnitActiveSec = "1h";
      RandomizedDelaySec = "5min";
      Persistent = false;
    };
  };

  # La limpieza de generaciones antiguas y paquetes sueltos se hace en el
  # mantenimiento del greeter (sin GC automático al arrancar o apagar).
  nix.settings.auto-optimise-store = true;

  # Limpieza diaria de usuarios y datos caducados (30 días desde último login).
  systemd.services.aso-roaming-gc = {
    description = "Limpieza de usuarios ASOLinux caducados";
    after = [ "aso-roaming.service" ];
    requires = [ "aso-roaming.service" ];
    serviceConfig = {
      Type = "oneshot";
      ExecStart = "${aso.aso-roaming}/bin/aso-roaming gc";
    };
  };
  systemd.timers.aso-roaming-gc = {
    wantedBy = [ "timers.target" ];
    timerConfig = {
      OnCalendar = "daily";
      Persistent = false;
    };
  };

  # Red de seguridad: si una sesión termina de forma anómala (o el cierre de
  # sesión no llegó al demonio), cifra los homes que queden sin sesión activa.
  systemd.services.aso-roaming-seal = {
    description = "Cifrar homes de ASOLinux sin sesión activa";
    after = [ "aso-roaming.service" ];
    requires = [ "aso-roaming.service" ];
    serviceConfig = {
      Type = "oneshot";
      ExecStart = "${aso.aso-roaming}/bin/aso-roaming seal-inactive";
      TimeoutStopSec = "10s";
      Nice = 10;
      IOSchedulingClass = "idle";
    };
  };
  systemd.timers.aso-roaming-seal = {
    wantedBy = [ "timers.target" ];
    timerConfig = {
      OnBootSec = "20min";
      OnUnitActiveSec = "1h";
    };
  };

  system.stateVersion = "25.11";
}
