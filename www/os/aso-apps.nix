{ pkgs, lib, ... }:

let
  aso-branding = pkgs.runCommand "aso-branding" { } ''
    install -Dm444 ${./assets/aso-logo.png} $out/share/cutefish/aso-logo.png
    install -Dm444 ${./assets/aso-bg.png} $out/share/backgrounds/cutefishos/aso-bg.png
    # Iconos oficiales de la App Store para Notion y Affinity Studio.
    install -Dm444 ${./assets/notion.png} $out/share/icons/hicolor/256x256/apps/notion-electron.png
    install -Dm444 ${./assets/notion.png} $out/share/icons/hicolor/512x512/apps/notion-electron.png
    install -Dm644 ${./assets/notion-electron.desktop} $out/share/applications/notion-electron.desktop
    # Chrome lanzado sin XWayland, con un proceso por sitio y VA-API.
    install -Dm644 ${./assets/google-chrome.desktop} $out/share/applications/google-chrome.desktop
  '';

  google-chrome-aso = pkgs.writeScriptBin "google-chrome-aso" ''
    #!${pkgs.runtimeShell}
    exec ${pkgs.google-chrome}/bin/google-chrome-stable \
      --ozone-platform=wayland \
      --no-first-run \
      --no-default-browser-check \
      --process-per-site \
      --enable-features=VaapiVideoDecoder,VaapiVideoDecodeLinuxGL \
      "$@"
  '';

  # Notion (Electron) carga el módulo nativo sharp, que enlaza con
  # libstdc++.so.6; en NixOS no existe /usr/lib y hay que dárselo por
  # LD_LIBRARY_PATH.
  notion-electron-aso = pkgs.writeScriptBin "notion-electron-aso" ''
    #!${pkgs.runtimeShell}
    export LD_LIBRARY_PATH="${pkgs.lib.makeLibraryPath [ pkgs.stdenv.cc.cc.lib ]}''${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
    exec ${pkgs.notion-electron}/bin/notion-electron "$@"
  '';


  # «Buscar e Instalar»: spotlight nativo (Skia + SDL2).
  buscar-e-instalar-bin = pkgs.stdenv.mkDerivation {
    pname = "buscar-e-instalar";
    version = "1.0.0";
    src = ./assets/buscar-e-instalar.cpp;
    dontUnpack = true;
    nativeBuildInputs = [ pkgs.pkg-config pkgs.wayland-scanner ];
    buildInputs = [
      pkgs.skia
      pkgs.sdl3
      pkgs.nlohmann_json
      pkgs.fontconfig
      pkgs.librsvg
      pkgs.cairo
      pkgs.wayland
    ];
    env.PKG_CONFIG_PATH = "${lib.getDev pkgs.sdl3}/lib/pkgconfig:${pkgs.skia}/lib/pkgconfig:${lib.getDev pkgs.fontconfig}/lib/pkgconfig:${lib.getDev pkgs.cairo}/lib/pkgconfig:${lib.getDev pkgs.librsvg}/lib/pkgconfig:${lib.getDev pkgs.wayland}/lib/pkgconfig:${pkgs.wayland}/lib/pkgconfig";
    buildPhase = ''
      runHook preBuild
      mkdir -p build
      wayland-scanner client-header ${./assets/cutefish-surface-blur-v1.xml} build/cutefish-surface-blur-client-protocol.h
      wayland-scanner private-code ${./assets/cutefish-surface-blur-v1.xml} build/cutefish-surface-blur-protocol.c
      $CC -O2 -c build/cutefish-surface-blur-protocol.c -o build/cutefish-surface-blur-protocol.o \
        $(pkg-config --cflags wayland-client)
      c++ -std=c++20 -O2 -pthread -Wall -Wextra -Wno-unused-parameter \
        -DASO_FONT_MAIN='"${pkgs.dejavu_fonts}/share/fonts/truetype/DejaVuSans.ttf"' \
        -DASO_FONT_TITLE='"${pkgs.dejavu_fonts}/share/fonts/truetype/DejaVuSans-Bold.ttf"' \
        -I${pkgs.nlohmann_json}/include -Ibuild \
        "$src" build/cutefish-surface-blur-protocol.o -o build/buscar-e-instalar \
        $(pkg-config --cflags --libs sdl3 skia fontconfig librsvg-2.0 cairo wayland-client)
      runHook postBuild
    '';
    installPhase = ''
      runHook preInstall
      install -Dm755 build/buscar-e-instalar "$out/bin/buscar-e-instalar"
      runHook postInstall
    '';
    meta.mainProgram = "buscar-e-instalar";
  };

  buscar-e-instalar = pkgs.writeScriptBin "buscar-e-instalar" ''
    #!${pkgs.runtimeShell}
    export MALLOC_ARENA_MAX=2
    export PATH=/run/current-system/sw/bin:/run/wrappers/bin:${lib.makeBinPath [
      pkgs.curl
      pkgs.flatpak
      pkgs.glib
      pkgs.xdg-utils
      pkgs.coreutils
      pkgs.bash
    ]}
    exec ${buscar-e-instalar-bin}/bin/buscar-e-instalar "$@"
  '';

  aso-buscar-data = pkgs.runCommand "aso-buscar-data" { } ''
    install -Dm444 ${./assets/buscar-apps.json} $out/share/aso-buscar/apps.json
    mkdir -p $out/share/aso-buscar
    cp -r ${./assets/buscar-icons} $out/share/aso-buscar/icons
    chmod -R u+rwX,go+rX $out/share/aso-buscar/icons
    install -Dm644 ${./assets/buscar-e-instalar.desktop} $out/share/applications/buscar-e-instalar.desktop
  '';

  aso-hotkey = pkgs.stdenv.mkDerivation {
    pname = "aso-hotkey";
    version = "1.0.0";
    src = ./assets/aso-hotkey.c;
    dontUnpack = true;
    buildPhase = ''
      runHook preBuild
      $CC -O2 -Wall -Wextra "$src" -o aso-hotkey
      runHook postBuild
    '';
    installPhase = ''
      runHook preInstall
      install -Dm755 aso-hotkey "$out/bin/aso-hotkey"
      runHook postInstall
    '';
    meta.mainProgram = "aso-hotkey";
  };

  # Desktop entries que ocultan apps que no queremos en el launchpad.
  aso-hidden-apps = pkgs.runCommand "aso-hidden-apps" { } ''
    mkdir -p $out/share/applications
    for name in xterm nixos-manual cups; do
      cat > "$out/share/applications/$name.desktop" <<'DSK'
