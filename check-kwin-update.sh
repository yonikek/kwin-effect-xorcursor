#!/bin/sh
# Builds the effect (and runs its tests) against the KWin of the given nixpkgs ref,
# so an incompatible KWin update is noticed before the system is upgraded.
# Usage: ./check-kwin-update.sh [nixpkgs flake ref]
set -eu
ref="${1:-github:NixOS/nixpkgs/nixos-unstable-small}"
cd "$(dirname "$0")"

if nix flake check --refresh --print-build-logs --no-write-lock-file \
    --override-input nixpkgs "$ref"; then
    echo "OK: the effect builds against KWin from $ref"
else
    echo "FAILED: the effect does not build (or its tests fail) against $ref" >&2
    exit 1
fi
