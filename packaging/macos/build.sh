#!/bin/bash
# Builds the plugin for macOS, for Apple Silicon and Intel in one file each, runs the unit tests and makes the package:
#   dist/<plugin>-<version>-macos-universal.pkg
# Runs on a Mac with Xcode's command line tools, CMake and Ninja. Nothing is installed; everything is in a new temporary folder.
#
# It builds against the OBS version that the Windows plugin is built for (docker/build-windows.sh): the headers of its source
# release, libobs and the frontend API out of its two macOS apps, and the Qt and the headers of obs-deps that it was built with.
# Each download is checked against a pinned SHA-256. Nothing of OBS or Qt is in the result.
# The same file is in all NTJ plugins; what differs is in packaging/plugin.env and CMakeLists.txt.
set -euo pipefail

root=$(cd "$(dirname "$0")/../.." && pwd)
pin() { sed -n "s/^$1=//p" "$root/docker/build-windows.sh"; }
OBS_VERSION=$(pin OBS_VERSION)
SRC_SHA256=$(pin SRC_SHA256)
APPLE_SHA256=92212873b6f84c54285203cac3f846590ac00dfad76b312cf266100ff5edf0c8 # OBS-Studio-<version>-macOS-Apple.dmg
INTEL_SHA256=45269723d1265563524cb3d635fe090a0b0e1104e3a2eb02ee5355bd16742903 # OBS-Studio-<version>-macOS-Intel.dmg
# CMakePresets.json of this OBS version
DEPS_DATE=2026-10-23
DEPS_SHA256=6ded92c5d97f1d1b5effa07be13cc9f539826aa9c65013a15872328e39acffbf
QT_SHA256=b216560cea8497207f9fc350c713716fb84aec6b973bb0ff8ac6add7734abad5
export MACOSX_DEPLOYMENT_TARGET=13.0 # as OBS

name=$(sed -n 's/^project(\([A-Za-z0-9_-]*\) VERSION .*/\1/p' "$root/CMakeLists.txt")
version=$(sed -n 's/^project([A-Za-z0-9_-]* VERSION \([0-9.]*\).*/\1/p' "$root/CMakeLists.txt")
# shellcheck source=/dev/null
. "$root/packaging/plugin.env"
work=$(mktemp -d "${RUNNER_TEMP:-/tmp}/ntj-macos.XXXXXX")
out="$root/dist"
mkdir -p "$out"
sw_vers
xcodebuild -version 2>/dev/null || xcrun --show-sdk-version

fetch() { # url sha256 file
  curl --fail --location --silent --show-error --max-time 900 --retry 3 --retry-delay 5 --retry-all-errors -o "$3" "$1"
  echo "$2  $3" | shasum -a 256 -c -
}
obs_url="https://github.com/obsproject/obs-studio/releases/download/$OBS_VERSION/OBS-Studio-$OBS_VERSION"
deps_url="https://github.com/obsproject/obs-deps/releases/download/$DEPS_DATE/macos-deps"
echo "== OBS $OBS_VERSION, obs-deps $DEPS_DATE"
fetch "$obs_url-Sources.tar.gz" "$SRC_SHA256" "$work/src.tar.gz"
fetch "$obs_url-macOS-Apple.dmg" "$APPLE_SHA256" "$work/arm64.dmg"
fetch "$obs_url-macOS-Intel.dmg" "$INTEL_SHA256" "$work/x86_64.dmg"
fetch "$deps_url-$DEPS_DATE-universal.tar.xz" "$DEPS_SHA256" "$work/deps.tar.xz"
fetch "$deps_url-qt6-$DEPS_DATE-universal.tar.xz" "$QT_SHA256" "$work/qt.tar.xz"

mkdir "$work/src" "$work/deps" "$work/qt" "$work/lib" "$work/gen"
tar -xzf "$work/src.tar.gz" -C "$work/src" --strip-components 1
tar -xJf "$work/deps.tar.xz" -C "$work/deps" include/simde
tar -xJf "$work/qt.tar.xz" -C "$work/qt"
# The headers want obsconfig.h, which OBS writes at build time. They only use the release flags.
printf '#pragma once\n#define OBS_RELEASE_CANDIDATE 0\n#define OBS_BETA 0\n' > "$work/gen/obsconfig.h"

