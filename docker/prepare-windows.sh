#!/bin/bash
# Runs inside a fresh ubuntu container: installs the cross compiler and tools.
set -euo pipefail
export DEBIAN_FRONTEND=noninteractive
apt-get update -qq
apt-get install -y --no-install-recommends \
  g++-mingw-w64-x86-64-posix binutils-mingw-w64-x86-64 mingw-w64-tools \
  nsis cmake ninja-build curl ca-certificates unzip python3
apt-get clean
rm -rf /var/lib/apt/lists/*
