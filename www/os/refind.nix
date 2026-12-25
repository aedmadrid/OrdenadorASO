{ fetchurl, stdenv, unzip }:

# rEFInd 0.14.2 (última versión estable). Nixpkgs eliminó el paquete y el
# módulo de NixOS, así que ASOLinux trae aquí el binario oficial para UEFI
# x86_64 y lo instala en la ESP desde aso-refind.nix.
stdenv.mkDerivation rec {
  pname = "refind-bin";
  version = "0.14.2";

  src = fetchurl {
    url = "https://downloads.sourceforge.net/project/refind/${version}/refind-bin-${version}.zip";
    hash = "sha256-QQx4KMT+wvIXm9lWBzUiQVgx0nwAQWOBuPcRU8GQoxE=";
  };

  nativeBuildInputs = [ unzip ];

  unpackPhase = ''
    unzip -q "$src"
  '';

  sourceRoot = "refind-bin-${version}";

  installPhase = ''
    mkdir -p "$out"
    cp -r refind/. "$out/"
    # Normalizar propietario/permisos del ZIP para que Nix acepte la salida.
    chmod -R u+rwX,go+rX,go-w "$out"
  '';

  meta = {
    description = "rEFInd UEFI boot manager (binario oficial x86_64)";
    homepage = "https://www.rodsbooks.com/refind/";
    license = "GPL-3.0-or-later";
    platforms = [ "x86_64-linux" ];
  };
}
