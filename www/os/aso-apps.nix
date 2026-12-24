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
      --process-per-site \
      --enable-features=VaapiVideoDecoder,VaapiVideoDecodeLinuxGL \
      "$@"
  '';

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

  artcraft-launcher = pkgs.appimageTools.wrapType2 {
    pname = "artcraft-launcher";
    version = "0.21.1";
    src = pkgs.fetchurl {
      url = "https://github.com/storytold/craft-launcher/releases/download/v0.21.1/artcraft-launcher-0.21.1-linux-x86_64.AppImage";
      hash = "sha256-oWJi8+TGfYaszIztuLPrW09zqc4+8IhGZmjMvFeF2qs=";
    };
    extraInstallCommands = ''
      install -Dm444 ${./assets/artcraft.png} $out/share/icons/hicolor/512x512/apps/artcraft-launcher.png
      install -Dm644 ${./assets/artcraft-launcher.desktop} $out/share/applications/artcraft-launcher.desktop
    '';
  };
in
{
  inherit aso-branding aso-hidden-apps affinity-studio artcraft-launcher google-chrome-aso;
}
