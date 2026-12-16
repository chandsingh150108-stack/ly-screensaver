{
  lib,
  stdenv,
  pkg-config,
  wayland-scanner,
  pam,
  zlib,
  libX11,
  wayland,
  wayland-protocols,
  libxkbcommon,
  enableX11 ? true,
  enableWayland ? true,
}:

stdenv.mkDerivation (finalAttrs: {
  pname = "ly-screensaver";
  version = "0.5.0";

  src = lib.cleanSource ../.;

  nativeBuildInputs = [ pkg-config ]
    ++ lib.optionals enableWayland [ wayland-scanner ];

  buildInputs = [ pam zlib ]
    ++ lib.optionals enableX11 [ libX11 ]
    ++ lib.optionals enableWayland [
      wayland
      wayland-protocols
      libxkbcommon
    ];

  makeFlags = [
    "X11=${if enableX11 then "1" else "0"}"
    "WAYLAND=${if enableWayland then "1" else "0"}"
  ];

  # Avoid stale host build artifacts when building from a dirty checkout.
  preBuild = ''
    make clean
  '';

  # Install explicitly: the Makefile's install target also writes PAM
  # config to a system path, which belongs to the NixOS module instead.
  installPhase = ''
    runHook preInstall
    install -Dm755 ly-screensaver "$out/bin/ly-screensaver"
    install -Dm644 data/ly-screensaver.pam "$out/etc/pam.d/ly-screensaver"
    runHook postInstall
  '';

  doCheck = false;

  meta = {
    description = "Minimal ly-inspired TUI screen locker";
    homepage = "https://github.com/chandsingh150108-stack/ly-screensaver";
    license = lib.licenses.gpl2Only;
    platforms = lib.platforms.linux;
    mainProgram = "ly-screensaver";
  };
})