[Desktop Entry]
Type=Application
Name=Hidden
Exec=/bin/true
NoDisplay=true
Hidden=true
DSK
    done
  '';

  affinity-src = pkgs.fetchurl {
    url = "https://github.com/ryzendew/Linux-Affinity-Installer/releases/download/3.3.3-7/Affinity-3.3.3-7-x86_64.AppImage";
    hash = "sha256-oe7nRdosSKqCoVSI56d8eJ58pJ2slThzVygpYvJXRUE=";
  };

  # El AppImage usa Python+rsync para copiar su prefijo de Wine y falla dentro
  # del entorno FHS de NixOS. Forzamos su copia de reserva (cp -a), hacemos
  # escribible el prefijo copiado (el store de Nix es de solo lectura) y
  # reparamos prefijos antiguos que se quedaron sin permisos de escritura.
  affinity-extracted = pkgs.appimageTools.extract {
    pname = "affinity-studio";
    version = "3.3.3-7";
    src = affinity-src;
    postExtract = ''
      cd $out
      substituteInPlace AppRun \
        --replace-fail 'have_python() {' 'have_python() {
    return 1' \
        --replace-fail 'touch "''${PREFIX}/.appimage-setup-complete"' 'chmod -R u+rwX "''${PREFIX}" || true
        touch "''${PREFIX}/.appimage-setup-complete"' \
        --replace-fail 'APP="$(affinity_dir)"' 'if [ -d "''${PREFIX}" ] && [ ! -w "''${PREFIX}" ]; then
    chmod -R u+rwX "''${PREFIX}" 2>/dev/null || true
fi
APP="$(affinity_dir)"'
    '';
  };

  affinity-studio = pkgs.appimageTools.wrapAppImage {
    pname = "affinity-studio";
    version = "3.3.3-7";
    src = affinity-extracted;
    extraInstallCommands = ''
      install -Dm444 ${./assets/affinity.png} $out/share/icons/hicolor/512x512/apps/affinity-studio.png
      install -Dm644 ${./assets/affinity-studio.desktop} $out/share/applications/affinity-studio.desktop
    '';
  };

  # ArtCraft Launcher: se actualiza solo a la última release de GitHub en
  # /var/lib/artcraft-launcher. El binario empaquetado queda como respaldo
  # si todavía no hay descarga o no hay red.
  artcraft-bundled = pkgs.appimageTools.wrapType2 {
    pname = "artcraft-launcher-bundled";
    version = "0.21.1";
    src = pkgs.fetchurl {
      url = "https://github.com/storytold/craft-launcher/releases/download/v0.21.1/artcraft-launcher-0.21.1-linux-x86_64.AppImage";
      hash = "sha256-oWJi8+TGfYaszIztuLPrW09zqc4+8IhGZmjMvFeF2qs=";
    };
  };

  artcraft-launcher-script = pkgs.writeScriptBin "artcraft-launcher" ''
    #!${pkgs.runtimeShell}
    if [ -x /var/lib/artcraft-launcher/artcraft-launcher.AppImage ]; then
      exec /run/current-system/sw/bin/appimage-run /var/lib/artcraft-launcher/artcraft-launcher.AppImage "$@"
    fi
    exec ${artcraft-bundled}/bin/artcraft-launcher "$@"
  '';

  artcraft-launcher = pkgs.runCommand "artcraft-launcher" { } ''
    mkdir -p $out/bin $out/share/applications $out/share/icons/hicolor/512x512/apps
    ln -s ${artcraft-launcher-script}/bin/artcraft-launcher $out/bin/artcraft-launcher
    install -Dm444 ${./assets/artcraft.png} $out/share/icons/hicolor/512x512/apps/artcraft-launcher.png
    install -Dm644 ${./assets/artcraft-launcher.desktop} $out/share/applications/artcraft-launcher.desktop
  '';

  artcraft-updater = pkgs.writeScriptBin "aso-artcraft-update" ''
    #!${pkgs.runtimeShell}
    set -eu
    export PATH=${lib.makeBinPath [ pkgs.curl pkgs.python3 pkgs.coreutils pkgs.gnused ]}:$PATH
    DIR=/var/lib/artcraft-launcher
    mkdir -p "$DIR"
    chmod 0755 "$DIR" 2>/dev/null || true
    api="https://api.github.com/repos/storytold/craft-launcher/releases/latest"
    json="$(curl -fsSL --connect-timeout 10 --max-time 30 -H 'User-Agent: ASOLinux' "$api" 2>/dev/null || true)"
    [ -n "$json" ] || exit 0
    info="$(printf '%s' "$json" | python3 -c '
