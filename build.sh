#!/bin/sh
# Build MaiRaw.  Usage: sh build.sh                 -> native build (./mairaw or mairaw.exe)
#                       sh build.sh <target> <out>  -> cross build with zig cc (e.g. x86_64-linux-gnu, aarch64-macos)
# Compiler: $CC if set, otherwise "zig cc". Any C11 compiler works for a native build.
cd "$(dirname "$0")"
CC="${CC:-zig cc}"
SRC="src/mairaw.c src/arw.c src/coeur.c src/lj4.c src/lj92.c src/jpg.c src/cm.c src/sha256.c src/gpu.c src/craw.c"
FL="-O3 -std=c11 -fwrapv -ffp-contract=off -Wall -Wno-unused-function"
case "$(uname -s 2>/dev/null)" in MINGW*|MSYS*|CYGWIN*|Windows*) NLIB="-lshell32 -lcomdlg32 -lole32 -luser32 -lgdi32"; NOUT=mairaw.exe ;; *) NLIB="-lpthread -ldl -lm"; NOUT=mairaw ;; esac
if [ -z "$1" ]; then
  $CC $FL -march=native -o "${OUT:-$NOUT}" $SRC $NLIB
else
  T="$1"; O="$2"
  case "$T" in *windows*) LIB="-lshell32 -lcomdlg32 -lole32 -luser32 -lgdi32" ;; *) LIB="-lpthread -lm" ;; esac
  $CC $FL -target "$T" -o "$O" $SRC $LIB
fi
