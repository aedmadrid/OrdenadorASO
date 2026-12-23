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
  ];

  greeterRuntime = lib.makeBinPath [
    pkgs.python3
    pkgs.qrencode
    pkgs.google-chrome
    pkgs.curl
    pkgs.coreutils
  ];

  aso-roaming = pkgs.writeScriptBin "aso-roaming" ''
    #!${pkgs.runtimeShell}
    export PATH=${roamingRuntime}
    exec ${pkgs.python3}/bin/python3 ${./aso-roaming.py} "$@"
  '';

  aso-session = pkgs.writeScriptBin "aso-session" ''
    #!${pkgs.bash}/bin/bash
    # PATH normal de la sesión: sin el Python del roaming para que las apps
    # (p. ej. Affinity) no cojan caminos que dependan de él.
    export PATH=/run/current-system/sw/bin:/run/wrappers/bin
    ${pkgs.cutefish.cutefish-core}/bin/cutefish-wayland-session
    status=$?
    ${pkgs.python3}/bin/python3 ${./aso-session-end.py} || true
    exit $status
  '';

  aso-greeter = pkgs.writeScriptBin "aso-greeter" ''
    #!${pkgs.runtimeShell}
    export PATH=${greeterRuntime}
    export ASO_SESSION_CMD="${aso-session}/bin/aso-session"
    ${pkgs.python3}/bin/python3 ${./aso-greeter.py} &
    SERVER_PID=$!
    CHROME_PID=""
    cleanup() {
      kill "$SERVER_PID" 2>/dev/null || true
      if [ -n "$CHROME_PID" ]; then
        kill "$CHROME_PID" 2>/dev/null || true
      fi
    }
    trap cleanup EXIT INT TERM
    for _ in $(seq 1 150); do
      if ${pkgs.curl}/bin/curl -fsS http://127.0.0.1:${toString 8788}/health >/dev/null 2>&1; then
        break
      fi
      sleep 0.2
    done
    ${lib.getExe pkgs.google-chrome} \
      --ozone-platform=wayland \
      --kiosk \
      --app=http://127.0.0.1:${toString 8788}/ \
      --no-first-run \
      --no-default-browser-check \
      --disable-dev-shm-usage \
      --password-store=basic \
      --disable-features=Translate,MediaRouter &
    CHROME_PID=$!
    # El greeter Python termina al lanzar la sesión; entonces cerramos Chromium
    # para que cage termine y greetd arranque Cutefish.
    while kill -0 "$SERVER_PID" 2>/dev/null && kill -0 "$CHROME_PID" 2>/dev/null; do
      sleep 0.5
    done
    kill "$SERVER_PID" "$CHROME_PID" 2>/dev/null || true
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
  inherit aso-roaming aso-greeter aso-session aso-update;
}
