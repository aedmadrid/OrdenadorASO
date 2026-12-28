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
  seatd,
  pipewire, # pulled in through cutefish-framework's audio client
  libdrm,
  mesa,
  libglvnd,
  libgbm,
  libxkbcommon,
  libinput,
  systemd,
  harfbuzz,
  freetype,
  fontconfig,
  icu,
  libxcb,
  pam,
  xwayland,
  libffi,
  cutefish-toolkit,
  cutefish-framework,
}:

stdenv.mkDerivation (finalAttrs: {
  pname = "cutefish-compositor";
  version = "1.0-unstable-2026-11-15";

  src = fetchFromGitHub {
    owner = "cutefishos";
    repo = "cutefish-compositor";
    rev = "1d3b480db10a1317c4591ed10684848896a441e1";
    hash = "sha256-LbOzxguvApB5FsbtBM644E1zsPMXz/Nx+KIeoWVDz+s=";
  };

  patches = [
    # cutefish-services / cutefish-polkit-agent (both cutefish-core, which
    # depends on the compositor) are looked up on PATH instead of being
    # compiled in.
    ./compositor-nix-paths.patch
    # ASOLinux: logo propio en la barra, apps fijadas por defecto en el dock.
    ./aso-compositor-branding.patch
    # ASOLinux: «Buscar e Instalar» siempre fijo y abierto en el dock (como Finder).
    ./aso-compositor-buscar.patch
    # ASOLinux: sin apagar/suspender en el menú (apagar solo en el greeter) y
    # D-Bus para que «Buscar e Instalar» añada/quita apps del dock en vivo.
    ./aso-compositor-power-dock.patch
    # ASOLinux: Meta (Win/Cmd) solo muestra el escritorio una vez, dos abren
    # Mission Control (overview) y mantenerlo abre «Buscar e Instalar».
    ./aso-compositor-meta.patch
    # ASOLinux: sistema sin contraseña (login por QR). No se bloquea la
    # sesión al suspender, apagar la pantalla por inactividad, cerrar la tapa
    # ni con ScreenSaver.Lock/Meta+L; el botón de apagado suspende.
    ./aso-compositor-nolock.patch
  ];

  # Everything else with an FHS path. The session directories and the default
  # wallpaper are what the system profile provides -- the wallpapers are
  # unfree, so core/compositor must not depend on them directly.
  postPatch = ''
    substituteInPlace src/auth/login_sessions.cpp \
      --replace-fail 'return {"/usr/local/share/wayland-sessions", "/usr/share/wayland-sessions"};' \
        'return {"/run/current-system/sw/share/wayland-sessions"};'
    substituteInPlace src/shell/wallpaper/wallpaper.cpp src/session/secure_container.cpp \
      --replace-fail '"/usr/share/backgrounds/cutefishos/default.jpg"' \
        '"/run/current-system/sw/share/backgrounds/cutefishos/aso-bg.png"'
    substituteInPlace src/xwayland/xwayland_server.h \
      --replace-fail '"/usr/bin/Xwayland"' '"${xwayland}/bin/Xwayland"'
    # dataDirectories() already covers XDG_DATA_DIRS; the pixmaps fallback only
    # exists on Debian-derived systems.
    substituteInPlace src/cursor/theme.cpp \
      --replace-fail '        paths.push_back("/usr/share/pixmaps");' ""
    # ASOLinux: durante el vídeo de bienvenida no dibujar el escritorio
    # (wallpaper/barra/dock) hasta que mpv avise con el fichero marcador
    # ASO_COMPOSITOR_WAIT_FILE. La pantalla queda negra y el vídeo sale primero.
    substituteInPlace src/core/compositor_shell.h \
      --replace-fail '    base::Timer m_sceneSync {mainLoop()};' '    base::Timer m_sceneSync {mainLoop()};
    base::Timer m_asoShellRetry {mainLoop()};'
    substituteInPlace src/core/compositor_shell.cpp \
      --replace-fail '#include <malloc.h>' '#include <malloc.h>
#include <chrono>
#include <cstdlib>
#include <memory>
#include <string>' \
      --replace-fail '    mainLoop()->post([this] { initShell(); });' '    mainLoop()->post([this] {
        const char *asoWait = std::getenv("ASO_COMPOSITOR_WAIT_FILE");
        if (asoWait && asoWait[0] && ::access(asoWait, F_OK) != 0) {
            auto asoTries = std::make_shared<int>(0);
            auto asoPath = std::make_shared<std::string>(asoWait);
            m_asoShellRetry.setSingleShot(true);
            m_asoShellRetry.onTimeout = [this, asoTries, asoPath] {
                if (++(*asoTries) < 300 && ::access(asoPath->c_str(), F_OK) != 0) {
                    m_asoShellRetry.start(std::chrono::milliseconds(100));
                    return;
                }
                initShell();
            };
            m_asoShellRetry.start(std::chrono::milliseconds(100));
            return;
        }
        initShell();
    });'
    # Avatar del menú superior: foto de VerificASO (~/.face) con esquinas
    # redondeadas como en ASO.app (8 px sobre 30 px); si no hay foto, el logo.
    substituteInPlace src/shell/menubar/app_menus_view.cpp \
      --replace-fail '#include "ui/window.h"' '#include "ui/window.h"
#include <cstdlib>
#include <unistd.h>' \
      --replace-fail 'm_avatar->setCornerRadius(0);' 'm_avatar->setCornerRadius((BarContext::kIconSize * 8) / 30);' \
      --replace-fail 'm_userIcon = "/run/current-system/sw/share/cutefish/aso-logo.png";' 'm_userIcon = file;
    {
        const char *asoHome = std::getenv("HOME");
        if (asoHome && *asoHome) {
            const std::string asoFace = std::string(asoHome) + "/.face";
            if (::access(asoFace.c_str(), R_OK) == 0)
                m_userIcon = asoFace;
        }
        if (m_userIcon.empty() || ::access(m_userIcon.c_str(), R_OK) != 0)
            m_userIcon = "/run/current-system/sw/share/cutefish/aso-logo.png";
    }'
  '';

  nativeBuildInputs = [
    cmake
    pkg-config
    wayland-scanner
    # cutefish_add_translations() looks msgfmt up with find_program.
    gettext
  ];

  buildInputs = [
    cutefish-toolkit
    cutefish-framework
    wayland
    wayland-protocols
    seatd # libseat
    pipewire
    libdrm
    libgbm # gbm
    mesa
    libglvnd # egl, glesv2
    libxkbcommon
    libinput
    systemd # libudev
    harfbuzz
    freetype
    fontconfig
    icu
    libxcb # xcb xcb-composite xcb-xfixes xcb-shape xcb-sync
    pam
    xwayland # /usr/bin/Xwayland
    libffi # wayland-server.pc lists libffi in Requires.private
  ];

  # include(CTest) turns BUILD_TESTING on; the tests drive real surfaces and
  # need a running compositor, not just the sandbox.
  cmakeFlags = [ "-DBUILD_TESTING=OFF" ];

  meta = {
    description = "Wayland compositor of the Cutefish desktop";
    homepage = "https://github.com/cutefishos/cutefish-compositor";
    license = with lib.licenses; [ bsd3 mit asl20 ];
    mainProgram = "cutefish-compositor";
    platforms = lib.platforms.linux;
    maintainers = with lib.maintainers; [ wineee ];
  };
})
