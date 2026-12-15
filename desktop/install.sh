#!/usr/bin/env bash
# Build the bridge and OTA uploader, and install/enable the bridge as a
# systemd user service. No root is needed: the user is in the "input" group
# and Vocalinux is a per-user D-Bus service.
set -euo pipefail

project_dir="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
data_home="${XDG_DATA_HOME:-$HOME/.local/share}"
config_home="${XDG_CONFIG_HOME:-$HOME/.config}"
install_dir="$data_home/stickc2-dictation"
unit_dir="$config_home/systemd/user"
bin_dir="$HOME/.local/bin"

mkdir -p "$install_dir" "$unit_dir" "$bin_dir"
nix build "path:$project_dir#bridge" -o "$install_dir/bridge"
nix build "path:$project_dir#ota" -o "$install_dir/ota"
ln -sfn "$install_dir/ota/bin/stickc2-ota" "$bin_dir/stickc2-ota"
ln -sfn "$project_dir/desktop/stickc2-dictation.service" \
    "$unit_dir/stickc2-dictation.service"

systemctl --user daemon-reload
systemctl --user enable stickc2-dictation.service
# enable --now does not replace an already-running process after a rebuild.
systemctl --user restart stickc2-dictation.service
systemctl --user --no-pager --lines=0 status stickc2-dictation.service | head -12
