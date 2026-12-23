{
  description = "ASOLinux — NixOS con Cutefish (Wayland) y login QR de VerificASO";

  inputs = {
    # Rama inestable con parches de seguridad diarios (Cutefish 2026 necesita
    # Qt >= 6.11 y nixos-25.11 trae Qt 6.10). `aso-update` actualiza el lock a
    # diario. El módulo de Cutefish está vendorizado en ./cutefish-nixos para
    # poder parchear las traducciones y no depender de un flake de terceros.
    nixpkgs.url = "github:NixOS/nixpkgs/nixos-unstable";
  };

  outputs = { self, nixpkgs, ... }:
    let
      cutefishModule =
        { config, lib, pkgs, ... }:
        {
          nixpkgs.overlays = [
            (final: prev: {
              cutefish = import ./cutefish-nixos/packages { pkgs = final; };
            })
          ];

          imports = [
            ./cutefish-nixos/nixos-modules/cutefish.nix
            ./cutefish-nixos/nixos-modules/dm.nix
            ./cutefish-nixos/nixos-modules/artwork.nix
          ];
        };
    in
    {
      nixosConfigurations.asolinux = nixpkgs.lib.nixosSystem {
        system = "x86_64-linux";
        modules = [
          cutefishModule
          ./configuration.nix
        ];
      };
    };
}
