#!/bin/bash
# Makes the Linux packages. Runs inside the Linux build container, after the tests (docker/build-linux.sh):
#   package.sh <folder that `cmake --install` filled> <side panel, or ""> <folder for the result>
#
#   <plugin>-<version>-linux-x86_64.deb      for all users of the PC
#   <plugin>-<version>-linux-x86_64.tar.gz   for one user: ~/.config/obs-studio/plugins/
#
# The same file is in all NTJ plugins; what differs is in packaging/plugin.env and CMakeLists.txt.
set -euo pipefail

installed=$1 panel=$2 out=$3
root=$(cd "$(dirname "$0")/../.." && pwd)
name=$(sed -n 's/^project(\([A-Za-z0-9_-]*\) VERSION .*/\1/p' "$root/CMakeLists.txt")
version=$(sed -n 's/^project([A-Za-z0-9_-]* VERSION \([0-9.]*\).*/\1/p' "$root/CMakeLists.txt")
# shellcheck source=/dev/null
. "$root/packaging/plugin.env"
[ "$(uname -m)" = x86_64 ] || { echo "FAIL: the packages are for x86_64"; exit 1; }
multiarch=x86_64-linux-gnu
work=$(mktemp -d /tmp/ntj-package.XXXXXX)
umask 022

# ---- the folder of one plugin, as OBS reads it from the user's own folder
user="$work/user/$name"
mkdir -p "$(dirname "$user")"
cp -r "$installed/$name" "$user"
if [ -n "$panel" ]; then
  install -m 644 "$panel" "$user/bin/64bit/$name-panel.so"
  strip --strip-unneeded "$user/bin/64bit/$name-panel.so"
fi

echo "== what the files need"
# Nothing may come from the machine that built them, and nothing but OBS, Qt (the panel only) and the C and C++ runtime
for so in "$user"/bin/64bit/*.so; do
  chmod 644 "$so"
  dynamic=$(readelf -d "$so")
  needs=$(sed -n 's/.*(NEEDED).*\[\(.*\)\]/\1/p' <<<"$dynamic")
  echo "$(basename "$so"): $(echo $needs)"
  echo "   newest glibc and libstdc++ symbols: $(readelf -W --dyn-syms "$so" | grep -oE 'GLIBC_[0-9.]+' | sort -Vu | tail -1)" \
    "$(readelf -W --dyn-syms "$so" | grep -oE 'GLIBCXX_[0-9.]+' | sort -Vu | tail -1)"
  if grep -qE 'RPATH|RUNPATH' <<<"$dynamic"; then echo "FAIL: $so names a folder to load libraries from"; exit 1; fi
  allowed='^(libobs\.so\.[0-9]+|libobs-frontend-api\.so\.[0-9]+|libstdc\+\+\.so\.6|libgcc_s\.so\.1|libc\.so\.6|libm\.so\.6|ld-linux-x86-64\.so\.2)$'
  case $so in *-panel.so) allowed='^(libQt6(Core|Gui|Widgets)\.so\.6|libstdc\+\+\.so\.6|libgcc_s\.so\.1|libc\.so\.6|libm\.so\.6)$' ;; esac
  if grep -vE "$allowed" <<<"$needs"; then echo "FAIL: $so needs something else"; exit 1; fi
done

tarball="$out/$name-$version-linux-x86_64.tar.gz"
tar --sort=name --owner=0 --group=0 --numeric-owner -C "$work/user" -czf "$tarball" "$name"

# ---- the .deb
# Two OBS packages are in use, both named obs-studio: the one of the distribution looks in /usr, the one that the OBS project
# publishes for Ubuntu looks in /usr/local. The files are in /usr; the second place gets links to them.
deb="$work/deb"
lib="/usr/lib/$multiarch/obs-plugins" share=/usr/share/obs/obs-plugins
mkdir -p "$deb/DEBIAN" "$deb$lib" "$deb$share" "$deb/usr/share/doc/$name"
install -m 644 "$user/bin/64bit/$name.so" "$deb$lib/$name.so"
cp -r "$user/data" "$deb$share/$name"
if [ -n "$panel" ]; then
  # in a folder of its own: OBS takes every .so in obs-plugins for a plugin (src/dock/panel_path.hpp)
  mkdir "$deb$lib/$name"
  install -m 644 "$user/bin/64bit/$name-panel.so" "$deb$lib/$name/$name-panel.so"
fi
mkdir -p "$deb/usr/local/lib/$multiarch/obs-plugins" "$deb/usr/local/share/obs/obs-plugins"
ln -s "$lib/$name.so" "$deb/usr/local/lib/$multiarch/obs-plugins/$name.so"
[ -z "$panel" ] || ln -s "$lib/$name" "$deb/usr/local/lib/$multiarch/obs-plugins/$name"
ln -s "$share/$name" "$deb/usr/local/share/obs/obs-plugins/$name"
install -m 644 "$root/LICENSE" "$deb/usr/share/doc/$name/copyright"
install -m 644 "$root/THIRD_PARTY_NOTICES.md" "$deb/usr/share/doc/$name/"

# The C runtime and Qt from the files. OBS by hand: the library packages of the distribution (libobs0t64) are not what the OBS of
# the OBS project brings.
mkdir "$work/debian"
printf 'Source: %s\n\nPackage: %s\nArchitecture: amd64\n' "$name" "$name" > "$work/debian/control"
mapfile -t files < <(find "$deb/usr/lib" -name '*.so' -type f)
depends=$(cd "$work" && dpkg-shlibdeps -O -xlibobs0t64 -xobs-studio "${files[@]}" 2>"$work/shlibdeps.log" | sed -n 's/^shlibs:Depends=//p') ||
  { cat "$work/shlibdeps.log"; exit 1; }
[ -n "$depends" ] || { echo "FAIL: no dependencies found"; cat "$work/shlibdeps.log"; exit 1; }
if grep -q libobs <<<"$depends"; then echo "FAIL: depends on a package of the distribution's OBS: $depends"; exit 1; fi
# OBS refuses a plugin that was built for a newer OBS than itself
obs=$(pkg-config --modversion libobs)
cat > "$deb/DEBIAN/control" <<CONTROL
Package: $name
Version: $version
Architecture: amd64
Section: video
Priority: optional
Maintainer: NTJ Apps <ntjapps@users.noreply.github.com>
Homepage: $HOMEPAGE
Installed-Size: $(du -sk "$deb/usr" | cut -f1)
Depends: obs-studio (>= ${obs%.*}), $depends
Description: $SUMMARY
$(fold -s -w 76 <<<"$DESCRIPTION" | sed 's/ *$//; s/^/ /')
CONTROL
(cd "$deb" && find usr -type f -print0 | sort -z | xargs -0 md5sum > DEBIAN/md5sums)
dpkg-deb --root-owner-group -Zxz --build "$deb" "$out/$name-$version-linux-x86_64.deb"

echo "== $(basename "$tarball")"
tar -tzvf "$tarball"
echo "== $name-$version-linux-x86_64.deb"
dpkg-deb -I "$out/$name-$version-linux-x86_64.deb"
dpkg-deb -c "$out/$name-$version-linux-x86_64.deb"
rm -rf "$work"
