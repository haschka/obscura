# Copyright 2026 Thomas Haschka
# Distributed under the terms of the MIT License

EAPI=8

# Live ebuild: builds the default branch of the GitHub repository.  The
# checkout carries no generated configure, so autotools regenerates it.
EGIT_REPO_URI="https://github.com/haschka/obscura.git"

# configure.ac has no LT_INIT, so eautoreconf never runs libtoolize.
WANT_LIBTOOL=none

inherit autotools git-r3 optfeature

DESCRIPTION="Photographs and document scans with a tablet, on X11"
HOMEPAGE="https://github.com/haschka/obscura"

# The colour calibration of the cameras of the Surface Go 4 is not free to
# give away, so it is neither in the repository nor on a mirror.
CALIBRATION="obscura-calibration-surface-go-4.tar.xz"
SRC_URI="calibration? ( ${CALIBRATION} )"

LICENSE="MIT calibration? ( all-rights-reserved )"
SLOT="0"
# live ebuild, deliberately without KEYWORDS
IUSE="+calibration"
RESTRICT="calibration? ( bindist fetch mirror )"

RDEPEND="
	media-libs/gst-plugins-base:1.0[egl,opengl]
	media-libs/gstreamer:1.0
	media-libs/libcamera[gstreamer]
	media-libs/libjpeg-turbo:=
	x11-libs/cairo[X]
	>=x11-libs/pango-1.44[X]
	x11-libs/libX11
	x11-libs/libXi
"
DEPEND="${RDEPEND}"
BDEPEND="virtual/pkgconfig"

pkg_nofetch() {
	einfo "Put your own copy of"
	einfo "  ${CALIBRATION}"
	einfo "into your DISTDIR (/var/cache/distfiles unless you changed it)."
	einfo "Without it, set USE=-calibration: the pictures then have neutral,"
	einfo "paler colours."
}

src_unpack() {
	git-r3_src_unpack
	use calibration && unpack "${CALIBRATION}"
}

src_prepare() {
	default
	if use calibration; then
		cp "${WORKDIR}"/obscura-calibration/simple/*.yaml tuning/simple/ || die
	fi
	eautoreconf
}

src_install() {
	default
	dodoc LICENSE
}

pkg_postinst() {
	elog "Pictures go to ~/pictures.  C-x d in obscura, or the folder button, chooses"
	elog "another place and remembers it; obscura -d DIR does so for one time."

	optfeature "the interface font, DejaVu Sans Mono, shared with nebu, pinsel and veda" \
		media-fonts/dejavu
}
