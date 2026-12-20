# Mostik GUI 0.1.0

First public release for Arch Linux x86_64. Mostik runs Tor with WebTunnel bridges and exposes a local SOCKS5 proxy.

- Fetch bridges through Moat or import them from text, an image QR code, or a camera.
- See the active bridge set and Tor's observations for individual bridges.
- Review connection and recovery events in the in-app log.
- Resume after network loss and request fresh Tor circuits before restarting a stuck instance.

Download the Arch package and install it with `sudo pacman -U ./mostik-gui-0.1.0-1-x86_64.pkg.tar.zst`. The source tarball and PKGBUILD are also attached. The default SOCKS5 port is 9050. The optional camera feature uses FFmpeg.

This project was vibe-coded with OpenAI Codex. The source is licensed under GPL-3.0-only.
