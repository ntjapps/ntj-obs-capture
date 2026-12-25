#!/bin/sh
# Builds and runs the unit tests of the switching log three ways: plain, ASAN+UBSAN, TSAN. No OBS needed.
# usage: tests/run_tests.sh [plain|asan|tsan]...   (default: all three)
set -e
cd "$(dirname "$0")/.."
out=${OUT:-/tmp/switchlog-build}
mkdir -p "$out"
CXX=${CXX:-g++}
common="-std=c++17 -Wall -Wextra -Wpedantic -Isrc -g"
modes=${*:-plain asan tsan}
for m in $modes; do
	case $m in
	plain) flags="-O2" ;;
	asan) flags="-O1 -fsanitize=address,undefined -fno-sanitize-recover=undefined -fno-omit-frame-pointer" ;;
	tsan) flags="-O1 -fsanitize=thread" ;;
	*) echo "unknown mode $m"; exit 2 ;;
	esac
	echo "== $m"
	$CXX $common $flags src/switch_log.cpp tests/switch_log_test.cpp -o "$out/switch_log_test_$m" -lpthread
	timeout 280 "$out/switch_log_test_$m"
done
