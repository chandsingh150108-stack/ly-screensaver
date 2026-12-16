{
  description = "ly-screensaver - minimal ly-inspired TUI screen locker";

  inputs = {
    nixpkgs.url = "github:NixOS/nixpkgs/nixos-unstable";
  };

  outputs = { self, nixpkgs }:
    let
      systems = [ "x86_64-linux" "aarch64-linux" ];
      forAllSystems = f:
        nixpkgs.lib.genAttrs systems
          (system: f (import nixpkgs { inherit system; }) system);
    in
    {
      packages = forAllSystems (pkgs: _system:
        let
          pkg = pkgs.callPackage ./nix/package.nix { };
        in
        {
          ly-screensaver = pkg;
          default = pkg;
        });

      apps = forAllSystems (_pkgs: system: {
        default = {
          type = "app";
          program = "${self.packages.${system}.default}/bin/ly-screensaver";
        };
      });

      overlays.default = final: _prev: {
        ly-screensaver = final.callPackage ./nix/package.nix { };
      };

      nixosModules.default = import ./nix/module.nix { inherit self; };
      nixosModules.ly-screensaver = self.nixosModules.default;
    };
}
