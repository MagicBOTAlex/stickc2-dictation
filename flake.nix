{
  description = "M5StickC Plus2 hold-to-talk desktop bridge";

  inputs.nixpkgs.url = "github:NixOS/nixpkgs/nixos-unstable";

  outputs = { self, nixpkgs }:
    let
      systems = [ "x86_64-linux" "aarch64-linux" ];
      forAllSystems = f: nixpkgs.lib.genAttrs systems (system: f nixpkgs.legacyPackages.${system});
    in {
      packages = forAllSystems (pkgs:
        let
          bridge = pkgs.writeShellApplication {
            name = "stickc2-bridge";
            runtimeInputs = [
              (pkgs.python3.withPackages (ps: [ ps.evdev ]))
              pkgs.glib
            ];
            text = ''
              exec python ${./desktop/stickc2_bridge.py} "$@"
            '';
          };
          ota = pkgs.writeShellApplication {
            name = "stickc2-ota";
            runtimeInputs = [
              (pkgs.python3.withPackages (ps: [ ps.bleak ]))
            ];
            text = ''
              exec python ${./tools/ota_ble.py} "$@"
            '';
          };
        in {
          inherit bridge ota;
          default = bridge;
        });
    };
}