# libobs and the frontend API of both apps, put together: the linker needs one library for both kinds of processor
for arch in arm64 x86_64; do
  mkdir "$work/$arch"
  hdiutil attach -quiet -nobrowse -readonly -mountpoint "$work/$arch" "$work/$arch.dmg"
  frameworks=("$work/$arch"/*.app/Contents/Frameworks)
  [ -d "${frameworks[0]}" ] || frameworks=("$work/$arch"/*/*.app/Contents/Frameworks)
  cp "${frameworks[0]}/libobs.framework/Versions/A/libobs" "$work/lib/libobs.$arch"
  cp "${frameworks[0]}/obs-frontend-api.dylib" "$work/lib/frontend.$arch"
  hdiutil detach -quiet "$work/$arch"
done
lipo -create -output "$work/lib/libobs.dylib" "$work/lib/libobs.arm64" "$work/lib/libobs.x86_64"
lipo -create -output "$work/lib/obs-frontend-api.dylib" "$work/lib/frontend.arm64" "$work/lib/frontend.x86_64"

echo "== the plugin"
common=(-G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_CXX_FLAGS=-Werror "-DCMAKE_OSX_ARCHITECTURES=arm64;x86_64"
  "-DCMAKE_OSX_DEPLOYMENT_TARGET=$MACOSX_DEPLOYMENT_TARGET")
cmake -S "$root" -B "$work/build" "${common[@]}" \
  -DNTJ_OBS_INCLUDE_DIR="$work/src/libobs;$work/src/frontend/api;$work/gen;$work/deps/include" \
  -DNTJ_OBS_IMPORT_LIB="$work/lib/libobs.dylib" \
  -DNTJ_FRONTEND_INCLUDE_DIR="$work/src/frontend/api" \
  -DNTJ_FRONTEND_IMPORT_LIB="$work/lib/obs-frontend-api.dylib" \
  -DNTJ_BUNDLE_ID="$BUNDLE_ID" \
  -DCMAKE_INSTALL_PREFIX="$work/stage"
cmake --build "$work/build" -- -k 0
cmake --install "$work/build" --strip
bundle="$work/stage/$name.plugin"
binaries=("$bundle/Contents/MacOS/$name")

panel=no
[ ! -f "$root/src/dock/panel/CMakeLists.txt" ] || panel=yes
if [ "$panel" = yes ]; then
  echo "== the side panel and the test module, with the Qt of obs-deps"
  cmake -S "$root/src/dock/panel" -B "$work/panel" "${common[@]}" -DCMAKE_PREFIX_PATH="$work/qt" \
    -DNTJ_PANEL_NAME="$name-panel" -DNTJ_PANEL_TESTS=ON -DNTJ_PANEL_TRY_DRIVER=ON
  cmake --build "$work/panel" -- -k 0
  cp "$work/panel/$name-panel" "$bundle/Contents/MacOS/"
  strip -x "$bundle/Contents/MacOS/$name-panel"
  binaries+=("$bundle/Contents/MacOS/$name-panel")
  mkdir -p "$out/try"
  cp "$work/panel/obs_driver" "$out/try/obs_driver"
  codesign --force --sign - "$out/try/obs_driver"
fi

