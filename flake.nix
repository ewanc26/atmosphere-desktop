# flake.nix — Nix dev shell for atproto-user-sync.
#
# Python 3 with PyGObject and GdkPixbuf, so `make check` runs the image tests
# too. Syncing a real account still needs the system's AccountsService.

{
  description = "atproto-user-sync — sync a Linux account's name and picture from an AT Protocol profile";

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
              gnumake
            ];

            shellHook = ''
              echo "atproto-user-sync dev shell ready (Python 3 + PyGObject)"
            '';
          };
        }
      );

      # Code formatting via nixfmt
      formatter = forAllSystems (system: nixpkgs.legacyPackages.${system}.nixfmt-rfc-style);
    };
}
