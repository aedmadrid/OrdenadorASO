{ pkgs, lib, ... }:

let
  roamingRuntime = lib.makeBinPath [
    pkgs.python3
    pkgs.shadow
    pkgs.util-linux
    pkgs.procps
    pkgs.gnutar
    pkgs.zstd
    pkgs.openssl
    pkgs.avahi
    pkgs.coreutils
    pkgs.networkmanager
    pkgs.bluez
    pkgs.systemd
  ];

  greeterRuntime = lib.makeBinPath [
    pkgs.python3
    pkgs.qrencode
    pkgs.coreutils
  ];

  aso-roaming = pkgs.writeScriptBin "aso-roaming" ''
    #!${pkgs.runtimeShell}
    export PATH=${roamingRuntime}
    export ASO_LIBCRYPT="${pkgs.libxcrypt}/lib/libcrypt.so.2"
    exec ${pkgs.python3}/bin/python3 ${./aso-roaming.py} "$@"
  '';

  aso-root-gui = pkgs.writeScriptBin "aso-root-gui" ''
    #!${pkgs.bash}/bin/bash
    export PATH=/run/current-system/sw/bin:/run/wrappers/bin
    export HOME=/root USER=root LOGNAME=root
    # Menos fragmentación de heap en los procesos C++/Skia del escritorio.
    export MALLOC_ARENA_MAX=2
    export MALLOC_TRIM_THRESHOLD_=65536
    export MALLOC_MMAP_THRESHOLD_=131072
    export XDG_RUNTIME_DIR="''${XDG_RUNTIME_DIR:-/run/user/0}"
    mkdir -p "$XDG_RUNTIME_DIR"
    chmod 700 "$XDG_RUNTIME_DIR" 2>/dev/null || true
    /run/current-system/sw/bin/buscar-e-instalar --ensure-web-apps || true
    exec ${pkgs.cutefish.cutefish-core}/bin/cutefish-wayland-session
  '';

  aso-root-tty = pkgs.writeScriptBin "aso-root-tty" ''
    #!${pkgs.bash}/bin/bash
    export PATH=/run/current-system/sw/bin:/run/wrappers/bin
    export HOME=/root USER=root LOGNAME=root
    export TERM="''${TERM:-linux}"
    exec ${pkgs.bashInteractive}/bin/bash --login
  '';

  # UI nativa del greeter: Skia (CPU) + SDL2. Las fuentes y la paleta son las
  # de la AEDM (Schibsted Grotesk + Stick No Bills).
  aso-greeter-ui = pkgs.stdenv.mkDerivation {
    pname = "aso-greeter-ui";
    version = "1.0.0";
    src = ./assets/aso-greeter-ui.cpp;
    dontUnpack = true;
    nativeBuildInputs = [ pkgs.pkg-config ];
    buildInputs = [
      pkgs.skia
      pkgs.SDL2
      pkgs.SDL2.dev
      pkgs.nlohmann_json
    ];
    env.PKG_CONFIG_PATH = "${pkgs.SDL2.dev}/lib/pkgconfig:${pkgs.skia}/lib/pkgconfig";
    buildPhase = ''
      runHook preBuild
      mkdir -p build
      c++ -std=c++20 -O2 -pthread -Wall -Wextra -Wno-unused-parameter \
        -DASO_FONT_MAIN='"${./assets/fonts/SchibstedGrotesk-Variable.ttf}"' \
        -DASO_FONT_TITLE='"${./assets/fonts/StickNoBills-Variable.ttf}"' \
        -I${pkgs.nlohmann_json}/include \
        "$src" -o build/aso-greeter-ui \
        $(pkg-config --cflags --libs sdl2 skia)
      runHook postBuild
    '';
    installPhase = ''
      runHook preInstall
      install -Dm755 build/aso-greeter-ui "$out/bin/aso-greeter-ui"
      runHook postInstall
    '';
    meta.mainProgram = "aso-greeter-ui";
  };

  aso-session = pkgs.writeScriptBin "aso-session" ''
    #!${pkgs.bash}/bin/bash
    # PATH normal de la sesión: sin el Python del roaming para que las apps
    # (p. ej. Affinity) no cojan caminos que dependan de él.
    export PATH=/run/current-system/sw/bin:/run/wrappers/bin
    # En VMs con tarjeta virtio (sin virgl), GL software (llvmpipe) satura la CPU
    # y provoca tirones/artefactos; usar el renderizador 2D pixman de wlroots
    # y salida de vídeo software wlshm (solo para el vídeo de bienvenida).
    IS_VIRTIO=0
    if [ -e /sys/class/drm/card0/device/driver ] && \
       readlink -f /sys/class/drm/card0/device/driver 2>/dev/null | grep -q virtio; then
      IS_VIRTIO=1
      export WLR_RENDERER="''${WLR_RENDERER:-pixman}"
    fi
    # Menos fragmentación de heap en los procesos C++/Skia del escritorio.
    export MALLOC_ARENA_MAX=2
    export MALLOC_TRIM_THRESHOLD_=65536
    export MALLOC_MMAP_THRESHOLD_=131072
    # Los logs de la sesión (compositor, cutefish-session...) no deben escribirse
    # en la tty del greeter: al cerrar sesión se verían en la consola de fondo.
    exec </dev/null >/dev/null 2>&1
    # Entradas .desktop de apps web antes de que arranque el dock/launchpad.
    buscar-e-instalar --ensure-web-apps || true
    WD="''${XDG_RUNTIME_DIR:-/run/user/$(id -u)}"
    export XDG_RUNTIME_DIR="$WD"
    INTRO_MARKER="$HOME/.config/aso-intro-done"
    INTRO_NEEDED=0
    if [ ! -e "$INTRO_MARKER" ]; then
      INTRO_NEEDED=1
    fi
    # Arrancar el compositor; si hay vídeo de bienvenida, el shell/escritorio
    # espera al marcador ASO_DESKTOP_WAIT_FILE. El vídeo se lanza primero y,
    # en cuanto mpv lo tiene dibujado a pantalla completa, se suelta el
    # escritorio para que cargue por debajo mientras se reproduce.
    INTRO_READY="$WD/aso-intro-visible"
    MPV_SOCK="$WD/aso-mpv.sock"
    if [ "$INTRO_NEEDED" -eq 1 ]; then
      rm -f "$INTRO_READY" "$MPV_SOCK" 2>/dev/null || true
      ASO_DESKTOP_WAIT_FILE="$INTRO_READY" ASO_COMPOSITOR_WAIT_FILE="$INTRO_READY" ${pkgs.cutefish.cutefish-core}/bin/cutefish-wayland-session &
    else
      ${pkgs.cutefish.cutefish-core}/bin/cutefish-wayland-session &
    fi
    CUTEFISH_PID=$!
    _i=0
    while [ "$_i" -lt 750 ] && [ ! -S "$WD/cutefish-0" ]; do
      sleep 0.01
      _i=$((_i + 1))
    done
    # Primera apertura de la cuenta: vídeo de bienvenida cubriendo todo
    # (como background-size: cover) antes de que se dibuje el escritorio.
    if [ "$INTRO_NEEDED" -eq 1 ] && kill -0 "$CUTEFISH_PID" 2>/dev/null; then
      ${pkgs.coreutils}/bin/mkdir -p "$HOME/.config" 2>/dev/null || true
      VO_ARGS=(--vo=gpu --gpu-context=wayland --hwdec=auto)
      if [ "$IS_VIRTIO" -eq 1 ]; then
        VO_ARGS=(--vo=wlshm --hwdec=no)
      fi
      WAYLAND_DISPLAY=cutefish-0 ${pkgs.coreutils}/bin/timeout 25 ${pkgs.mpv}/bin/mpv \
        --no-config --really-quiet --no-terminal --fs --no-border --no-osc \
        --no-input-default-bindings --keepaspect=yes --panscan=1.0 \
        --video-unscaled=no --background-color='#040406' \
        "''${VO_ARGS[@]}" --ao=alsa --audio-fallback-to-null=yes \
        --load-scripts=no --input-ipc-server="$MPV_SOCK" \
        --save-position-on-quit=no ${./assets/aso-intro.mp4} >/dev/null 2>&1 &
      MPV_PID=$!
      ${pkgs.python3}/bin/python3 ${./assets/aso-wait-mpv.py} "$MPV_SOCK" "$INTRO_READY" 20 >/dev/null 2>&1 &
      MPV_WAIT_PID=$!
      wait "$MPV_PID" 2>/dev/null || true
      # Por si mpv falló antes de avisar: liberar siempre el escritorio.
      ${pkgs.coreutils}/bin/touch "$INTRO_READY" 2>/dev/null || true
      kill "$MPV_WAIT_PID" 2>/dev/null || true
      wait "$MPV_WAIT_PID" 2>/dev/null || true
      ${pkgs.coreutils}/bin/touch "$INTRO_MARKER" 2>/dev/null || true
    else
      sleep 1.5
    fi
    # Abrir Helium automáticamente (después del vídeo si aplica).
    if kill -0 "$CUTEFISH_PID" 2>/dev/null; then
      WAYLAND_DISPLAY=cutefish-0 ${pkgs.bash}/bin/bash -c 'exec helium' >/dev/null 2>&1 &
    fi
    wait "$CUTEFISH_PID"
    status=$?
    ${pkgs.python3}/bin/python3 ${./aso-session-end.py} || true
    exit $status
  '';

  # Destruye la cuenta local actual (home, usuario Linux, copia cifrada y
  # metadatos) y cierra la sesión para volver al greeter.
  aso-destroy-user = pkgs.writeScriptBin "aso-destroy-user" ''
    #!${pkgs.runtimeShell}
    if [ "''${1:-}" != "--si" ] && [ -t 0 ]; then
      printf "Esto destruirá tu usuario y todos sus datos locales y cerrará la sesión. ¿Continuar? [s/N]: "
      read -r ans || ans=""
      case "$ans" in
        s|S|si|SI|sí|Sí) ;;
        *) echo "Cancelado."; exit 0 ;;
      esac
    fi
    export PATH=${lib.makeBinPath [ pkgs.python3 ]}
    python3 - <<'PY'