run_tests() { # arm64 or x86_64
  echo "== unit tests, $1"
  local t
  for t in "$work"/build/*_test "$work"/build/*_tests; do
    [ ! -f "$t" ] || { echo "$(basename "$t"):"; arch "-$1" "$t"; }
  done
  if [ "$panel" = yes ]; then
    arch "-$1" "$work/panel/panel_text_test"
    QT_QPA_PLATFORM=offscreen QT_PLUGIN_PATH="$work/qt/plugins" arch "-$1" "$work/panel/panel_test" "$out/panel-pictures-macos"
  fi
}
run_tests "$(uname -m)"
if [ "$(uname -m)" = arm64 ]; then
  # an Apple Silicon Mac runs the Intel half with Rosetta when that is installed
  if arch -x86_64 /usr/bin/true 2>/dev/null; then run_tests x86_64; else echo "NOT RUN: the unit tests of the Intel half (no Rosetta)"; fi
fi

echo "== what the files need"
for file in "${binaries[@]}"; do
  lipo "$file" -verify_arch arm64 x86_64
  echo "$(basename "$file"): $(lipo -archs "$file"), macOS $(vtool -show-build "$file" | awk '/minos/ {print $2}' | sort -u | tr '\n' ' ')"
  needs=$(otool -L "$file" | awk '/compatibility version/ {print $1}' | sort -u)
  echo "$needs" | sed 's/^/   /'
  allowed='^(@rpath/libobs\.framework/Versions/A/libobs|@rpath/obs-frontend-api\.dylib|/usr/lib/libc\+\+\.1\.dylib|/usr/lib/libSystem\.B\.dylib|/usr/lib/libobjc\.A\.dylib|/System/Library/Frameworks/(Core)?Foundation\.framework/Versions/[A-Z]/(Core)?Foundation)$'
  case $file in *-panel) allowed='^(@rpath/Qt(Core|Gui|Widgets)\.framework/Versions/A/Qt(Core|Gui|Widgets)|/usr/lib/libc\+\+\.1\.dylib|/usr/lib/libSystem\.B\.dylib|/System/Library/Frameworks/[A-Za-z]+\.framework/Versions/[A-Z]/[A-Za-z]+)$' ;; esac
  if grep -vE "$allowed" <<<"$needs"; then echo "FAIL: $file needs something else"; exit 1; fi
  if otool -l "$file" | grep -A2 LC_RPATH; then echo "FAIL: $file names a folder to load libraries from"; exit 1; fi
done
exported=$(nm -gU -arch arm64 "${binaries[0]}" | awk '{print $NF}')
for f in obs_module_load obs_module_post_load obs_module_unload obs_module_ver obs_module_set_pointer obs_module_set_locale; do
  grep -qx "_$f" <<<"$exported" || { echo "FAIL: $f is not exported"; exit 1; }
done

echo "== signature: ad hoc, without an Apple developer certificate"
[ "$panel" = no ] || codesign --force --sign - --identifier "$BUNDLE_ID.panel" "$bundle/Contents/MacOS/$name-panel"
codesign --force --sign - "$bundle"
codesign --verify --strict --verbose=2 "$bundle"
plutil -lint "$bundle/Contents/Info.plist"
(cd "$work/stage" && find "$name.plugin" -type f | sort)

echo "== package"
# For the user who installs it: OBS reads plugins only from the Library of the user
pkgbuild --quiet --component "$bundle" --identifier "$BUNDLE_ID" --version "$version" \
  --install-location "/Library/Application Support/obs-studio/plugins" "$work/component.pkg"
mkdir "$work/resources"
cp "$root/LICENSE" "$work/resources/LICENSE.txt"
cat > "$work/distribution.xml" <<XML
<?xml version="1.0" encoding="UTF-8"?>
<installer-gui-script minSpecVersion="2">
  <title>$TITLE $version</title>
  <license file="LICENSE.txt" mime-type="text/plain"/>
  <options customize="never" require-scripts="false" hostArchitectures="arm64,x86_64"/>
  <domains enable_anywhere="false" enable_currentUserHome="true" enable_localSystem="false"/>
  <volume-check><allowed-os-versions><os-version min="$MACOSX_DEPLOYMENT_TARGET"/></allowed-os-versions></volume-check>
  <choices-outline><line choice="plugin"/></choices-outline>
  <choice id="plugin" title="$TITLE"><pkg-ref id="$BUNDLE_ID"/></choice>
  <pkg-ref id="$BUNDLE_ID" version="$version">component.pkg</pkg-ref>
</installer-gui-script>
XML
pkg="$out/$name-$version-macos-universal.pkg"
productbuild --quiet --distribution "$work/distribution.xml" --resources "$work/resources" --package-path "$work" "$pkg"
pkgutil --payload-files "$pkg"
shasum -a 256 "$pkg"
rm -rf "$work"
