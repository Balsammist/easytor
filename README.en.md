# Mostik GUI

[English](README.en.md) · [Русский](README.md) · [Releases](https://github.com/Balsammist/mostik-gui/releases)

Mostik GUI connects to Tor and exposes a local SOCKS5 proxy. It is the GTK 4 desktop application for Mostik, with a Material 3–inspired interface. The project was vibe-coded with OpenAI Codex.

## Install on Arch Linux

Download `mostik-gui-0.1.0-1-x86_64.pkg.tar.zst` from the [release](https://github.com/Balsammist/mostik-gui/releases/tag/v0.1.0), then run:

```sh
sudo pacman -U ./mostik-gui-0.1.0-1-x86_64.pkg.tar.zst
```

Open **Mostik** from the application menu. Install FFmpeg for camera QR scanning (`sudo pacman -S ffmpeg`). The package targets Arch Linux x86_64. It depends on system Tor and includes a verified Lyrebird executable. Mostik runs its own Tor instance.

## Settings and connection

**Settings** includes Russian and English, the local SOCKS5 port (9050 by default), the bridge request country (RU by default), and startup connection. Mostik stores settings in the private `${XDG_STATE_HOME:-$HOME/.local/state}/mostik-gui` directory. The `--port`, `--country`, `--mode` and `--connect` flags override settings for the current launch.

Choose **Automatic**, **Manual bridges**, **Fetched bridges**, **Direct Tor**, **Snowflake**, **obfs4**, or **Meek** from **Connection method**. Automatic mode tries saved bridges, asks Tor Project for bridges and falls back to bundled transports. Select Direct Tor explicitly if you want to connect without bridges.

In **Manage bridges**, enable or disable individual bridges, remove entries, or edit the lists as text. The page shows the current source, route, and bridge observations from Tor. **Fetch more** asks Tor Project for bridges of the selected transport and appends new lines while the current session continues. Mostik tries HTTPS and can use Moat through bundled Lyrebird without an external VPN. If only Telegram is available, open the official bot from the bridge page and import its reply. Mostik saves fetched bridges before testing them. Tor Project may return entries already in the list. Use **Use manual bridges** or **Use fetched bridges** to apply changes. You can also paste bridge lines or import a QR code from an image or camera. Mostik accepts WebTunnel, obfs4, Snowflake, Meek, and plain Tor bridge lines.

Set Throne or another client to SOCKS5 `127.0.0.1:9050`, or use the port shown in Settings. Pass hostnames through SOCKS5 for name resolution. Mostik checks SOCKS5 egress every 15 seconds and attempts to recover a dropped connection. See **Log** for diagnostic messages. Mostik listens on local SOCKS5. Settings remain available while connected, and port changes take effect on the next connection.

In **Settings → Discord integration**, Mostik detects native Discord and Vesktop launchers. Install the integration once and use the usual application menu entry or Discord link. It starts Mostik if needed and waits for the current SOCKS5 port. Chat uses Tor; voice connects directly. Quit an already running Discord from the tray before the first integrated launch. An existing login autostart entry uses Mostik as well. Remove the integration in Settings to restore the original entries.

## Build from source

See the [PKGBUILD](PKGBUILD) for dependencies and build commands. For development, run `make`, `make test`, or `make test-offline`. The offline test uses a separate Linux network namespace to check route loss and recovery. You can point a source build at an extracted Tor Expert Bundle with `--bundle DIR`.

The first release targets Arch Linux. A separate Mostik CLI/TUI is planned. Windows may be considered later.

## Credits and license

- Balsammist — project author.
- OpenAI Codex — implementation, testing, and documentation assistance.

Mostik GUI source is licensed under [GPL-3.0-only](LICENSE). Tor and Lyrebird are covered by their own licenses.
