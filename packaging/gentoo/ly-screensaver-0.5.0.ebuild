# Copyright 2026 Chand Singh
# Distributed under the terms of the GNU General Public License v2

EAPI=8

DESCRIPTION="Minimal ly-inspired TUI screen locker"
HOMEPAGE="https://github.com/chandsingh150108-stack/ly-screensaver"
SRC_URI="https://github.com/chandsingh150108-stack/ly-screensaver/archive/refs/tags/v${PV}.tar.gz -> ${P}.tar.gz"
S="${WORKDIR}/${P}"

LICENSE="GPL-2.0-only"
SLOT="0"
KEYWORDS="~amd64 ~arm64"
IUSE="+X +wayland"

RDEPEND="
	sys-libs/pam
	sys-libs/zlib
	X? ( x11-libs/libX11 )
	wayland? (
		dev-libs/wayland
		x11-libs/libxkbcommon
	)
"
DEPEND="${RDEPEND}
	wayland? ( >=dev-libs/wayland-protocols-1.25 )
"
BDEPEND="
	virtual/pkgconfig
	wayland? ( >=dev-util/wayland-scanner-1.15 )
"

src_compile() {
	emake \
		PREFIX="${EPREFIX}/usr" \
		X11="$(usex X 1 0)" \
		WAYLAND="$(usex wayland 1 0)"
}

src_install() {
	emake \
		DESTDIR="${D}" \
		PREFIX="${EPREFIX}/usr" \
		PAMDIR="${EPREFIX}/etc/pam.d" \
		X11="$(usex X 1 0)" \
		WAYLAND="$(usex wayland 1 0)" \
		install
	dodoc README.md LICENSE
}
