#!/bin/bash
# Linux tests and Windows build, both in capped Docker containers.
# Nothing is installed on this machine. Result: dist/
#
#   ./build.sh            everything
#   ./build.sh linux      Linux build, unit tests, integration test, the .deb and the .tar.gz
#   ./build.sh windows    Windows x64 DLL and installer; the installer is tried in Wine. The side panel is built on a
#                         Windows machine (src/dock/panel/build-panel.ps1) and taken from dist/panel/;
#                         NTJ_WITHOUT_PANEL=1 makes an installer without it
#
# Needs Docker and network access (Ubuntu packages, OBS release files from GitHub).
set -euo pipefail

root=$(cd "$(dirname "$0")" && pwd)
what=${1:-all}
base_image=ubuntu:26.04
linux_image=ntj-obs-linux:2
windows_image=ntj-obs-windows:1
wine_image=ntj-obs-wine:1
caps=(--memory=1500m --memory-swap=1500m --cpus="${NTJ_CPUS:-2}")

need_room() {
  local avail
  avail=$(awk '/MemAvailable/ {print int($2/1024)}' /proc/meminfo)
  if [ "$avail" -lt 2500 ]; then
    echo "Only ${avail} MB of memory is free, 2500 MB are needed. Try again later." >&2
    exit 1
  fi
  if docker ps --format '{{.Image}}' | grep -q 'flutter-cli'; then
    echo "A flutter-cli container is running. Wait until it has finished." >&2
    exit 1
  fi
}

prepare() { # image script
  local image=$1 script=$2
  if docker image inspect "$image" >/dev/null 2>&1; then
    return
  fi
  need_room
  echo "== preparing image $image"
  local name=ntj-obs-prepare-$$
  docker run --name "$name" "${caps[@]}" -v "$root/docker:/prep:ro" "$base_image" bash "/prep/$script"
  docker commit "$name" "$image" >/dev/null
  docker rm "$name" >/dev/null
}

mkdir -p "$root/dist" "$root/.cache"

if [ "$what" = all ] || [ "$what" = linux ]; then
  prepare "$linux_image" prepare-linux.sh
  need_room
  rm -rf "$root/dist/linux" "$root"/dist/*-linux-x86_64.*
  docker run --rm "${caps[@]}" -e NTJ_SKIP_TAP="${NTJ_SKIP_TAP:-}" -e NTJ_CPUS="${NTJ_CPUS:-2}" -e NTJ_QUICK="${NTJ_QUICK:-}" \
    -v "$root:/src:ro" -v "$root/dist:/out" \
    "$linux_image" bash /src/docker/build-linux.sh
fi

if [ "$what" = all ] || [ "$what" = windows ]; then
  prepare "$windows_image" prepare-windows.sh
  need_room
  rm -rf "$root/dist/windows" "$root"/dist/*-installer.exe
  docker run --rm "${caps[@]}" -e NTJ_WITHOUT_PANEL \
    -v "$root:/src:ro" -v "$root/.cache:/cache" -v "$root/dist:/out" \
    "$windows_image" bash /src/docker/build-windows.sh
  prepare "$wine_image" prepare-wine.sh
  need_room
  docker run --rm --network=none "${caps[@]}" \
    -v "$root:/src:ro" -v "$root/dist:/out:ro" \
    "$wine_image" bash /src/docker/test-installer.sh
  (cd "$root/dist/windows" && python3 -I -m zipfile -c ../ntj-obs-capture-windows-x64.zip ntj-obs-capture)
fi

echo "== done, see $root/dist"
