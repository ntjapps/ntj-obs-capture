#!/bin/bash
# Installs the Linux packages from dist/ into fresh containers and starts the real OBS with them, without a screen (Xvfb):
#   1. the OBS that the OBS project publishes for Ubuntu 26.04 (the version in docker/build-windows.sh)
#   2. the OBS of Ubuntu 26.04 itself
# each with the .deb, then with the .tar.gz in the user's own folder. OBS's logs and pictures: dist/linux-proof/.
# Needs Docker and dist/ from `./build.sh linux`. The same file is in all NTJ plugins.
set -euo pipefail

root=$(cd "$(dirname "$0")/../.." && pwd)
if [ "${1:-}" != inside ]; then
  image=$(sed -n 's/^linux_image=//p' "$root/build.sh")
  docker image inspect "$image" >/dev/null || { echo "no image $image: run ./build.sh linux first"; exit 1; }
  mkdir -p "$root/dist/linux-proof" "$root/.cache"
  for obs in project ubuntu; do
    docker run --rm --memory=3g --memory-swap=3g --cpus=4 --shm-size=512m \
      -v "$root:/src:ro" -v "$root/dist:/out" -v "$root/.cache:/cache" "$image" bash /src/packaging/linux/try-in-obs.sh inside "$obs"
  done
  exit
fi

# ---- in the container
obs=$2
export DEBIAN_FRONTEND=noninteractive
DEB_SHA256=5056f517efafcf720047fb3848e5c04398ddbd9caea548f5e2024ed32c97689a # OBS-Studio-<version>-Ubuntu-26.04-x86_64.deb
name=$(sed -n 's/^project(\([A-Za-z0-9_-]*\) VERSION .*/\1/p' /src/CMakeLists.txt)
version=$(sed -n 's/^project([A-Za-z0-9_-]* VERSION \([0-9.]*\).*/\1/p' /src/CMakeLists.txt)
package="/out/$name-$version-linux-x86_64"
proof=/out/linux-proof/$obs
rm -rf "$proof" && mkdir -p "$proof"

driver=
if [ -f /src/src/dock/panel/CMakeLists.txt ]; then
  echo "== the test module"
  cmake -S /src/src/dock/panel -B /tmp/driver -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_CXX_FLAGS=-Werror \
    -DNTJ_PANEL_NAME="$name-panel" -DNTJ_PANEL_TRY_DRIVER=ON >/dev/null
  cmake --build /tmp/driver --target obs_driver -j2
  driver=/tmp/driver/obs_driver.so
fi

apt-get update -qq
apt-get install -y -qq curl >/tmp/apt.log 2>&1 || { tail -30 /tmp/apt.log; exit 1; }
if [ "$obs" = project ]; then
  obs_version=$(sed -n 's/^OBS_VERSION=//p' /src/docker/build-windows.sh)
  file=/cache/obs-linux/obs-studio.deb
  mkdir -p "$(dirname "$file")"
  if ! echo "$DEB_SHA256  $file" | sha256sum -c --quiet - 2>/dev/null; then
    curl --fail --location --silent --show-error --max-time 540 --retry 2 --retry-delay 5 --retry-all-errors -o "$file" \
      "https://github.com/obsproject/obs-studio/releases/download/$obs_version/OBS-Studio-$obs_version-Ubuntu-26.04-x86_64.deb"
    echo "$DEB_SHA256  $file" | sha256sum -c -
  fi
  echo "== the OBS $obs_version of the OBS project takes the place of Ubuntu's"
  apt-get install -y -qq "$file" >/tmp/apt.log 2>&1 || { tail -30 /tmp/apt.log; exit 1; }
fi
echo "== $(dpkg-query -W obs-studio), $(command -v obs)"

useradd --create-home tester
home=/home/tester
chown -R tester "$proof"

try() { # how: deb or tar; runs
  rm -rf "$home/.config" "$home/.local"
  local plugins="$home/.config/obs-studio/plugins"
  mkdir -p "$plugins"
  if [ "$1" = deb ]; then
    apt-get install -y -qq "$package.deb" >/tmp/apt.log 2>&1 || { tail -30 /tmp/apt.log; exit 1; }
    dpkg-query -W "$name"
  else
    apt-get remove -y -qq "$name" >/tmp/apt.log 2>&1 || { tail -30 /tmp/apt.log; exit 1; }
    if find /usr -name "$name*" | grep .; then echo "FAIL: removing the .deb leaves files behind"; exit 1; fi
    tar -xzf "$package.tar.gz" -C "$plugins"
  fi
  local options=(--no-driver)
  if [ -n "$driver" ]; then
    mkdir -p "$plugins/obs_driver/bin/64bit"
    cp "$driver" "$plugins/obs_driver/bin/64bit/"
    options=(--runs "$2")
  fi
  chown -R tester "$home/.config"
  mkdir -p /tmp/runtime && chown tester /tmp/runtime && chmod 700 /tmp/runtime
  setpriv --reuid tester --regid tester --init-groups env -i HOME="$home" USER=tester PATH=/usr/local/bin:/usr/bin:/bin LANG=C.UTF-8 \
    XDG_RUNTIME_DIR=/tmp/runtime QT_QPA_PLATFORM=xcb XDG_SESSION_TYPE=x11 LIBGL_ALWAYS_SOFTWARE=1 PYTHONDONTWRITEBYTECODE=1 \
    xvfb-run -a -s "-screen 0 1600x1000x24" \
    python3 /src/packaging/try_in_obs.py --obs "$(command -v obs)" --config "$home/.config/obs-studio" --out "$proof/$1" "${options[@]}"
}

echo "== $obs: the .deb"
try deb 2
echo "== $obs: the .tar.gz in the user's own folder"
try tar 1
