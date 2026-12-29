bin_PROGRAMS = obscura
obscura_SOURCES = src/ui.h src/ui.c src/scan.h src/scan.c src/camera.h src/camera.c src/main.c
obscura_CPPFLAGS = -DVERSION='"$(PACKAGE_VERSION)"' -DTUNINGDIR='"$(pkgdatadir)/tuning"'
obscura_CFLAGS = -std=gnu11 -Wall -Wextra -Wno-unused-parameter -Wno-format-truncation $(DEPS_CFLAGS)
obscura_LDADD = $(DEPS_LIBS)

# colour tuning for libcamera, found there by the program
tuningdir = $(pkgdatadir)/tuning/simple
dist_tuning_DATA = tuning/simple/ov5693.yaml tuning/simple/ov8865.yaml

dist_man_MANS = obscura.1
dist_doc_DATA = README.md

# no display, no camera needed
TESTS = tests/run.sh
AM_TESTS_ENVIRONMENT = PROGRAM='$(abs_builddir)/obscura$(EXEEXT)'; export PROGRAM;
EXTRA_DIST = autogen.sh LICENSE tests/run.sh docs/screenshot.png
