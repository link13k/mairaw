#!/bin/sh
# Download public-domain (CC0) Sony ARW samples from raw.pixls.us and check their SHA-256.
set -e
mkdir -p samples
sha() { if command -v sha256sum >/dev/null; then sha256sum "$1" | cut -d' ' -f1; else shasum -a 256 "$1" | cut -d' ' -f1; fi; }
get() { # name url sha256
  [ -f "samples/$1" ] || curl -sSfL --retry 3 -o "samples/$1" "$2"
  [ "$(sha "samples/$1")" = "$3" ] || { echo "bad checksum: $1"; exit 1; }
  echo "ok $1"
}
# Sony ILCE-7M3, 14-bit uncompressed (CC0)
get a7m3-uncompressed.ARW "https://raw.pixls.us/getfile.php/2418/nice/Sony%20-%20ILCE-7M3%20-%2014bit%2014bit%20uncompressed%20(3:2).ARW" \
    ece80551abf64949dbe826985a80f1d9b265401ee4ea6b989e1829549616fdcd
# Sony ILCE-7M4, 14-bit (3:2) (CC0)
get a7m4.ARW "https://raw.pixls.us/getfile.php/6932/nice/Sony%20-%20ILCE-7M4%20-%2014bit%20(3:2).ARW" \
    73c79fd9fbd73dff89548b611aaedc3c5a7e3412ec190c23881ea8434ff2214c
