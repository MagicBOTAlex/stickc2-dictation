#!/usr/bin/env bash
# Build the bridge and install/enable it as a systemd user service.
# No root is needed: the user is in the "input" group and Vocalinux is a
# per-user D-Bus service.
set -euo pipefail

project_dir="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
data_home="${XDG_DATA_HOME:-$HOME/.local/share}"
config_home="${XDG_CONFIG_HOME:-$HOME/.config}"
out_link="$data_home/stickc2-dictation/bridge"
unit_dir="$config_home/systemd/user"

mkdir -p "$(dirname "$out_link")" "$unit_dir"
nix build "path:$project_dir#bridge" -o "$out_link"
ln -sfn "$project_dir/desktop/stickc2-dictation.service" \
    "$unit_dir/stickc2-dictation.service"

systemctl --user daemon-reload
systemctl --user enable --now stickc2-dictation.service
systemctl --user --no-pager --lines=0 status stickc2-dictation.service | head -12
