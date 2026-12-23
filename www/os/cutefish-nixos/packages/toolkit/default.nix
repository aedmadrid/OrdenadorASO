{
  stdenv,
  lib,
  fetchFromGitHub,
  cmake,
  pkg-config,
  gettext,
  binutils,
  wayland,
  wayland-protocols,
  wayland-scanner,
  libglvnd,
  fontconfig,
  libxkbcommon,
  systemd,
  icu,
  libpng,
  libwebp,
  libtiff,
  libheif,
  libjxl,
  freetype,
  harfbuzz,
  expat,
  zlib,
  libjpeg,
  cutefish-skia,
}:

stdenv.mkDerivation (finalAttrs: {
  pname = "cutefish-toolkit";
  version = "1.0-unstable-2026-11-15";

  src = fetchFromGitHub {
    owner = "cutefishos";
    repo = "cutefish-toolkit";
    rev = "41782083b6926416645bbfd10d426816c24a7eae";
    hash = "sha256-Qw3wlIoodLMs3PTxheqmRMScqx8ukdQe3zsgwUR3qSo=";
  };

  patches = [
    ./toolkit-use-packaged-skia.patch
    # Read the data/config/executable search paths from XDG_* and PATH
    # instead of the hardcoded FHS directories (application menu, MIME
    # database, icon themes, desktop entry TryExec).
    ./toolkit-xdg-paths.patch
  ];

  nativeBuildInputs = [
  cmake
  pkg-config
  gettext # msgfmt, looked up with find_program: without it po/*.po are skipped
  wayland-scanner
  binutils # CMAKE_OBJDUMP, used to read the JPEG XL SONAME
];

  buildInputs = [
    wayland
    wayland-protocols
    libglvnd
    fontconfig
    libxkbcommon
    systemd
    icu
    libpng
    libwebp
    libtiff
    libheif
    libjxl
    # Skia's own dependencies; the static libraries do not carry them.
    freetype
    harfbuzz
    expat
    zlib
    libjpeg
  ];

  # Todos los paquetes de Cutefish instalan sus catálogos .mo en su propio
  # $out/share/locale, pero el toolkit compilaba CUTEFISH_LOCALE_DIR apuntando
  # solo a su store path (por eso solo se traducían sus propios textos). En
  # NixOS se fusionan todos en /run/current-system/sw/share/locale.
  postPatch = ''
    substituteInPlace src/base/CMakeLists.txt \
      --replace-fail 'CUTEFISH_LOCALE_DIR="''${CMAKE_INSTALL_FULL_LOCALEDIR}"' \
        'CUTEFISH_LOCALE_DIR="/run/current-system/sw/share/locale"'
  '';

  cmakeFlags = [ "-DCUTEFISH_SKIA=${cutefish-skia}" ];

  meta = {
    description = "UI toolkit of the Cutefish desktop";
    homepage = "https://github.com/cutefishos/cutefish-toolkit";
    license = lib.licenses.bsd3;
    platforms = lib.platforms.linux;
    maintainers = with lib.maintainers; [ wineee ];
  };
})
