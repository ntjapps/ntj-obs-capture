#!/bin/bash
# Runs inside the Linux container.
#   /src   the project (read only)
#   /out   result
# Builds with -Wall -Wextra -Werror, runs the unit tests, then runs the plugin
# in a real libobs against the fake phone.
set -euo pipefail

work=$(mktemp -d /tmp/ntj-linux.XXXXXX)
obs_version=$(pkg-config --modversion libobs 2>/dev/null || dpkg-query -W -f='${Version}' libobs-dev)
echo "== libobs headers: $obs_version"

cmake -S /src -B "$work/build" -G Ninja \
  -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_CXX_FLAGS="-Werror" \
  -DNTJ_BUILD_HEADLESS_TEST=ON \
  -DCMAKE_INSTALL_PREFIX=/out/linux
cmake --build "$work/build" -j2
cmake --install "$work/build" --strip

echo "== unit tests"
timeout 120 "$work/build/unit_tests"

echo "== integration test against the fake phone, in a real libobs"
port=18080
python3 -I /src/tests/fake_phone.py --port "$port" > "$work/phone.log" 2>&1 &
phone_pid=$!
trap 'kill $phone_pid 2>/dev/null || true' EXIT
sleep 1
timeout 300 xvfb-run -a -s "-screen 0 1280x720x24" \
  "$work/build/headless_test" \
  /out/linux/ntj-obs-capture/bin/64bit/ntj-obs-capture.so \
  /out/linux/ntj-obs-capture/data \
  "$port"

echo "== SRT test: OBS's real Media Source and a real stream"
timeout 180 xvfb-run -a -s "-screen 0 1280x720x24" \
  "$work/build/srt_test" \
  /out/linux/ntj-obs-capture/bin/64bit/ntj-obs-capture.so \
  /out/linux/ntj-obs-capture/data \
  "$port" \
  /usr/lib/x86_64-linux-gnu/obs-plugins/obs-ffmpeg.so \
  /usr/share/obs/obs-plugins/obs-ffmpeg
rm -rf "$work"
