#!/bin/sh
# The C++ table and the table that tools/switch_labels.py rebuilds from the log must be the same, byte for byte,
# for many random sessions.
set -e
cd "$(dirname "$0")/.."
out=${OUT:-/tmp/switchlog-build}
d=$out/cross
rm -rf "$d"; mkdir -p "$d"
sh tests/run_tests.sh plain >/dev/null
for seed in 1 2 3 4 5 6 7 8 9 10 11 12 13 14 15 16 17 18 19 20 4242; do
	"$out/switch_log_test_plain" --dump "$d" $seed >/dev/null
	python3 -I tools/switch_labels.py check "$d/switch-log.jsonl" >/dev/null
	python3 -I tools/switch_labels.py segments "$d/switch-log.jsonl" -o "$d/rebuilt.csv"
	cmp "$d/switch-segments.csv" "$d/rebuilt.csv"
	python3 -I tools/switch_labels.py labels "$d/switch-log.jsonl" --all --step-ms 1000 -o "$d/labels.csv"
done
echo "crosscheck: segments identical for 21 random sessions ($(wc -l < "$d/rebuilt.csv") lines in the last)"
