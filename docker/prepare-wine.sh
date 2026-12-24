#!/bin/bash
# Runs inside a fresh ubuntu container: installs Wine, to try the Windows installer on Linux.
set -euo pipefail
export DEBIAN_FRONTEND=noninteractive
apt-get update -qq
apt-get install -y --no-install-recommends wine wine64
apt-get clean
rm -rf /var/lib/apt/lists/*
