# Maintainer: Balsammist <217761300+Balsammist@users.noreply.github.com>
pkgname=mostik-gui
pkgver=0.1.0
pkgrel=1
pkgdesc='GTK desktop proxy for Tor over WebTunnel bridges'
arch=('x86_64')
url='https://github.com/Balsammist/mostik-gui'
license=('GPL-3.0-only' 'BSD-3-Clause' 'custom:Lyrebird-notices')
depends=('curl' 'gcc-libs' 'gdk-pixbuf2' 'glib2' 'glibc' 'gtk4' 'json-glib' 'tor' 'zxing-cpp')
makedepends=('pkgconf')
checkdepends=('ffmpeg' 'python' 'qrencode')
optdepends=('ffmpeg: camera QR scanning')
options=('!debug' '!lto')
_bundle_version=16.0.4
_bundle="tor-expert-bundle-linux-x86_64-${_bundle_version}.tar.gz"
source=("${url}/releases/download/v${pkgver}/${pkgname}-${pkgver}.tar.gz"
        "https://archive.torproject.org/tor-package-archive/torbrowser/${_bundle_version}/${_bundle}")
noextract=("${_bundle}")
sha256sums=('8a259c84c4af1d60deecd0331b13cb9d1633060754e93b335a86c1eddcf4fc38'
            'a5ac5838df392c793e98170ff86b4de01d85e9ac11a6471e5c8b6b60c83fc6c7')

prepare() {
    mkdir -p "${srcdir}/lyrebird"
    bsdtar -xf "${srcdir}/${_bundle}" -C "${srcdir}/lyrebird" \
        tor/pluggable_transports/lyrebird docs/lyrebird.txt
}

build() {
    cd "${srcdir}/${pkgname}-${pkgver}"
    make VERSION="$pkgver" \
        CFLAGS="$CFLAGS -march=x86-64 -mtune=generic" \
        CXXFLAGS="$CXXFLAGS -march=x86-64 -mtune=generic"
}

check() {
    cd "${srcdir}/${pkgname}-${pkgver}"
    MOSTIK_TEST_TMP="$srcdir" GIO_USE_NETWORK_MONITOR=base make test
}

package() {
    cd "${srcdir}/${pkgname}-${pkgver}"
    make VERSION="$pkgver" DESTDIR="$pkgdir" \
        LYREBIRD="${srcdir}/lyrebird/tor/pluggable_transports/lyrebird" install
    install -Dm644 LICENSE "$pkgdir/usr/share/licenses/$pkgname/LICENSE"
    install -Dm644 "${srcdir}/lyrebird/docs/lyrebird.txt" "$pkgdir/usr/share/licenses/$pkgname/lyrebird.txt"
}
