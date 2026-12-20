#!/usr/bin/env bash
set -euo pipefail

source_dir="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)"
output="$(realpath -m -- "${1:?Usage: bash package-portable.sh OUTPUT.zip [TOR_BUNDLE.tar.gz]}")"
version=16.0.4
bundle_sha256=a604c095282582fb7a466a47c945715f0ea148cbe8bbfe71a070970c702dbbd9
work="$(mktemp -d "${TMPDIR:-/tmp}/mostik-package.XXXXXXXX")"
trap 'rm -rf -- "$work"' EXIT

if [[ -n "${2:-}" ]]; then
    bundle="$(realpath -- "$2")"
else
    bundle="$work/tor-expert-bundle.tar.gz"
    url="https://dist.torproject.org/torbrowser/$version/tor-expert-bundle-windows-x86_64-$version.tar.gz"
    curl --fail --silent --show-error --location --retry 3 --max-time 240 --output "$bundle" "$url"
fi
printf '%s  %s\n' "$bundle_sha256" "$bundle" | sha256sum --check

root="$work/Mostik"
mkdir -p "$root" "$(dirname -- "$output")"
tar --extract --gzip --file "$bundle" --directory "$root" --no-same-owner --no-same-permissions
test -f "$root/tor/tor.exe"
test -f "$root/tor/pluggable_transports/lyrebird.exe"
test -f "$root/tor/pluggable_transports/pt_config.json"
test -f "$root/data/geoip"
(
    cd -- "$source_dir"
    go test ./...
    GOOS=windows GOARCH=amd64 CGO_ENABLED=0 go build -trimpath -buildvcs=false -o "$root/Mostik.exe" .
)
cp -- "$source_dir/PORTABLE.txt" "$root/README.txt"
cp -- "$source_dir/../LICENSE" "$root/LICENSE-Mostik.txt"
printf 'Tor Expert Bundle %s (Windows x64)\nUpstream SHA-256 %s\n' "$version" "$bundle_sha256" > "$root/TOR-VERSION.txt"
(
    cd -- "$work"
    zip -q -X -r "$work/Mostik.zip" Mostik
    unzip -tq "$work/Mostik.zip"
)
mv -- "$work/Mostik.zip" "$output"
(
    cd -- "$(dirname -- "$output")"
    sha256sum "$(basename -- "$output")" > SHA256SUMS
)
