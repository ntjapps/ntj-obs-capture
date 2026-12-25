#!/bin/bash
# Runs inside the Windows build container.
#   /src    the project (read only); dist/panel/ holds the side panel, built on Windows by src/dock/panel/build-panel.ps1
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
  # A clean machine has no cache: one dropped connection must not cost the whole build.
  curl --fail --location --silent --show-error --max-time 540 --retry 2 --retry-delay 5 --retry-all-errors -o "$file" "$url"
  echo "$sha  $file" | sha256sum -c -
}

fetch "$SRC_URL" "$SRC_SHA256" /cache/obs-src/obs-sources.tar.gz
fetch "$WIN_URL" "$WIN_SHA256" /cache/obs-win/obs-windows-x64.zip

work=$(mktemp -d /tmp/ntj-win.XXXXXX)
mkdir "$work/src" "$work/dll" "$work/implib" "$work/gen" "$work/build"

echo "== headers from the OBS $OBS_VERSION source release"
tar -xzf /cache/obs-src/obs-sources.tar.gz -C "$work/src" "obs-studio-${OBS_VERSION}-sources/libobs" \
  "obs-studio-${OBS_VERSION}-sources/frontend/api"
libobs_dir="$work/src/obs-studio-${OBS_VERSION}-sources/libobs"
frontend_dir="$work/src/obs-studio-${OBS_VERSION}-sources/frontend/api"
# The headers want obsconfig.h, which OBS writes at build time. They only use the release flags.
cat > "$work/gen/obsconfig.h" <<'HDR'
#pragma once
#define OBS_RELEASE_CANDIDATE 0
#define OBS_BETA 0
HDR

echo "== import libraries from obs.dll and obs-frontend-api.dll of the OBS $OBS_VERSION Windows release"
unzip -q -j /cache/obs-win/obs-windows-x64.zip bin/64bit/obs.dll bin/64bit/obs-frontend-api.dll -d "$work/dll"
(cd "$work/implib" && gendef "$work/dll/obs.dll" && x86_64-w64-mingw32-dlltool -d obs.def -l libobs.dll.a -D obs.dll)
(cd "$work/implib" && gendef "$work/dll/obs-frontend-api.dll" && \
  x86_64-w64-mingw32-dlltool -d obs-frontend-api.def -l libobs-frontend-api.dll.a -D obs-frontend-api.dll)
exported=$(grep -c '^obs_' "$work/implib/obs.def" || true)
echo "obs.def lists $exported obs_* functions"
grep -q '^obs_register_source' "$work/implib/obs.def"
# Every frontend function that any source file of the plugin calls (found by searching src/ for calls), so a new
# call cannot slip in without being checked against the real obs-frontend-api.dll.
# (grep finds nothing -> exit 1, which pipefail would turn into a silent stop: the test below gives the message.)
used=$( { grep -rhoE '\bobs_frontend_[a-z0-9_]+ *\(' /src/src || true; } | tr -d ' (' | sort -u)
[ -n "$used" ] || { echo "FAIL: found no obs_frontend_* calls to check"; exit 1; }
for f in $used; do
  grep -q "^$f\$" "$work/implib/obs-frontend-api.def" || { echo "FAIL: obs-frontend-api.dll does not export $f"; exit 1; }
done
echo "obs-frontend-api.dll exports all of: $(echo $used)"
grep -q '^video_output_open' "$work/implib/obs.def"
# What the switching log (src/switch_log_obs.cpp) calls in libobs.
for f in obs_get_signal_handler signal_handler_connect signal_handler_disconnect obs_get_output_source obs_transition_get_source \
  obs_transition_get_active_source obs_transition_get_time obs_source_get_weak_source obs_weak_source_get_source \
  obs_weak_source_release obs_weak_source_addref obs_weak_source_references_source obs_scene_from_source obs_group_from_source obs_scene_enum_items \
  obs_sceneitem_visible obs_sceneitem_get_source obs_source_enabled obs_obj_is_private obs_get_source_by_name \
  obs_source_enum_active_sources obs_queue_task obs_get_version_string; do
  grep -q "^$f\$" "$work/implib/obs.def" || { echo "FAIL: obs.dll does not export $f"; exit 1; }
done
grep -q '^obs_output_begin_data_capture' "$work/implib/obs.def"

