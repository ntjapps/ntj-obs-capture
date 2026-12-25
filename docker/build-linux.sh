#!/bin/bash
# Runs inside the Linux container.
#   /src   the project (read only)
#   /out   result
# Builds with -Wall -Wextra -Werror, runs the unit tests, then records with the plugin in a real libobs.
set -euo pipefail

work=$(mktemp -d /tmp/ntj-linux.XXXXXX)
obs_version=$(pkg-config --modversion libobs 2>/dev/null || dpkg-query -W -f='${Version}' libobs-dev)
echo "== libobs headers: $obs_version"

cmake -S /src -B "$work/build" -G Ninja \
  -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_CXX_FLAGS="-Werror" \
  -DNTJ_BUILD_HEADLESS_TEST=ON \
  -DCMAKE_INSTALL_PREFIX=/out/linux
if [ -n "${NTJ_SKIP_TAP:-}" ]; then
  cmake --build "$work/build" -j2 --target ntj-obs-capture unit_tests packed_tests switch_log_test headless_test fake_frontend switch_log_obs_test switch_log_e2e_test
else
  cmake --build "$work/build" -j2
fi
cmake --install "$work/build" --strip

echo "== unit tests"
timeout 120 "$work/build/unit_tests"
timeout 120 "$work/build/packed_tests"
timeout 200 "$work/build/switch_log_test"

plugin=/out/linux/ntj-obs-capture/bin/64bit/ntj-obs-capture.so
data=/out/linux/ntj-obs-capture/data
# The fake frontend API has the soname of the real one and is found first.
export LD_LIBRARY_PATH="$work/build/fake"

echo "== the direct path (tests/tap_test.cpp)"
if [ -n "${NTJ_SKIP_TAP:-}" ]; then
  echo "skipped (NTJ_SKIP_TAP is set, only for working on the other tests)"
else
  timeout 540 xvfb-run -a -s "-screen 0 1280x720x24" "$work/build/tap_test"
fi

echo "== the switching log that listens to OBS (tests/switch_log_obs_test.cpp)"
timeout 300 xvfb-run -a -s "-screen 0 1280x720x24" "$work/build/switch_log_obs_test"

echo "== the switching log with the real plugin: cuts, Studio Mode, pictures of the files, a crash, the cost (tests/switch_log_e2e_test.cpp)"
mkdir "$work/e2e"
timeout 290 xvfb-run -a -s "-screen 0 1280x720x24" "$work/build/switch_log_e2e_test" "$plugin" "$data" "$work/e2e" \
  /usr/lib/x86_64-linux-gnu/obs-plugins /usr/share/obs/obs-plugins /src/tools/switch_labels.py

echo "== the plugin in a real libobs: recording, checks of the files, CPU table"
mkdir "$work/run"
timeout 1200 xvfb-run -a -s "-screen 0 1280x720x24" \
  "$work/build/headless_test" "$plugin" "$data" "$work/run" /src/tests/verify_media.py
rm -rf "$work"
