#!/bin/bash

# NUC Display Dashboard Installation Script
# This script installs dependencies, sets up permissions, builds the app, and installs the service.

set -e

REPO_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$REPO_ROOT"

USER_VAL=${SUDO_USER:-$(whoami)}
UID_VAL=$(id -u "$USER_VAL")

echo "--- 1. Installing System Dependencies ---"
sudo apt-get update
sudo apt-get install -y \
    libavcodec-dev libavformat-dev libavutil-dev libswscale-dev libswresample-dev \
    libva-dev libdrm-dev libgbm-dev libegl1-mesa-dev libgles2-mesa-dev \
    libasound2-dev libfreetype6-dev libharfbuzz-dev \
    libjpeg-dev libpng-dev libcurl4-openssl-dev \
    curl cmake g++ pkg-config build-essential git

echo "--- 2. Setting Up User Permissions ---"
# Add target user to hardware access groups
sudo usermod -aG video,render,audio,plugdev,input "$USER_VAL"

echo "--- 3. Building the Application (Release) ---"
cmake -S "$REPO_ROOT" -B "$REPO_ROOT/build" -DCMAKE_BUILD_TYPE=Release
cmake --build "$REPO_ROOT/build" -j"$(nproc)"

echo "--- 4. Installing Systemd Service ---"
WORKDIR_VAL="$REPO_ROOT"
# Try to find the first ALSA card
ALSA_CARD_VAL=$(aplay -l 2>/dev/null | grep "^card" | head -n 1 | cut -d" " -f2 | cut -d":" -f1 || true)
if [ -z "$ALSA_CARD_VAL" ]; then
    ALSA_CARD_VAL="0"
fi

echo "Detected Configuration:"
echo "  User: $USER_VAL"
echo "  WorkDir: $WORKDIR_VAL"
echo "  UID: $UID_VAL"
echo "  ALSA Card: $ALSA_CARD_VAL"

# Generate resolved service file
sed -e "s|@USER@|$USER_VAL|g" \
    -e "s|@WORKDIR@|$WORKDIR_VAL|g" \
    -e "s|@UID@|$UID_VAL|g" \
    -e "s|@ALSA_CARD@|$ALSA_CARD_VAL|g" \
    "$REPO_ROOT/nuc_display.service" > "$REPO_ROOT/nuc_display.service.resolved"

sudo cp "$REPO_ROOT/nuc_display.service.resolved" /etc/systemd/system/nuc_display.service
sudo systemctl daemon-reload
sudo systemctl enable nuc_display

echo "--- Installation Complete! ---"
echo "Note: You may need to logout and login again for group changes to take effect."
echo "To start the application now, run: sudo systemctl start nuc_display"
echo "To check the logs, run: journalctl -u nuc_display -f"
