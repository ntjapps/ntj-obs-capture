#!/bin/bash
# Installs dist/<plugin>-<version>-macos-universal.pkg for the user who runs this and starts the real OBS with it, twice.
# For a build machine that is thrown away: it writes to the OBS settings of this user. It stops when there are some already.
# OBS's logs and pictures: dist/macos-proof/. The same file is in all NTJ plugins.
set -euo pipefail

root=$(cd "$(dirname "$0")/../.." && pwd)
name=$(sed -n 's/^project(\([A-Za-z0-9_-]*\) VERSION .*/\1/p' "$root/CMakeLists.txt")
version=$(sed -n 's/^project([A-Za-z0-9_-]* VERSION \([0-9.]*\).*/\1/p' "$root/CMakeLists.txt")
obs_version=$(sed -n 's/^OBS_VERSION=//p' "$root/docker/build-windows.sh")
case $(uname -m) in
  arm64) kind=Apple pin=APPLE_SHA256 ;;
  *) kind=Intel pin=INTEL_SHA256 ;;
esac
sha=$(sed -n "s/^$pin=\([0-9a-f]*\).*/\1/p" "$root/packaging/macos/build.sh")
config="$HOME/Library/Application Support/obs-studio"
[ ! -e "$config" ] || { echo "FAIL: $config exists; this is only for a machine without OBS settings"; exit 1; }
work=$(mktemp -d "${RUNNER_TEMP:-/tmp}/ntj-try.XXXXXX")
sw_vers

echo "== OBS $obs_version ($kind)"
curl --fail --location --silent --show-error --max-time 900 --retry 3 --retry-delay 5 --retry-all-errors -o "$work/obs.dmg" \
  "https://github.com/obsproject/obs-studio/releases/download/$obs_version/OBS-Studio-$obs_version-macOS-$kind.dmg"
echo "$sha  $work/obs.dmg" | shasum -a 256 -c -
mkdir "$work/dmg"
hdiutil attach -quiet -nobrowse -readonly -mountpoint "$work/dmg" "$work/obs.dmg"
app=$(find "$work/dmg" -maxdepth 2 -name OBS.app -type d | head -1)
ditto "$app" "$work/OBS.app"
hdiutil detach -quiet "$work/dmg"

echo "== the package"
pkg="$root/dist/$name-$version-macos-universal.pkg"
# what macOS says about a package without a certificate when it comes from the internet (the README tells what to do then)
spctl --assess --type install --verbose=2 "$pkg" 2>&1 || true
installer -pkg "$pkg" -target CurrentUserHomeDirectory
plugin="$config/plugins/$name.plugin"
find "$plugin" -type f
codesign --verify --strict --verbose=2 "$plugin"
if xattr -r "$plugin" | grep com.apple.quarantine; then echo "FAIL: the installed plugin is in quarantine"; exit 1; fi

options=(--no-driver)
if [ -f "$root/dist/try/obs_driver" ]; then
  mkdir -p "$config/plugins/obs_driver.plugin/Contents/MacOS"
  cp "$root/dist/try/obs_driver" "$config/plugins/obs_driver.plugin/Contents/MacOS/obs_driver"
  chmod 755 "$config/plugins/obs_driver.plugin/Contents/MacOS/obs_driver"
  options=(--runs 2)
fi
python3 "$root/packaging/try_in_obs.py" --obs "$work/OBS.app/Contents/MacOS/OBS" --config "$config" \
  --out "$root/dist/macos-proof" "${options[@]}"
