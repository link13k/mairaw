#!/bin/sh
# Round-trip test: compress, check the .mair is byte-identical to the reference made on Windows
# (determinism across platforms), restore, check the result is identical to the original. Then folder mode.
# Usage: sh tests/roundtrip.sh "<command to run mairaw>"
set -e
E="$1"
sha() { if command -v sha256sum >/dev/null; then sha256sum "$1" | cut -d' ' -f1; else shasum -a 256 "$1" | cut -d' ' -f1; fi; }
W=$(mktemp -d)
check() { # sample  expected-sha-of-.mair
  $E pack "samples/$1" "$W/$1.mair"
  got=$(sha "$W/$1.mair")
  [ "$got" = "$2" ] || { echo "NOT DETERMINISTIC: $1.mair sha $got (expected $2)"; exit 1; }
  $E unpack "$W/$1.mair" "$W/$1"
  cmp "samples/$1" "$W/$1"
  echo "ok $1: $(wc -c < "samples/$1") -> $(wc -c < "$W/$1.mair") bytes, identical, same .mair as Windows"
}
check a7m3-uncompressed.ARW 58baaf7fc6a40a5681ee413ffb20b4022fa3b5b25afa8d1abc2cacca65f27945
check a7m4.ARW f62a3fd567953b3f51ad80cdaa2db11a33d209120d5ed96541b823f5bd4e9941
# folder mode (what the apps use): samples -> samples_mair -> samples_restored
rm -rf "$W/f" && mkdir "$W/f" && cp samples/*.ARW "$W/f/"
$E plan "$W/f"
$E "$W/f"
$E "$W/f_mair"
for x in samples/*.ARW; do cmp "$x" "$W/f_restored/$(basename "$x")"; done
echo "ok folder mode"
rm -rf "$W"
