{ self }:
{ config, lib, pkgs, ... }:

let
  cfg = config.programs.ly-screensaver;
  system = pkgs.stdenv.hostPlatform.system;
in
{
  options.programs.ly-screensaver = {
    enable = lib.mkEnableOption "ly-screensaver, a minimal ly-inspired TUI screen locker";

    package = lib.mkOption {
      type = lib.types.package;
      default = self.packages.${system}.default;
      defaultText = lib.literalExpression "ly-screensaver flake package";
      description = "The ly-screensaver package to install.";
    };

    configurePam = lib.mkOption {
      type = lib.types.bool;
      default = true;
      description = ''
        Install /etc/pam.d/ly-screensaver using the login PAM stack.
        Disable only if you manage that PAM service yourself.
      '';
    };
  };

  config = lib.mkMerge [
    (lib.mkIf cfg.enable {
      environment.systemPackages = [ cfg.package ];
    })
    (lib.mkIf (cfg.enable && cfg.configurePam) {
      security.pam.services."ly-screensaver".text = ''
        auth include login
        account include login
      '';
    })
  ];
}
