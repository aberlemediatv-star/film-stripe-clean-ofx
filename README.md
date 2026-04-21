# Film Stripe Clean (OpenFX)

OpenFX-Plugin für DaVinci Resolve und andere OFX-Hosts: reduziert vertikales Banding und Spalten-Streifen bei gescanntem Film (u. a. Kantenschutz, Ränder, Temporal, LUT, Farbstich-Presets).

**Hersteller-Menü:** IMH Group Plugins → Film → Restore → *Film Stripe Clean*

## Voraussetzungen (macOS)

- Xcode Command Line Tools (`clang`, `make`)
- [DaVinci Resolve](https://www.blackmagicdesign.com/products/davinciresolve) installiert (liefert das OpenFX-SDK unter dem Standardpfad im `Makefile`)

## Bauen

```bash
cd FilmStripeCleanPlugin
make
```

Universal Binary (Apple Silicon + Intel): Standard im `Makefile`. Optional: `make ARCH_FLAGS='-arch arm64'` usw.

## Installation (ohne Installer)

```bash
make install              # /Library/OFX/Plugins (sudo)
make install-resolve-user # ~/Library/OFX/Plugins
```

Resolve danach neu starten.

## macOS-Installer (.pkg)

```bash
make installer-pkg
```

Ergebnis: `FilmStripeCleanPlugin/dist/FilmStripeClean-*-macOS-Installer.pkg` → installiert nach `/Library/OFX/Plugins`.

## Auf GitHub bringen

1. Auf [GitHub](https://github.com/new) ein **neues Repository** anlegen (ohne README, wenn du lokal schon committest).
2. Lokal:

```bash
cd "OpenFX 3"   # dieses Repo-Root
git remote add origin https://github.com/DEIN_USER/DEIN_REPO.git
git branch -M main
git push -u origin main
```

SSH statt HTTPS geht mit `git@github.com:DEIN_USER/DEIN_REPO.git`.

## Lizenz

Sofern nicht anders gekennzeichnet, gilt der Code im Projektverzeichnis wie von dir/den Rechteinhabern vorgesehen — bei öffentlicher Veröffentlichung eine `LICENSE`-Datei ergänzen.
