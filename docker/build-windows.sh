#!/bin/bash
# Runs inside the Windows build container.
#   /src    the project (read only)
#   /cache  downloads, kept between runs
#   /out    result
# Downloads are untrusted: each is checked against a pinned SHA-256 and unpacked
# into its own new directory. Nothing from them is ever run, only read.
set -euo pipefail

OBS_VERSION=33.0.3
SRC_URL="https://github.com/obsproject/obs-studio/releases/download/${OBS_VERSION}/OBS-Studio-${OBS_VERSION}-Sources.tar.gz"
SRC_SHA256=784879e4ce0c5cc69a34bb6ae0ed7f0a7c5fad59950ba04c3b43614f1df41a0c
WIN_URL="https://github.com/obsproject/obs-studio/releases/download/${OBS_VERSION}/OBS-Studio-${OBS_VERSION}-Windows-x64.zip"
WIN_SHA256=18a68c325adbda6f6082d5281021a8d1e35a6432842800618e8690b71925c107

fetch() { # url sha256 file
  local url=$1 sha=$2 file=$3
  if [ -f "$file" ] && echo "$sha  $file" | sha256sum -c --quiet - 2>/dev/null; then
    return
  fi
  rm -f "$file"
  mkdir -p "$(dirname "$file")"
  curl --fail --location --silent --show-error --max-time 540 -o "$file" "$url"
  echo "$sha  $file" | sha256sum -c -
}

fetch "$SRC_URL" "$SRC_SHA256" /cache/obs-src/obs-sources.tar.gz
fetch "$WIN_URL" "$WIN_SHA256" /cache/obs-win/obs-windows-x64.zip

work=$(mktemp -d /tmp/ntj-win.XXXXXX)
mkdir "$work/src" "$work/dll" "$work/implib" "$work/gen" "$work/build"

echo "== headers from the OBS $OBS_VERSION source release"
tar -xzf /cache/obs-src/obs-sources.tar.gz -C "$work/src" "obs-studio-${OBS_VERSION}-sources/libobs"
libobs_dir="$work/src/obs-studio-${OBS_VERSION}-sources/libobs"
# The headers want obsconfig.h, which OBS writes at build time. They only use the release flags.
cat > "$work/gen/obsconfig.h" <<'HDR'
#pragma once
#define OBS_RELEASE_CANDIDATE 0
#define OBS_BETA 0
HDR

echo "== import library from obs.dll of the OBS $OBS_VERSION Windows release"
unzip -q -j /cache/obs-win/obs-windows-x64.zip bin/64bit/obs.dll -d "$work/dll"
(cd "$work/implib" && gendef "$work/dll/obs.dll" && x86_64-w64-mingw32-dlltool -d obs.def -l libobs.dll.a -D obs.dll)
exported=$(grep -c '^obs_' "$work/implib/obs.def" || true)
echo "obs.def lists $exported obs_* functions"
grep -q '^obs_register_source' "$work/implib/obs.def"

echo "== build"
cmake -S /src -B "$work/build" -G Ninja \
  -DCMAKE_TOOLCHAIN_FILE=/src/docker/toolchain-mingw.cmake \
  -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_CXX_FLAGS="-Werror" \
  -DNTJ_BUILD_TESTS=OFF \
  -DNTJ_OBS_INCLUDE_DIR="$libobs_dir;$work/gen" \
  -DNTJ_OBS_IMPORT_LIB="$work/implib/libobs.dll.a" \
  -DCMAKE_INSTALL_PREFIX=/out/windows
cmake --build "$work/build" -j2
cmake --install "$work/build" --strip

dll=/out/windows/ntj-obs-capture/ntj-obs-capture.dll
echo "== imports of $dll"
x86_64-w64-mingw32-objdump -p "$dll" > "$work/dump.txt"
grep 'DLL Name' "$work/dump.txt" | sort -u | tee "$work/imports.txt"
allowed='^\s*DLL Name: (obs\.dll|KERNEL32\.dll|msvcrt\.dll|WS2_32\.dll|ADVAPI32\.dll|USER32\.dll|bcrypt\.dll|api-ms-win-crt-[a-z0-9-]+\.dll|ucrtbase\.dll)$'
if grep -v -E "$allowed" "$work/imports.txt"; then
  echo "FAIL: the DLL imports something that is not obs.dll or a Windows system DLL"
  exit 1
fi
grep -q 'DLL Name: obs.dll' "$work/imports.txt"
if grep -i -E 'libgcc|libstdc|winpthread|libwinpthread' "$work/imports.txt"; then
  echo "FAIL: a runtime library is not linked statically"
  exit 1
fi
echo "imports ok"

echo "== exports"
grep -E ' obs_module_[a-z_]+$' "$work/dump.txt" | sort -u
for f in obs_module_load obs_module_ver obs_module_set_pointer obs_module_set_locale; do
  grep -q " $f\$" "$work/dump.txt" || { echo "FAIL: $f is not exported"; exit 1; }
done
echo "exports ok"
sha256sum "$dll"

echo "== installer"
version=$(sed -n 's/^project(ntj-obs-capture VERSION \([0-9.]*\).*/\1/p' /src/CMakeLists.txt)
makensis -V2 -WX -DVERSION="$version" -DFILES=/out/windows/ntj-obs-capture \
  -DOUTPUT="/out/ntj-obs-capture-$version-windows-x64-installer.exe" /src/installer/windows.nsi
ls -l "$dll"
rm -rf "$work"