echo "== no FILE* from obs.dll in the plugin's own C runtime"
# os_fopen and friends run inside obs.dll (the new Windows C runtime); the plugin is linked to msvcrt.dll. A FILE* must
# not cross. Use src/safe_file.hpp.
if grep -n -E '\b(os_fopen|os_wfopen|os_fseeki64|os_ftelli64)\b' /src/src/*.cpp /src/src/*.hpp; then
  echo "FAIL: the source uses a FILE* from obs.dll"
  exit 1
fi
# These two call a write a success although the disk is full (they ignore fflush and fclose), and then replace a good file by an
# empty one.
if grep -n -E '\b(obs_data_save_json[a-z_]*|os_quick_write_[a-z0-9_]+) *\(' /src/src/*.cpp /src/src/*.hpp; then
  echo "FAIL: the source writes a file without knowing whether it worked; use src/safe_file.hpp"
  exit 1
fi

echo "== build"
cmake -S /src -B "$work/build" -G Ninja \
  -DCMAKE_TOOLCHAIN_FILE=/src/docker/toolchain-mingw.cmake \
  -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_CXX_FLAGS="-Werror" \
  -DNTJ_BUILD_TESTS=OFF \
  -DNTJ_OBS_INCLUDE_DIR="$libobs_dir;$frontend_dir;$work/gen" \
  -DNTJ_OBS_IMPORT_LIB="$work/implib/libobs.dll.a" \
  -DNTJ_OBS_FRONTEND_IMPORT_LIB="$work/implib/libobs-frontend-api.dll.a" \
  -DCMAKE_INSTALL_PREFIX=/out/windows
cmake --build "$work/build" -j2
cmake --install "$work/build" --strip

dll=/out/windows/ntj-obs-capture/ntj-obs-capture.dll
echo "== imports of $dll"
x86_64-w64-mingw32-objdump -p "$dll" > "$work/dump.txt"
grep 'DLL Name' "$work/dump.txt" | sort -u | tee "$work/imports.txt"
allowed='^\s*DLL Name: (obs\.dll|obs-frontend-api\.dll|KERNEL32\.dll|msvcrt\.dll|WS2_32\.dll|ADVAPI32\.dll|USER32\.dll|bcrypt\.dll|api-ms-win-crt-[a-z0-9-]+\.dll|ucrtbase\.dll)$'
if grep -v -E "$allowed" "$work/imports.txt"; then
  echo "FAIL: the DLL imports something that is not obs.dll or a Windows system DLL"
  exit 1
fi
grep -q 'DLL Name: obs.dll' "$work/imports.txt"
grep -q 'DLL Name: obs-frontend-api.dll' "$work/imports.txt"
if grep -i -E 'libgcc|libstdc|winpthread|libwinpthread' "$work/imports.txt"; then
  echo "FAIL: a runtime library is not linked statically"
  exit 1
fi
echo "imports ok"

echo "== exports"
grep -E ' obs_module_[a-z_]+$' "$work/dump.txt" | sort -u
for f in obs_module_load obs_module_post_load obs_module_unload obs_module_ver obs_module_set_pointer obs_module_set_locale; do
  grep -q " $f\$" "$work/dump.txt" || { echo "FAIL: $f is not exported"; exit 1; }
done
echo "exports ok"
sha256sum "$dll"

# The side panel is the only part that uses Qt and the only one that another compiler makes: Microsoft's, on Windows.
panel=/out/windows/ntj-obs-capture/ntj-obs-capture-panel.dll
built=/src/dist/panel/ntj-obs-capture-panel.dll
panel_define=()
if [ -f "$built" ]; then
  cp "$built" "$panel"
  echo "== imports and exports of $panel"
  x86_64-w64-mingw32-objdump -p "$panel" > "$work/panel.txt"
  grep 'DLL Name' "$work/panel.txt" | sort -u | tee "$work/panel-imports.txt"
  # no debug runtime (MSVCP140D, VCRUNTIME140D, ucrtbased) and nothing of obs: the panel talks to the plugin only
  allowed='^\s*DLL Name: (Qt6Core\.dll|Qt6Gui\.dll|Qt6Widgets\.dll|KERNEL32\.dll|USER32\.dll|MSVCP140(_[A-Z0-9_]+)?\.dll|VCRUNTIME140(_[0-9]+)?\.dll|api-ms-win-crt-[a-z0-9-]+\.dll)$'
  if grep -i -v -E "$allowed" "$work/panel-imports.txt"; then
    echo "FAIL: the panel imports something that is not Qt, the C++ runtime or Windows"
    exit 1
  fi
  grep -q 'DLL Name: Qt6Widgets.dll' "$work/panel-imports.txt"
  exports=$(awk '/Ordinal\/Name Pointer\] Table/ {t=1; next} t && /Ordinal +Hint +Name/ {next} t && /^[ \t]*\[/ {print $NF; next} {t=0}' "$work/panel.txt" |
    LC_ALL=C sort | tr '\n' ' ')
  [ "$exports" = "ntj_panel_abi ntj_panel_create ntj_panel_detach " ] || { echo "FAIL: the panel exports '$exports'"; exit 1; }
  echo "panel ok"
  sha256sum "$panel"
  panel_define=(-DPANEL)
elif [ "${NTJ_WITHOUT_PANEL:-}" = 1 ]; then
  echo "== WITHOUT the side panel (NTJ_WITHOUT_PANEL=1): $built is not there, the installer has no panel"
else
  echo "FAIL: $built is not there. It is built on Windows (src/dock/panel/build-panel.ps1; the release workflow does it)."
  echo "      For an installer without the side panel: NTJ_WITHOUT_PANEL=1 ./build.sh windows"
  exit 1
fi

echo "== installer"
version=$(sed -n 's/^project(ntj-obs-capture VERSION \([0-9.]*\).*/\1/p' /src/CMakeLists.txt)
makensis -V2 -WX -DVERSION="$version" -DFILES=/out/windows/ntj-obs-capture "${panel_define[@]}" \
  -DOUTPUT="/out/ntj-obs-capture-$version-windows-x64-installer.exe" /src/installer/windows.nsi
ls -l "$dll"
rm -rf "$work"
