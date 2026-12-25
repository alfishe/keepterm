#!/bin/sh
# Regenerates third_party/wayland-protocols/generated/ from its xml/ with wayland-scanner.
# The committed output is from wayland-scanner 1.22.0 (third_party/MANIFEST.toml); another
# scanner version changes the header comment and may change the code: update the manifest.
set -eu
root=$(cd "$(dirname "$0")/.." && pwd)
dir="$root/third_party/wayland-protocols"
scanner=${WAYLAND_SCANNER:-wayland-scanner}
"$scanner" --version
for xml in "$dir"/xml/*.xml; do
    name=$(basename "$xml" .xml)
    "$scanner" client-header "$xml" "$dir/generated/$name-client-protocol.h"
    "$scanner" private-code "$xml" "$dir/generated/$name-protocol.c"
done
