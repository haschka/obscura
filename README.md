# obscura

**Photographs and scans with a tablet, on X11.** A large button under the thumb takes the picture; in document
mode the sheet is found, laid flat and made white, and the pages grow into a PDF.

Plain C, Xlib, XInput 2, cairo, pango, GStreamer with libcamera, and libjpeg. It shares its interface with nebu, veda, pinsel,
xfiles and moiety.

![a scan being looked over](docs/screenshot.png)

* **One thumb.** The shutter is 24 mm wide and sits where the hand holds the tablet; `s` moves it to the other side. It
  takes the picture when it is let go: the sharpest of five, so that the press does not blur it.
* **Scans.** The outline of the sheet is shown while you aim. After the picture its corners can be dragged, and the same button
  keeps the page. Every page is on the disk and in the PDF before the next one.
* **Looks.** Colour or grey on white paper, with the shadows of the room taken away, or as photographed.
* **Focus.** The lens sweeps up and down once, in under four seconds, and again when the scene changes. A tap focuses there.
* **Three cameras.** Rear (3256x2448), front (2584x1944) and infrared (640x480), as they are in a Surface Go 4.
* **Night.** The mean of twelve pictures against the noise.

## Run

    obscura                 # scan documents
    obscura -p              # photographs
    obscura -c infrared
    obscura -f              # on the whole screen; F11 or the corners at the top right change it

Pictures go to `~/pictures`: `photo-DATE.jpg`, `scan-DATE.pdf` and its pages in `scan-DATE/`. Deleted ones stay as
`*.deleted`. `C-x d`, or the folder button, chooses another place and remembers it in `~/.config/obscura/directory`. For
one time, `-d` or `OBSCURA_DIR` say where.

The colour tuning for libcamera is installed with obscura and found by itself. The one that comes with it is neutral, so
colours are pale; `--tuning DIR` or `LIBCAMERA_IPA_CONFIG_PATH` name another, a directory that holds `simple/SENSOR.yaml`.

X resources:

    obscura.pictures: /data/pictures
    obscura.tuning:   /path/to/libcamera/ipa     ! colour tuning, LIBCAMERA_IPA_CONFIG_PATH
    obscura.rear:     libcamera name of a camera, when it is another machine
    obscura.front:    ...

The infrared light is off unless asked for (`l`), goes out after two minutes, and needs a driver with the
parameter `surface_ir_strobe`. Keep 40 cm away from it and do not stare into it.

## Build

Needs a C compiler, `pkg-config`, the development files of `x11`, `xi`, `cairo`, `pangocairo`, `libjpeg` and `gstreamer` (base, with OpenGL), and
the GStreamer plugin of libcamera to run.

    ./autogen.sh      # only in a git checkout
    ./configure
    make
    make check
    make install      # the default prefix is /usr/local

`gentoo/` holds a live ebuild. With `USE=calibration`, the default, it wants a file with the calibration of the cameras,
`obscura-calibration-surface-go-4.tar.xz`, which is not free to be given away and has to be put into the distfiles by hand.
Without that file, build it with `USE=-calibration`.
