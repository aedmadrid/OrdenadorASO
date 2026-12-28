{
  stdenv,
  lib,
  fetchFromGitHub,
  cmake,
  pkg-config,
  gettext,
  wayland,
  wayland-scanner,
  wayland-protocols,
  systemd,
  fontconfig,
  icu,
  libgbm,
  ffmpeg,
  libva,
  libdrm,
  pipewire,
  polkit,
  tzdata,
  cutefish-toolkit,
  cutefish-framework,
  cutefish-compositor,
}:

stdenv.mkDerivation (finalAttrs: {
  pname = "cutefish-core";
  version = "1.0-unstable-2026-11-15";

  src = fetchFromGitHub {
    owner = "cutefishos";
    repo = "cutefish-core";
    rev = "aee35e3d0b8340c2d21c933bf51561a6b1cb258a";
    hash = "sha256-RXsZt2JALLatv9mi1J8fytih69mzmcDbfIgdmu6eaPI=";
  };

  # ASOLinux: carpetas XDG en español (Escritorio, Documentos, Descargas…).
  # aso-buscar-core: «Buscar e Instalar» residente y relanzado por la sesión.
  patches = [ ./aso-xdg-es.patch ./aso-no-polkit-agent.patch ./aso-buscar-core.patch ];

  # Everything that assumes an FHS layout. The Debian-only bits are left
  # alone (see locales/ below): those services are simply not enabled by the
  # NixOS module.
  postPatch = ''
    substituteInPlace session/cutefish-wayland-session \
      --replace-fail 'exec /usr/bin/cutefish-session' 'exec ${placeholder "out"}/bin/cutefish-session'
    substituteInPlace session/cutefish-wayland.desktop \
      --replace-fail "TryExec=/usr/bin/cutefish-compositor" "TryExec=${cutefish-compositor}/bin/cutefish-compositor" \
      --replace-fail "Exec=/usr/bin/" "Exec="
    substituteInPlace session/processmanager.cpp \
      --replace-fail '"/usr/bin/cutefish-compositor"' '"${cutefish-compositor}/bin/cutefish-compositor"'
    # Units of a package are collected from $out/lib/systemd.
    substituteInPlace session/CMakeLists.txt \
      --replace-fail "DESTINATION /usr/lib/systemd/user" "DESTINATION lib/systemd/user"
    substituteInPlace session/application.cpp \
      --replace-fail '"/usr/local/share/:/usr/share/"' '"/run/current-system/sw/share"'

    substituteInPlace polkit-agent/authsession.cpp \
      --replace-fail '"/usr/lib/polkit-1/polkit-agent-helper-1"' \
        '"${polkit}/lib/polkit-1/polkit-agent-helper-1"'
    substituteInPlace cutefish-services/appearance/wallpapermanager.cpp \
      --replace-fail '"/usr/share/backgrounds/cutefishos/default.jpg"' \
        '"/run/current-system/sw/share/backgrounds/cutefishos/aso-bg.png"'
    substituteInPlace cutefish-services/schedule/scheduleutils.cpp \
      --replace-fail '{"/usr/share/zoneinfo/zone1970.tab", "/usr/share/zoneinfo/zone.tab"}' \
        '{"${tzdata}/share/zoneinfo/zone1970.tab", "${tzdata}/share/zoneinfo/zone.tab"}'
    # ASOLinux: permite retrasar el arranque del shell/escritorio hasta que
    # el vídeo de bienvenida está ya visible (fichero marcador), o mediante
    # un retardo en ms (ASO_DESKTOP_DELAY_MS) como alternativa.
    substituteInPlace session/processmanager.cpp \
      --replace-fail '    m_compositorReady = true;' '    m_compositorReady = true;
    if (const char *asoWaitFile = std::getenv("ASO_DESKTOP_WAIT_FILE")) {
        if (asoWaitFile[0]) {
            for (int asoWait = 0; asoWait < 250 && !std::filesystem::exists(asoWaitFile); ++asoWait)
                ::usleep(100 * 1000);
        }
    } else if (const char *asoDelay = std::getenv("ASO_DESKTOP_DELAY_MS")) {
        const int asoMs = std::atoi(asoDelay);
        if (asoMs > 0)
            ::usleep(static_cast<useconds_t>(asoMs) * 1000);
    }'
  '';

  nativeBuildInputs = [
    cmake
    pkg-config
    # cutefish_add_translations() looks msgfmt up with find_program.
    gettext
    wayland-scanner
  ];

  buildInputs = [
    cutefish-toolkit
    cutefish-framework # CutefishClients, display components
    wayland
    wayland-protocols
    systemd
    fontconfig
    icu
    libgbm
    ffmpeg
    libva
    libdrm
    pipewire
  ];

  cmakeFlags = [ "-DBUILD_TESTING=OFF" ];

  # services.displayManager.sessionPackages: the wayland-sessions entry below.
  passthru.providedSessions = [ "cutefish-wayland" ];

  meta = {
    description = "Session and background services of the Cutefish desktop";
    homepage = "https://github.com/cutefishos/cutefish-core";
    license = lib.licenses.bsd3;
    platforms = lib.platforms.linux;
    maintainers = with lib.maintainers; [ wineee ];
  };
})
