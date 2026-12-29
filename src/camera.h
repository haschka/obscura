/*
 * camera.h - the three cameras: pictures to look at, pictures to keep, and a
 * lens that finds its focus. Everything runs in threads of its own and says
 * so with ui_wake().
 *
 * MIT License.
 */
#ifndef CAMERA_H
#define CAMERA_H

#include "scan.h"

enum { CAM_REAR, CAM_FRONT, CAM_IR, CAM_N, CAM_OFF = CAM_N };
extern const char *const cam_names[CAM_N];

typedef struct {
	int which;           /* the camera that runs, CAM_OFF while none does  */
	int starting;
	int focusing, lens;  /* lens: 0 far .. 1023 near, -1 there is none     */
	double fps;
	int light;           /* the infrared LED                               */
	char error[256];     /* "" when all is well                            */
	int page;            /* a sheet is in view, at                         */
	double q[8];
} CamState;

void cam_init(const char *rear, const char *front); /* libcamera names or NULL */
void cam_use(int which);                /* returns at once                  */
void cam_light(int on);                 /* infrared only                    */
void cam_find_pages(int on);
void cam_state(CamState *s);
int  cam_look(Img *into, unsigned *seq); /* 1 when there was a newer picture; into is reused */
void cam_focus(double x, double y);     /* at a place, parts of the picture */
void cam_lens(int pos);                 /* by hand; -1 gives it back        */
/* the sharpest of n pictures, or their mean against the noise of a dark room */
void cam_shoot(int n, int mean);
int  cam_shot(Img *m);                  /* 1 when there is one: yours now   */
void cam_quit(void);

/* the sweep of the lens, apart from any camera, so that it can be tested */
typedef struct {
	int state, n, wait, best_i, from;
	double best, prev, next, last, up;
	int pos;             /* where the lens ought to be                     */
} Sweep;
enum { SW_IDLE, SW_UP, SW_BACK, SW_DOWN, SW_SETTLE };
void sweep_start(Sweep *s);
int  sweep_step(Sweep *s, double sharp); /* once a frame; 1 when done      */

#endif
