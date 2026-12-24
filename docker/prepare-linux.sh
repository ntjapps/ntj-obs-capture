#!/bin/bash
# Runs inside a fresh ubuntu container: installs what the Linux build and tests need.
set -euo pipefail
export DEBIAN_FRONTEND=noninteractive
apt-get update -qq
apt-get install -y --no-install-recommends \
  build-essential cmake ninja-build pkg-config ca-certificates \
  libobs-dev obs-studio \
  python3 xvfb xauth libgl1-mesa-dri libegl-mesa0 libglx-mesa0 ffmpeg
apt-get clean
rm -rf /var/lib/apt/lists/*