import json, sys
try:
    d = json.load(sys.stdin)
    tag = str(d.get("tag_name", ""))
    for a in d.get("assets", []):
        n = str(a.get("name", "")).lower()
        if "linux" in n and "x86_64" in n and n.endswith(".appimage"):
            print(tag)
            print(str(a.get("browser_download_url", "")))
            break
except Exception:
    pass
')"
    [ -n "$info" ] || exit 0
    tag="$(printf '%s\n' "$info" | head -n 1)"
    url="$(printf '%s\n' "$info" | sed -n '2p')"
    [ -n "$url" ] || exit 0
    if [ -s "$DIR/artcraft-launcher.AppImage" ] && [ -f "$DIR/version" ] && \
       [ "$(cat "$DIR/version")" = "$tag" ]; then
      exit 0
    fi
    tmp="$DIR/.artcraft-launcher.AppImage.part"
    rm -f "$tmp"
    if ! curl -fL --retry 3 --connect-timeout 15 --max-time 600 \
      -H 'User-Agent: ASOLinux' -o "$tmp" "$url"; then
      rm -f "$tmp"
      exit 0
    fi
    size="$(stat -c %s "$tmp" 2>/dev/null || echo 0)"
    if [ "$size" -lt 5000000 ]; then
      rm -f "$tmp"
      exit 0
    fi
    chmod 0755 "$tmp"
    mv -f "$tmp" "$DIR/artcraft-launcher.AppImage"
    printf '%s\n' "$tag" > "$DIR/version"
  '';

in
{
  inherit aso-branding aso-hidden-apps affinity-studio artcraft-launcher artcraft-updater google-chrome-aso notion-electron-aso
    buscar-e-instalar aso-buscar-data aso-hotkey;
}