import json, socket, sys
sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
try:
    sock.connect("/run/aso-roaming/session.sock")
    sock.sendall(json.dumps({"action": "destroy_account"}).encode() + b"\n")
    sock.shutdown(socket.SHUT_WR)
    data = sock.recv(4096)
except OSError as exc:
    print(f"No se pudo contactar con ASO roaming: {exc}", file=sys.stderr)
    sys.exit(1)
try:
    res = json.loads(data.decode() or "{}")
except Exception:
    res = {}
if not res.get("ok"):
    print("No se pudo destruir la cuenta local.", file=sys.stderr)
    sys.exit(1)
print("Cuenta local destruida. Cerrando sesión…")
PY
  '';

  aso-greeter = pkgs.writeScriptBin "aso-greeter" ''
    #!${pkgs.runtimeShell}
    export PATH=${greeterRuntime}
    export ASO_SESSION_CMD="${aso-session}/bin/aso-session"
    export ASO_ROOT_GUI_CMD="${aso-root-gui}/bin/aso-root-gui"
    export ASO_ROOT_TTY_CMD="${aso-root-tty}/bin/aso-root-tty"
    export ASO_GREETER_SOCKET="/tmp/aso-greeter-$(id -u).sock"
    rm -f "$ASO_GREETER_SOCKET"
    ${pkgs.python3}/bin/python3 ${./aso-greeter.py} &
    SERVER_PID=$!
    UI_PID=""
    cleanup() {
      if [ -n "$UI_PID" ]; then kill "$UI_PID" 2>/dev/null || true; fi
      kill "$SERVER_PID" 2>/dev/null || true
      rm -f "$ASO_GREETER_SOCKET"
    }
    trap cleanup EXIT INT TERM
    for _ in $(seq 1 100); do
      [ -S "$ASO_GREETER_SOCKET" ] && break
      sleep 0.05
    done
    ${aso-greeter-ui}/bin/aso-greeter-ui &
    UI_PID=$!
    # Cuando termina el backend (sesión lanzada) o el UI, salimos para que
    # cage termine y greetd arranque la sesión.
    while kill -0 "$SERVER_PID" 2>/dev/null && kill -0 "$UI_PID" 2>/dev/null; do
      sleep 0.2
    done
    cleanup
    wait 2>/dev/null || true
  '';

  updateRuntime = lib.makeBinPath [
    pkgs.bash
    pkgs.curl
    pkgs.coreutils
    pkgs.findutils
    pkgs.gnugrep
    pkgs.gawk
    pkgs.util-linux
    pkgs.diffutils
    pkgs.python3
  ];

  aso-update = pkgs.writeScriptBin "aso-update" ''
    #!${pkgs.bash}/bin/bash
    export PATH=/run/current-system/sw/bin:/nix/var/nix/profiles/default/bin:/run/wrappers/bin:${updateRuntime}
    exec ${pkgs.bash}/bin/bash ${./aso-update.sh} "$@"
  '';
in
{
  inherit aso-roaming aso-greeter aso-session aso-update aso-root-gui aso-root-tty aso-greeter-ui aso-destroy-user;
}
