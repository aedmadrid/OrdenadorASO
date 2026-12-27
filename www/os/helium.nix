# ASOLinux — navegador Helium (Chromium privado) empaquetado desde el
# tarball oficial de GitHub, con autoPatchelf para NixOS y los flags de
# Wayland/VA-API que usaba el antiguo Chrome de ASOLinux.

{ lib
, stdenv
, fetchurl
, autoPatchelfHook
, makeWrapper
, alsa-lib
, at-spi2-atk
, at-spi2-core
, atk
, cairo
, cups
, dbus
, expat
, fontconfig
, freetype
, gdk-pixbuf
, glib
, gtk3
, libGL
, libva
, libvdpau
, libx11
, libxscrnsaver
, libxcomposite
, libxcursor
, libxdamage
, libxext
, libxfixes
, libxi
, libxrandr
, libxrender
, libxtst
, libdrm
, libgbm
, libpulseaudio
, libxcb
, libxkbcommon
, mesa
, nspr
, nss
, pango
, pipewire
, systemd
, vulkan-loader
, wayland
, libxshmfence
, libuuid
, kdePackages
}:

stdenv.mkDerivation rec {
  pname = "helium";
  version = "0.23.4.1";

  src = fetchurl {
    url = "https://github.com/imputnet/helium-linux/releases/download/${version}/helium-${version}-x86_64_linux.tar.xz";
    hash = "sha256-Bez6BMWjKXBGFWr8y3LDli0hCPpG2VZjmeA6dj0/0/o=";
  };

  nativeBuildInputs = [
    autoPatchelfHook
    makeWrapper
  ];

  buildInputs = [
    alsa-lib
    at-spi2-atk
    at-spi2-core
    atk
    cairo
    cups
    dbus
    expat
    fontconfig
    freetype
    gdk-pixbuf
    glib
    gtk3
    libGL
    libva
    libvdpau
    libx11
    libxscrnsaver
    libxcomposite
    libxcursor
    libxdamage
    libxext
    libxfixes
    libxi
    libxrandr
    libxrender
    libxtst
    libdrm
    libgbm
    libpulseaudio
    libxcb
    libxkbcommon
    mesa
    nspr
    nss
    pango
    pipewire
    systemd
    vulkan-loader
    wayland
    libxshmfence
    libuuid
    kdePackages.qtbase
  ];

  autoPatchelfIgnoreMissingDeps = [
    "libQt6Core.so.6"
    "libQt6Gui.so.6"
    "libQt6Widgets.so.6"
    "libQt5Core.so.5"
    "libQt5Gui.so.5"
    "libQt5Widgets.so.5"
  ];
  dontWrapQtApps = true;

  installPhase = ''
    runHook preInstall
    mkdir -p $out/bin $out/opt/helium
    cp -r ./* $out/opt/helium/
    makeWrapper $out/opt/helium/helium $out/bin/helium \
      --prefix LD_LIBRARY_PATH : "${lib.makeLibraryPath [
        libGL libvdpau libva pipewire alsa-lib libpulseaudio
      ]}" \
      --prefix QT_PLUGIN_PATH : "${kdePackages.qtbase}/${kdePackages.qtbase.qtPluginPrefix}" \
      --add-flags "--ozone-platform=wayland" \
      --add-flags "--no-first-run" \
      --add-flags "--no-default-browser-check" \
      --add-flags "--process-per-site" \
      --add-flags "--enable-features=VaapiVideoDecoder,VaapiVideoDecodeLinuxGL,VaapiIgnoreDriverChecks"
    mkdir -p $out/share/icons/hicolor/256x256/apps
    cp $out/opt/helium/product_logo_256.png $out/share/icons/hicolor/256x256/apps/helium.png
    runHook postInstall
  '';

  postFixup = ''
    ln -sfT "${lib.getLib vulkan-loader}/lib/libvulkan.so.1" "$out/opt/helium/libvulkan.so.1"
  '';

  meta = {
    description = "Helium — navegador Chromium privado y rápido";
    homepage = "https://helium.computer/";
    license = lib.licenses.gpl3Only;
    platforms = [ "x86_64-linux" ];
    mainProgram = "helium";
  };
}
