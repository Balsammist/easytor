# Mostik GUI 0.2.4 preview

- Build the shared GTK interface for Windows 11 x64 with bundled Tor and Lyrebird.
- Probe SOCKS5 after Windows route and interface changes, request fresh Tor circuits and restart the owned process tree on the same port if probes continue to fail.
- Add Media Foundation camera capture and an Electron-compatible client launcher on Windows.
- Linux regression tests and the Wine checks passed. Native Windows validation for Throne, the camera, Discord/Vesktop, Telegram reconnect and voice is pending.

# Mostik GUI 0.2.3

- Detect native Discord and Vesktop clients in Settings and install a reversible per-user launcher integration.
- Start Mostik from the normal Discord launcher when needed and use its current SOCKS5 port for chat. Voice connects directly using the bundled Linux voice integration.

# Mostik GUI 0.2.2

- Import valid bridge lines from QR codes containing a mix of valid and incomplete entries.
- Capture higher-resolution camera frames for QR decoding.
- Open Settings while Tor runs. Port changes take effect on the next connection.
- Expose local SOCKS5 without an upstream proxy or system-wide routing changes.
- Request bridges over HTTPS or through the Tor Project Moat transport. Open the official Telegram bot from the bridge page.

# Mostik GUI 0.2.1

- Redesigned the connection and bridge management screens with Material 3 color and typography roles.
- Import bridge QR codes from an image or camera while Tor is connected. Imported bridges are saved for a future connection.
- Disable the upstream proxy in Settings when your local proxy uses Mostik as its own SOCKS5 server.
- Keep routine successful probes in the status display and reserve log entries for connection changes.

# Mostik GUI 0.2.0

- English and Russian UI, with a saved SOCKS5 port, bridge request country, and startup connection preference.
- Bridge lists support adding, editing, removing, and toggling individual bridges. Requests append new entries and can run while connected.
- Choose automatic selection, either saved list, direct Tor, Snowflake, obfs4, or Meek.
- Existing Mostik state and the original manual and automatic bridge files are supported.

# Mostik GUI 0.1.0

First public release for Arch Linux x86_64. Mostik runs Tor with WebTunnel bridges and exposes a local SOCKS5 proxy.

- Fetch bridges through Moat or import them from text, an image QR code, or a camera.
- See the active bridge set and Tor's observations for individual bridges.
- Review connection and recovery events in the in-app log.
- Resume after network loss and request fresh Tor circuits before restarting a stuck instance.

Download the Arch package and install it with `sudo pacman -U ./mostik-gui-0.1.0-1-x86_64.pkg.tar.zst`. The source tarball and PKGBUILD are also attached. The default SOCKS5 port is 9050. The optional camera feature uses FFmpeg.

This project was vibe-coded with OpenAI Codex. The source is licensed under GPL-3.0-only.
