#!/usr/bin/env bash
# Build a macOS .pkg installer for DaVinci Resolve (and other OFX hosts).
# Installs FilmStripeClean.ofx.bundle to /Library/OFX/Plugins (requires admin at install time).
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT"

if [[ "$(uname -s)" != "Darwin" ]]; then
	echo "build-pkg.sh: macOS only." >&2
	exit 1
fi

if ! command -v pkgbuild >/dev/null 2>&1; then
	echo "build-pkg.sh: pkgbuild not found (install Xcode Command Line Tools)." >&2
	exit 1
fi

make clean
make "$@"

major=$(awk '/#define kPluginVersionMajor/ { print $3; exit }' FilmStripeCleanPlugin.cpp)
minor=$(awk '/#define kPluginVersionMinor/ { print $3; exit }' FilmStripeCleanPlugin.cpp)
ver="${major}.${minor}"
# pkg version: three numeric segments
pkg_version="${major}.${minor}.0"

stage=$(mktemp -d)
trap 'rm -rf "$stage"' EXIT

mkdir -p "$stage/Library/OFX/Plugins"
export COPYFILE_DISABLE=1
rsync -a --no-links --exclude='._*' FilmStripeClean.ofx.bundle/ "$stage/Library/OFX/Plugins/FilmStripeClean.ofx.bundle/"
find "$stage" -name '._*' -delete 2>/dev/null || true

mkdir -p dist
out="dist/FilmStripeClean-${ver}-macOS-Installer.pkg"

pkgbuild \
	--root "$stage" \
	--identifier com.imhgroup.filmstripeclean.ofx \
	--version "$pkg_version" \
	--install-location / \
	--ownership recommended \
	"$out"

echo "Installer: $ROOT/$out"
echo "Install: double-click the .pkg and follow the prompts (admin password)."
echo "Then restart DaVinci Resolve. OpenFX → IMH Group Plugins → Film → Restore → Film Stripe Clean."

if [[ -n "${INSTALLER_SIGN_IDENTITY:-}" ]]; then
	productsign --sign "$INSTALLER_SIGN_IDENTITY" "$out" "${out}.signed"
	mv "${out}.signed" "$out"
	echo "Signed installer with: $INSTALLER_SIGN_IDENTITY"
fi
