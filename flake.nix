{
  description = "M5StickC Plus2 dictation bridge and OTA uploader";

  inputs.nixpkgs.url = "github:NixOS/nixpkgs/nixos-unstable";

  outputs = { self, nixpkgs }:
    let
      lib = nixpkgs.lib;
      systems = [ "x86_64-linux" "aarch64-linux" ];
      forAllSystems = f: lib.genAttrs systems (system: f nixpkgs.legacyPackages.${system});
    in {
      packages = forAllSystems (pkgs:
        let
          bridge = pkgs.rustPlatform.buildRustPackage {
            pname = "stickc2-dictation-bridge";
            version = "0.1.0";
            src = lib.cleanSource ./bridge;
            cargoLock.lockFile = ./bridge/Cargo.lock;
            meta = {
              description = "Bridge M5StickC F13 to Vocalinux hold-to-talk and forward other keys";
              mainProgram = "stickc2-dictation-bridge";
            };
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

          review = pkgs.stdenvNoCC.mkDerivation {
            pname = "stickc2-review";
            version = "0.1.0";
            src = lib.cleanSource ./review;
            nativeBuildInputs = [
              pkgs.wrapGAppsHook3
              pkgs.gobject-introspection
              pkgs.gtk3
            ];
            buildInputs = [
              (pkgs.python3.withPackages (ps: [ ps.pygobject3 ]))
              pkgs.gtk3
              pkgs.gdk-pixbuf
              pkgs.pango
              pkgs.at-spi2-core
              pkgs.wayland
              pkgs.glib
            ];
            installPhase = ''
              runHook preInstall
              install -Dm755 stickc2_review.py "$out/bin/stickc2-review"
              runHook postInstall
            '';
            meta.mainProgram = "stickc2-review";
          };
        in {
          inherit bridge ota review;
          default = bridge;
        });

      nixosModules.default = { config, lib, pkgs, ... }:
        let
          cfg = config.services.stickc2-dictation;
          review = self.packages.${pkgs.stdenv.hostPlatform.system}.review;
        in {
          options.services.stickc2-dictation = {
            enable = lib.mkEnableOption "M5StickC Plus2 dictation desktop bridge";
            user = lib.mkOption {
              type = lib.types.str;
              default = "botmain";
              description = "User whose desktop session owns Vocalinux and the input devices.";
            };
            package = lib.mkOption {
              type = lib.types.package;
              default = self.packages.${pkgs.stdenv.hostPlatform.system}.bridge;
              defaultText = lib.literalExpression "stickc2-dictation.packages.${pkgs.stdenv.hostPlatform.system}.bridge";
              description = "The Rust bridge package to run.";
            };
          };

          config = lib.mkIf cfg.enable {
            hardware.uinput.enable = lib.mkDefault true;

            systemd.services.stickc2-dictation = {
              description = "StickC2 dictation and key bridge";
              wantedBy = [ "multi-user.target" ];
              after = [ "bluetooth.service" ];
              environment = {
                STICKC2_REVIEW_BIN = lib.getExe review;
              };
              path = [ pkgs.glib review pkgs.wl-clipboard pkgs.ydotool ];
              serviceConfig = {
                Type = "simple";
                User = cfg.user;
                SupplementaryGroups = [ "input" "uinput" ];
                ExecStart = lib.getExe cfg.package;
                Restart = "on-failure";
                RestartSec = 2;
              };
            };
          };
        };
    };
}
