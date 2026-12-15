# flake.nix — Nix dev shell for atmosphere-desktop.
#
# Python 3 with PyGObject, GdkPixbuf, libsecret and GTK 4, so `make check`
# runs the image tests and the keyring, post window and search code can be
# tried. A real desktop still supplies AccountsService, a keyring and a
# notification server.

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
              (python3.withPackages (ps: [ ps.pygobject3 ]))
              gobject-introspection
              gdk-pixbuf
              libsecret
              gtk4
              gnumake
            ];

            shellHook = ''
              echo "atmosphere-desktop dev shell ready (Python 3 + PyGObject)"
            '';
          };
        }
      );

      # Code formatting via nixfmt
      formatter = forAllSystems (system: nixpkgs.legacyPackages.${system}.nixfmt-rfc-style);
    };
}
