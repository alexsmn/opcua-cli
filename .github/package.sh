#!/usr/bin/env bash
# Stages a release package: package.sh NAME BINARY VCPKG_TRIPLET_DIR
#
# Creates dist/NAME with the program, the README, our licence and the licences
# of the libraries that are linked into the program. Those licences ask for
# their text to accompany a binary. Used on all three platforms.
set -euo pipefail

name=$1
binary=$2
installed=$3

mkdir -p "dist/$name/bin"
cp "$binary" "dist/$name/bin/"
cp README.md LICENSE "dist/$name/"

for library in open62541 open62541pp openssl boost-json; do
  printf '==== %s ====\n\n' "$library"
  cat "$installed/share/$library/copyright"
  printf '\n\n'
done > "dist/$name/THIRD_PARTY_LICENSES"
