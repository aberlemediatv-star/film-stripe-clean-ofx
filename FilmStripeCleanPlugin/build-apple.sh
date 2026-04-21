#!/usr/bin/env bash
# Universal macOS OFX bundle (arm64 + x86_64) for Apple Silicon and Intel.
# Requires: Xcode CLI tools, DaVinci Resolve OpenFX SDK at OPENFX_SDK (see Makefile).
set -euo pipefail

ROOT="$(cd "$(dirname "$0")" && pwd)"
cd "$ROOT"

if [[ "$(uname -s)" != "Darwin" ]]; then
	echo "build-apple.sh: must run on macOS." >&2
	exit 1
fi

make clean
make "$@"

major=$(awk '/#define kPluginVersionMajor/ { print $3; exit }' FilmStripeCleanPlugin.cpp)
minor=$(awk '/#define kPluginVersionMinor/ { print $3; exit }' FilmStripeCleanPlugin.cpp)
ver="${major}.${minor}"
out="dist/FilmStripeClean-${ver}-macOS-universal"

rm -rf "$out"
mkdir -p "$out"
cp -R FilmStripeClean.ofx.bundle "$out/"

if [[ -n "${SIGNING_IDENTITY:-}" ]]; then
	cmd=(codesign --force --deep --options runtime --sign "$SIGNING_IDENTITY")
	if [[ -n "${ENTITLEMENTS_PATH:-}" && -f "${ENTITLEMENTS_PATH}" ]]; then
		cmd+=(--entitlements "${ENTITLEMENTS_PATH}")
	fi
	cmd+=("$out/FilmStripeClean.ofx.bundle")
	"${cmd[@]}"
	echo "Codesigned with: ${SIGNING_IDENTITY}"
fi

echo "Output: $out/FilmStripeClean.ofx.bundle"
echo "DaVinci Resolve (macOS): copy bundle to an OFX folder, then restart Resolve."
echo "  All users: sudo cp -R \"$out/FilmStripeClean.ofx.bundle\" /Library/OFX/Plugins/"
echo "  Your user:  cp -R \"$out/FilmStripeClean.ofx.bundle\" \"\$HOME/Library/OFX/Plugins/\""
echo "In Resolve: Effects library → OpenFX → IMH Group Plugins → Film → Restore → Film Stripe Clean."
