/*
 * scan.h - from a photograph of a sheet to a page: find its corners, lay it
 * flat, make the paper white, write JPEG and PDF. No camera, no X11.
 *
 * MIT License.
 */
#ifndef SCAN_H
#define SCAN_H

#include <stddef.h>

typedef struct { int w, h; unsigned char *d; } Img;    /* rows of 4 bytes: b g r x */

enum { LOOK_COLOUR, LOOK_GREY, LOOK_PHOTO, LOOK_N };
extern const char *const look_names[LOOK_N];

Img  img_new(int w, int h);                            /* d is NULL without memory */
void img_free(Img *m);
void img_mirror(Img *m);
Img  img_turn(const Img *m, int quarters);             /* clockwise */
Img  img_small(const Img *m, int by);                  /* means of by x by pixels  */

/* q: x y of the corners as parts of the width and height, clockwise from the
 * upper left. 0 when there is no sheet to be seen. */
int  page_find(const Img *m, double q[8]);
Img  page_flat(const Img *m, const double q[8]);
void page_look(Img *m, int look);

int  jpeg_write(const char *path, const Img *m, int quality, int grey, double dpi, const char *model);
int  jpeg_size(const char *path, int *w, int *h);
int  pdf_write(const char *path, char *const *jpegs, int n); /* the files go in as they are */

#endif
