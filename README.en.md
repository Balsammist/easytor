# Mostik GUI

[English](README.en.md) · [Русский](README.md) · [Releases](https://github.com/Balsammist/mostik-gui/releases)

Mostik GUI connects to Tor through WebTunnel bridges and exposes a local SOCKS5 proxy. It is the GTK 4 desktop application for Mostik, with a Material 3–inspired interface. The project was vibe-coded with OpenAI Codex.

## Install on Arch Linux

Download `mostik-gui-0.1.0-1-x86_64.pkg.tar.zst` from the [release](https://github.com/Balsammist/mostik-gui/releases/tag/v0.1.0), then run:

```sh
sudo pacman -U ./mostik-gui-0.1.0-1-x86_64.pkg.tar.zst
```

Open **Mostik** from the application menu. Install FFmpeg for camera QR scanning (`sudo pacman -S ffmpeg`). The package targets Arch Linux x86_64. It depends on system Tor and includes a verified Lyrebird executable. Mostik runs its own Tor instance.

## Connect

1. Fetch WebTunnel bridges, paste bridge lines, or import a QR code from an image or the camera.
2. Select **Connect**. **Bridge list** shows the active set, route, and what Tor has observed about each bridge. Manual and fetched sets are stored separately.
3. In Throne or another client, configure SOCKS5 at `127.0.0.1:9050` for TCP. To use a different port, run `mostik-gui --port 9051`. Pass destination hostnames through SOCKS5.

Mostik checks Tor egress through SOCKS5 every 15 seconds. After a failure, it asks Tor for fresh circuits before restarting the process. After a network outage, checks resume when a route returns. The **Log** shows connection and recovery events.

Automatic bridge retrieval uses Tor Project's Moat service. The default country is Russia. Use `--country` to select another country. Set `MOSTIK_FALLBACK_SOCKS=127.0.0.1:PORT` to provide a local fallback proxy for WebTunnel.

## Build from source

See the [PKGBUILD](PKGBUILD) for dependencies and build commands. For development, run `make`, `make test`, or `make test-offline`. The offline test uses a separate Linux network namespace to check route loss and recovery. You can point a source build at an extracted Tor Expert Bundle with `--bundle DIR`.

The first release targets Arch Linux. A separate Mostik CLI/TUI is planned. Windows may be considered later.

## Credits and license

- Balsammist — project author.
- OpenAI Codex — implementation, testing, and documentation assistance.

Mostik GUI source is licensed under [GPL-3.0-only](LICENSE). Tor and Lyrebird are covered by their own licenses.
