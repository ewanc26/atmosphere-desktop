# flake.nix — Nix dev shell for atmosphere-desktop.
#
# The C toolchain (Meson, GLib, json-glib, GdkPixbuf, libsecret and GTK 4), so
# `make check` builds and runs the C tests, and the keyring, post window and
# search code can be tried. A real desktop still supplies AccountsService, a
# keyring and a notification server.

{
  description = "atmosphere-desktop — AT Protocol on the Linux desktop";

  inputs.nixpkgs.url = "github:NixOS/nixpkgs/nixos-25.11";

  outputs = { self, nixpkgs }:
    let
      systems = [ "x86_64-linux" "aarch64-linux" ];
      forAllSystems = nixpkgs.lib.genAttrs systems;
    in {
      devShells = forAllSystems (system:
        let pkgs = nixpkgs.legacyPackages.${system}; in
        {
          default = pkgs.mkShell {
            packages = with pkgs; [
              meson
              ninja
              gettext
              glib
              json-glib
              gdk-pixbuf
              libsecret
              gtk4
              gnumake
              # To build libwolfram, which the app and its tests require.
              cmake
              pkg-config
              curl
              openssl
            ];

            shellHook = ''
              echo "atmosphere-desktop dev shell ready (C, Meson)"
              echo "Build libwolfram (README, Install) and set ATMOSPHERE_WOLFRAM_LIB."
            '';
          };
        }
      );

      # Code formatting via nixfmt
      formatter = forAllSystems (system: nixpkgs.legacyPackages.${system}.nixfmt-rfc-style);
    };
}
