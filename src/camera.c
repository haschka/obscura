/*
 * camera.c - see camera.h.
 *
 * The colour cameras come through libcamera and GStreamer. Each full picture
 * is only looked at when it is wanted; a small one from the graphics chip is
 * for the screen, the focus and the search for a sheet. The infrared camera
 * is read raw, through V4L2.
 *
 * MIT License.
 */
#define _GNU_SOURCE
#include "camera.h"
#include "ui.h"

#include <errno.h>
#include <fcntl.h>
#include <glob.h>
#include <math.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

#include <gst/app/gstappsink.h>
#include <gst/gst.h>
#include <gst/video/video.h>
#include <linux/media.h>
#include <linux/v4l2-controls.h>
#include <linux/v4l2-subdev.h>
#include <linux/videodev2.h>

const char *const cam_names[CAM_N] = { "rear", "front", "infrared" };
static const struct { int w, h, pw, ph; } size[2] = { { 3256, 2448, 1088, 816 }, { 2584, 1944, 1088, 818 } };
static const char *name[2] = { "\\_SB_.PC00.I2C5.CAMR", "\\_SB_.PC00.I2C3.CAMF" };

static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t cv = PTHREAD_COND_INITIALIZER;
static pthread_t boss;
static int want = CAM_OFF, quitting, find_pages, restart;
static CamState st = { .which = CAM_OFF, .lens = -1 };

static Img look;                       /* the picture for the screen     */
static unsigned look_seq;
static double last_frame;

static struct { int n, mean, left, skip; double best; Img m; unsigned short *sum; double deadline; } shot;
static Img taken;
static int have_taken;

static int lens_fd = -1;
static Sweep sw;
static int lens_manual;
static double roi[4] = { 0.25, 0.25, 0.75, 0.75 };
static double ref_sharp, ref_mean, old_mean;
static int still_n, changed_n, seen_n;

static void
fail(const char *fmt, const char *a)
{
	pthread_mutex_lock(&mu);
	snprintf(st.error, sizeof st.error, fmt, a);
	pthread_mutex_unlock(&mu);
	ui_wake();
}

/* ------------------------------------------------------------------ focus */

/* What is seen now is what the lens did some frames ago, and nobody knows how
 * many. So the lens goes up without waiting, and down again: the sharpest
 * place comes too late both times, in opposite directions, and between the
 * two lies the truth, for steps of 48 up and 24 down at a third of the way. */
enum { UP = 48, DOWN = 24 };

void
sweep_start(Sweep *s)
{
	memset(s, 0, sizeof *s);
	s->state = SW_UP, s->wait = 5, s->best = -1;
}

static double
top_of(const Sweep *s, int step)      /* a parabola through the three highest */
{
	double d = s->prev - 2 * s->best + s->next, o = 0;
	if(s->prev > 0 && s->next > 0 && d < 0) o = 0.5 * (s->prev - s->next) / d;
	return s->from + step * (s->best_i + o);
}

static void
climb(Sweep *s, double v)
{
	if(s->n - 1 == s->best_i && s->n) s->next = v;
	if(v > s->best) s->best = v, s->best_i = s->n, s->prev = s->last, s->next = 0;
	s->last = v, s->n++;
}

int
sweep_step(Sweep *s, double v)
{
	switch(s->state) {
	case SW_UP:
		if(s->wait) { s->pos = 0; s->wait--; return 0; }
		climb(s, v);
		s->pos = s->n * UP > 1023 ? 1023 : s->n * UP;
		/* well past the top, or at the end and everything has been seen */
		if((v < 0.6 * s->best && s->n > s->best_i + 4) || s->n * UP > 1023 + 6 * UP) {
			s->up = top_of(s, UP);
			/* four frames late is usual: begin comfortably beyond it */
			s->pos = s->from = (int)fmin(1023, fmax(200, s->up - 4 * UP + 170));
			s->state = SW_BACK, s->wait = 6;
		}
		return 0;
	case SW_BACK:
		if(--s->wait) return 0;
		s->state = SW_DOWN, s->n = 0, s->best = -1, s->best_i = 0, s->last = s->prev = s->next = 0;
		return 0;
	case SW_DOWN:
		climb(s, v);
		s->pos = s->from - s->n * DOWN < 0 ? 0 : s->from - s->n * DOWN;
		if(s->n * DOWN > 340 + 6 * DOWN || (v < 0.6 * s->best && s->n > s->best_i + 4 && s->n > 10)) {
			double down = top_of(s, -DOWN), at = (s->up + 2 * down) / 3;
			s->pos = (int)fmin(1023, fmax(0, round(at)));
			s->state = SW_SETTLE, s->wait = 6;
		}
		return 0;
	case SW_SETTLE:
		if(--s->wait) return 0;
		s->state = SW_IDLE;
		return 1;
	}
	return 0;
}

static void
set_ctrl(int fd, unsigned id, int v)
{
	struct v4l2_control c = { .id = id, .value = v };
	if(fd >= 0 && ioctl(fd, VIDIOC_S_CTRL, &c)) {} /* a frame later is another chance */
}

static void
lens_to(int v)
{
	if(v == st.lens) return;
	set_ctrl(lens_fd, V4L2_CID_FOCUS_ABSOLUTE, v);
	st.lens = v;
}

/* sharpness of the part of the picture that matters, whatever its brightness */
static double
sharpness(const unsigned char *d, int stride, int w, int h, double *mean)
{
	int x0 = (int)(roi[0] * w) & ~1, x1 = (int)(roi[2] * w) - 4, y0 = (int)(roi[1] * h), y1 = (int)(roi[3] * h);
	double e = 0, s = 0;
	long n = 0;
	for(int y = y0; y < y1; y += 2) {
		const unsigned char *p = d + (size_t)y * stride + 1;
		for(int x = x0; x < x1; x += 2) {
			int a = p[x*4] + p[x*4+4], b = p[x*4+8] + p[x*4+12];  /* pairs: less noise */
			e += (double)(a - b) * (a - b), s += a, n++;
		}
	}
	if(!n) { *mean = 0; return 0; }
	*mean = s / n / 2;
	return e / n / ((*mean + 4) * (*mean + 4));
}

/* with the lock held, once for every small picture */
static void
focus_frame(const unsigned char *d, int stride, int w, int h)
{
	double m, v;
	if(lens_fd < 0) return;
	v = sharpness(d, stride, w, h, &m);
	seen_n++;
	if(lens_manual) { st.focusing = 0; return; }
	if(sw.state != SW_IDLE) {
		int done = sweep_step(&sw, v);
		lens_to(sw.pos);
		if(done) st.focusing = 0, ref_sharp = fmax(v, 1e-6), ref_mean = m, changed_n = still_n = 0;
		return;
	}
	still_n = fabs(m - old_mean) < 1 + m * 0.02 ? still_n + 1 : 0;
	old_mean = m;
	if(ref_sharp > 0) {
		int c = v < 0.55 * ref_sharp || v > 1.8 * ref_sharp || fabs(m - ref_mean) > 12 + 0.35 * ref_mean;
		changed_n = c ? changed_n + 1 : 0;
		if(changed_n < 6) return;
	}
	if(still_n < 3 && seen_n < 40) return;        /* until the brightness has settled */
	sweep_start(&sw);
	st.focusing = 1, seen_n = 0;
}

/* --------------------------------------------------------------- pictures */

static void
count_frame(void)
{
	double t = now_s();
	if(last_frame > 0 && t > last_frame) st.fps = st.fps ? st.fps * 0.9 + 0.1 / (t - last_frame) : 1 / (t - last_frame);
	last_frame = t;
}

/* a new picture for the screen; mirror: the rear camera delivers it so */
static void
new_look(const unsigned char *d, int stride, int w, int h, int mirror)
{
	Img s = { 0 };
	int find;
	static int nth;
	pthread_mutex_lock(&mu);
	count_frame();
	focus_frame(d, stride, w, h);
	if(look.w != w || look.h != h) { img_free(&look); look = img_new(w, h); }
	if(!look.d) { look.w = 0; pthread_mutex_unlock(&mu); return; }
	for(int y = 0; y < h; y++) memcpy(look.d + (size_t)y * w * 4, d + (size_t)y * stride, (size_t)w * 4);
	if(mirror) img_mirror(&look);
	look_seq++;
	find = find_pages && !(nth++ & 3);
	if(!find_pages) st.page = 0;
	if(find) s = img_small(&look, 2);
	pthread_mutex_unlock(&mu);
	if(s.d) {
		double q[8];
		int ok = page_find(&s, q);
		pthread_mutex_lock(&mu);
		st.page = ok;
		if(ok) memcpy(st.q, q, sizeof q);
		pthread_mutex_unlock(&mu);
		img_free(&s);
	}
	ui_wake();
}

static void
drop_shot(void)
{
	img_free(&shot.m);
	free(shot.sum);
	memset(&shot, 0, sizeof shot);
}

/* 1 while a full picture is wanted: only then is it worth looking at */
static int
shot_wants(void)
{
	int w;
	pthread_mutex_lock(&mu);
	w = shot.left > 0;
	if(w && st.focusing && now_s() < shot.deadline) w = 0;
	if(w && shot.skip) shot.skip--, w = 0;
	pthread_mutex_unlock(&mu);
	return w;
}

/* only this thread touches shot.m while left > 0 */
static void
shot_frame(const unsigned char *d, int stride, int w, int h, int mirror)
{
	double m, v;
	size_t row = (size_t)w * 4;
	int last;
	if(!shot.m.d) shot.m = img_new(w, h);
	if(shot.mean && !shot.sum) shot.sum = calloc((size_t)w * h * 4, sizeof *shot.sum);
	if(!shot.m.d || (shot.mean && !shot.sum)) {
		pthread_mutex_lock(&mu);
		drop_shot();
		pthread_mutex_unlock(&mu);
		fail("%s", "not enough memory for a picture");
		return;
	}
	if(shot.mean) {
		for(int y = 0; y < h; y++) {
			const unsigned char *s = d + (size_t)y * stride;
			unsigned short *t = shot.sum + (size_t)y * row;
			for(size_t i = 0; i < row; i++) t[i] += s[i];
		}
	} else {
		v = sharpness(d, stride, w, h, &m);
		if(v > shot.best || shot.left == shot.n) {
			shot.best = v;
			for(int y = 0; y < h; y++) memcpy(shot.m.d + (size_t)y * row, d + (size_t)y * stride, row);
		}
	}
	pthread_mutex_lock(&mu);
	last = !--shot.left;
	pthread_mutex_unlock(&mu);
	if(!last) return;
	if(shot.mean) for(size_t i = 0; i < row * h; i++) shot.m.d[i] = (shot.sum[i] + shot.n / 2) / shot.n;
	if(mirror) img_mirror(&shot.m);
	pthread_mutex_lock(&mu);
	if(have_taken) img_free(&taken);
	taken = shot.m, have_taken = 1;
	shot.m.d = NULL;
	drop_shot();
	pthread_mutex_unlock(&mu);
	ui_wake();
}

/* ------------------------------------------------------ the colour cameras */

static GstElement *pipe_;
static int pipe_which;

static GstFlowReturn
on_small(GstAppSink *sink, gpointer data)
{
	GstSample *s = gst_app_sink_pull_sample(sink);
	GstVideoInfo vi;
	GstVideoFrame f;
	if(!s) return GST_FLOW_EOS;
	if(gst_video_info_from_caps(&vi, gst_sample_get_caps(s)) && gst_video_frame_map(&f, &vi, gst_sample_get_buffer(s), GST_MAP_READ)) {
		new_look(GST_VIDEO_FRAME_PLANE_DATA(&f, 0), GST_VIDEO_FRAME_PLANE_STRIDE(&f, 0), vi.width, vi.height, pipe_which == CAM_REAR);
		gst_video_frame_unmap(&f);
	}
	gst_sample_unref(s);
	return GST_FLOW_OK;
}

static GstFlowReturn
on_full(GstAppSink *sink, gpointer data)
{
	GstSample *s = gst_app_sink_pull_sample(sink);
	GstVideoInfo vi;
	GstVideoFrame f;
	if(!s) return GST_FLOW_EOS;
	if(shot_wants() && gst_video_info_from_caps(&vi, gst_sample_get_caps(s)) && gst_video_frame_map(&f, &vi, gst_sample_get_buffer(s), GST_MAP_READ)) {
		shot_frame(GST_VIDEO_FRAME_PLANE_DATA(&f, 0), GST_VIDEO_FRAME_PLANE_STRIDE(&f, 0), vi.width, vi.height, pipe_which == CAM_REAR);
		gst_video_frame_unmap(&f);
	}
	gst_sample_unref(s);
	return GST_FLOW_OK;
}

/* the /dev node whose name in sysfs begins with s */
static int
node(const char *s, char *out, size_t n)
{
	glob_t g;
	int ok = 0;
	if(glob("/sys/class/video4linux/*/name", 0, NULL, &g)) return 0;
	for(size_t i = 0; i < g.gl_pathc && !ok; i++) {
		char b[128] = "";
		FILE *f = fopen(g.gl_pathv[i], "r");
		if(!f) continue;
		if(fgets(b, sizeof b, f) && !strncmp(b, s, strlen(s))) {
			char *p = g.gl_pathv[i] + strlen("/sys/class/video4linux/");
			snprintf(out, n, "/dev/%.*s", (int)strcspn(p, "/"), p);
			ok = 1;
		}
		fclose(f);
	}
	globfree(&g);
	return ok;
}

static int
start_colour(int which)
{
	char d[1200], dev[300];
	GError *e = NULL;
	GstElement *src, *a, *b;
	GstAppSinkCallbacks cb = { .new_sample = on_small }, cf = { .new_sample = on_full };
	snprintf(d, sizeof d,
	         "libcamerasrc name=src ! video/x-raw,format=RGBx,width=%d,height=%d ! tee name=t "
	         "t. ! queue max-size-buffers=1 leaky=downstream ! appsink name=full max-buffers=1 drop=true sync=false "
	         "t. ! queue max-size-buffers=1 leaky=downstream ! glupload ! glcolorconvert ! video/x-raw(memory:GLMemory),format=RGBA ! "
	         "glcolorscale ! video/x-raw(memory:GLMemory),format=RGBA,width=%d,height=%d ! glcolorconvert ! "
	         "video/x-raw(memory:GLMemory),format=BGRx ! gldownload ! appsink name=small max-buffers=1 drop=true sync=false",
	         size[which].w, size[which].h, size[which].pw, size[which].ph);
	pipe_ = gst_parse_launch(d, &e);
	if(e) { fail("GStreamer: %s", e->message); g_error_free(e); }
	if(!pipe_) return 0;
	pipe_which = which;
	src = gst_bin_get_by_name(GST_BIN(pipe_), "src"), a = gst_bin_get_by_name(GST_BIN(pipe_), "small"), b = gst_bin_get_by_name(GST_BIN(pipe_), "full");
	if(!src || !a || !b) return 0;
	g_object_set(src, "camera-name", name[which], NULL);
	gst_app_sink_set_callbacks(GST_APP_SINK(a), &cb, NULL, NULL);
	gst_app_sink_set_callbacks(GST_APP_SINK(b), &cf, NULL, NULL);
	gst_object_unref(src), gst_object_unref(a), gst_object_unref(b);
	/* the lens holds its place only as long as somebody has it open */
	if(which == CAM_REAR && node("dw9714", dev, sizeof dev)) lens_fd = open(dev, O_RDWR | O_CLOEXEC);
	return gst_element_set_state(pipe_, GST_STATE_PLAYING) != GST_STATE_CHANGE_FAILURE;
}

static void
stop_colour(void)
{
	if(pipe_) {
		gst_element_set_state(pipe_, GST_STATE_NULL);
		gst_object_unref(pipe_);
		pipe_ = NULL;
	}
	if(lens_fd >= 0) close(lens_fd);
	lens_fd = -1;
}

/* the full pictures are RGBx, the small ones BGRx: one order for all */
static void
swap_rb(Img *m)
{
	for(size_t i = 0, n = (size_t)m->w * m->h * 4; i < n; i += 4) { unsigned char t = m->d[i]; m->d[i] = m->d[i+2], m->d[i+2] = t; }
}

/* -------------------------------------------------------------- infrared */

enum { IW = 640, IH = 480, NB = 4 };
static pthread_t ir_t;
static int ir_on, ir_stop, ir_light;
#define STROBE "/sys/module/ov7251/parameters/surface_ir_strobe"

/* libcamera takes the link of this camera away when it uses another one */
static int
ir_link(void)
{
	char dev[300];
	struct v4l2_subdev_format f = { .which = V4L2_SUBDEV_FORMAT_ACTIVE };
	int fd, ok = 0;
	glob_t g;
	if(!node("Intel IPU6 CSI2 0", dev, sizeof dev) || (fd = open(dev, O_RDWR | O_CLOEXEC)) < 0) return 0;
	for(f.pad = 0; f.pad < 2; f.pad++) {
		f.format.width = IW, f.format.height = IH, f.format.code = MEDIA_BUS_FMT_Y10_1X10, f.format.field = V4L2_FIELD_NONE;
		if(ioctl(fd, VIDIOC_SUBDEV_S_FMT, &f)) { close(fd); return 0; }
	}
	close(fd);
	if(glob("/dev/media*", 0, NULL, &g)) return 0;
	for(size_t i = 0; i < g.gl_pathc && !ok; i++) {
		struct media_entity_desc e = { .id = MEDIA_ENT_ID_FLAG_NEXT };
		unsigned csi = 0, cap = 0;
		if((fd = open(g.gl_pathv[i], O_RDWR | O_CLOEXEC)) < 0) continue;
		while(!ioctl(fd, MEDIA_IOC_ENUM_ENTITIES, &e)) {
			if(!strcmp(e.name, "Intel IPU6 CSI2 0")) csi = e.id;
			if(!strcmp(e.name, "Intel IPU6 ISYS Capture 0")) cap = e.id;
			e.id |= MEDIA_ENT_ID_FLAG_NEXT;
		}
		if(csi && cap) {
			struct media_link_desc l = { .source = { .entity = csi, .index = 1, .flags = MEDIA_PAD_FL_SOURCE },
			                             .sink = { .entity = cap, .index = 0, .flags = MEDIA_PAD_FL_SINK }, .flags = MEDIA_LNK_FL_ENABLED };
			ok = !ioctl(fd, MEDIA_IOC_SETUP_LINK, &l);
		}
		close(fd);
	}
	globfree(&g);
	return ok;
}

/* The driver looks at the setting once, when the camera starts, and puts the
 * LED out when it stops, whatever happens to us. The setting goes back by
 * itself after four seconds. */
static int
strobe(void)
{
	int fd = open(STROBE, O_WRONLY | O_CLOEXEC), ok;
	if(fd >= 0) {
		ok = write(fd, "1", 1) == 1;
		close(fd);
		return ok;
	}
	return !system("exec doas -n sh -c 'echo 1 > " STROBE " && { (sleep 4; echo 0 > " STROBE ") </dev/null >/dev/null 2>&1 & }' 2>/dev/null");
}

static void
strobe_off(void)
{
	int fd = open(STROBE, O_WRONLY | O_CLOEXEC);
	if(fd >= 0) { if(write(fd, "0", 1) < 0) {} close(fd); }
}

static int
range(int fd, unsigned id, int *lo, int *hi)
{
	struct v4l2_queryctrl q = { .id = id };
	if(ioctl(fd, VIDIOC_QUERYCTRL, &q)) return 0;
	*lo = q.minimum, *hi = q.maximum;
	return 1;
}

static void *
ir_run(void *arg)
{
	enum v4l2_buf_type T = V4L2_BUF_TYPE_VIDEO_CAPTURE;
	struct v4l2_format f = { .type = T };
	struct v4l2_requestbuffers r = { .count = NB, .type = T, .memory = V4L2_MEMORY_MMAP };
	unsigned char lut[1024], *out = malloc(IW * IH * 4);
	void *map[NB] = { 0 };
	size_t len[NB] = { 0 };
	int vi = -1, sd = -1, elo, ehi, glo, ghi, idle = 0, stride, light = ir_light, streaming = 0;
	double total = 500.0 * 64, par[2] = { 0, 0 }, lo = 16, hi = 200, until = now_s() + 120;
	const char *why = NULL;
	long n = 0;
	char a[300], b[300];

	if(!out) { why = "no memory"; goto end; }
	if(!node("Intel IPU6 ISYS Capture 0", a, sizeof a) || !node("ov7251 ", b, sizeof b)) { why = "it is not there"; goto end; }
	if(!ir_link()) { why = "its link cannot be set"; goto end; }
	if((vi = open(a, O_RDWR | O_NONBLOCK | O_CLOEXEC)) < 0 || (sd = open(b, O_RDWR | O_CLOEXEC)) < 0) { why = strerror(errno); goto end; }
	f.fmt.pix.width = IW, f.fmt.pix.height = IH, f.fmt.pix.pixelformat = V4L2_PIX_FMT_Y10, f.fmt.pix.field = V4L2_FIELD_NONE;
	if(ioctl(vi, VIDIOC_S_FMT, &f) || f.fmt.pix.width != IW || f.fmt.pix.height != IH || f.fmt.pix.pixelformat != V4L2_PIX_FMT_Y10
	   || !range(sd, V4L2_CID_EXPOSURE, &elo, &ehi) || !range(sd, V4L2_CID_GAIN, &glo, &ghi)) { why = "it does not know the format"; goto end; }
	stride = f.fmt.pix.bytesperline;
	if(light && ehi > 344) ehi = 344;          /* the pulse is no longer than this */
	if(glo < 16) glo = 16;
	if(ioctl(vi, VIDIOC_REQBUFS, &r)) { why = strerror(errno); goto end; }
	for(unsigned i = 0; i < r.count && i < NB; i++) {
		struct v4l2_buffer q = { .type = T, .memory = V4L2_MEMORY_MMAP, .index = i };
		if(ioctl(vi, VIDIOC_QUERYBUF, &q)) { why = strerror(errno); goto end; }
		map[i] = mmap(0, len[i] = q.length, PROT_READ, MAP_SHARED, vi, q.m.offset);
		if(map[i] == MAP_FAILED || ioctl(vi, VIDIOC_QBUF, &q)) { if(map[i] == MAP_FAILED) map[i] = NULL; why = strerror(errno); goto end; }
	}
	if(light && !strobe()) {
		light = 0;
		fail("%s", "the light needs root: no write access to " STROBE);
	}
	if(ioctl(vi, VIDIOC_STREAMON, &T)) { why = strerror(errno); goto end; }
	streaming = 1;
	pthread_mutex_lock(&mu);
	st.light = light;
	pthread_mutex_unlock(&mu);
	while(!__atomic_load_n(&ir_stop, __ATOMIC_ACQUIRE)) {
		struct pollfd p = { vi, POLLIN, 0 };
		struct v4l2_buffer q = { .type = T, .memory = V4L2_MEMORY_MMAP };
		unsigned hist[1024] = { 0 };
		unsigned long sum = 0, cnt = 0, acc = 0;
		int p1 = 0, p98 = 0, k;
		if(light && now_s() > until) {     /* nobody needs it for longer than two minutes */
			pthread_mutex_lock(&mu);
			ir_light = 0, restart = 1;
			pthread_cond_signal(&cv);
			pthread_mutex_unlock(&mu);
			break;
		}
		if(poll(&p, 1, 300) <= 0) { if(++idle > 10) { why = "no pictures come"; break; } continue; }
		if(ioctl(vi, VIDIOC_DQBUF, &q)) { if(errno == EAGAIN || errno == EINTR) continue; why = strerror(errno); break; }
		idle = 0;
		if(q.flags & V4L2_BUF_FLAG_ERROR) goto requeue;
		for(int y = 0; y < IH; y += 4) {
			const unsigned short *s = (void *)((char *)map[q.index] + y * stride);
			for(int x = 0; x < IW; x += 4) { unsigned v = s[x] & 1023; hist[v]++, sum += v, cnt++; }
		}
		k = q.sequence & 1;
		{ double m = (double)sum / cnt; par[k] = par[k] ? par[k] * 0.7 + m * 0.3 : m; }
		/* the LED lights every second picture: leave the dark ones out */
		if(par[!k] > 0 && par[!k] - 16 > 1.25 * (par[k] - 16) + 2) goto requeue;
		for(int v = 0; v < 1024; v++) { acc += hist[v]; if(acc * 100 < cnt) p1 = v; if(acc * 100 < cnt * 98) p98 = v; }
		if(n++ % 3 == 0) {
			double w = 600.0 / (p98 > 24 ? p98 - 16 : 8), e, g;
			if(w > 1.15 || w < 0.85) {
				total *= w > 2 ? 2 : w < 0.4 ? 0.4 : 1 + (w - 1) * 0.6;
				total = fmin((double)ehi * ghi, fmax((double)elo * glo, total));
				e = fmin(ehi, fmax(elo, total / glo)), g = fmin(ghi, fmax(glo, total / e));
				set_ctrl(sd, V4L2_CID_EXPOSURE, (int)e), set_ctrl(sd, V4L2_CID_GAIN, (int)g);
			}
		}
		lo = lo * 0.85 + p1 * 0.15, hi = hi * 0.85 + (p98 > p1 + 60 ? p98 : p1 + 60) * 0.15;
		for(int v = 0; v < 1024; v++) { double t = (v - lo) / (hi - lo) * 235; lut[v] = t < 0 ? 0 : t > 255 ? 255 : (unsigned char)t; }
		for(int y = 0; y < IH; y++) {
			const unsigned short *s = (void *)((char *)map[q.index] + y * stride);
			unsigned char *o = out + y * IW * 4;
			for(int x = 0; x < IW; x++, o += 4) o[0] = o[1] = o[2] = lut[s[x] & 1023], o[3] = 255;
		}
		new_look(out, IW * 4, IW, IH, 0);
		if(shot_wants()) shot_frame(out, IW * 4, IW, IH, 0);
requeue:
		if(ioctl(vi, VIDIOC_QBUF, &q)) { why = strerror(errno); break; }
	}
end:
	if(streaming) ioctl(vi, VIDIOC_STREAMOFF, &T);
	if(light) strobe_off();
	for(int i = 0; i < NB; i++) if(map[i]) munmap(map[i], len[i]);
	if(vi >= 0) close(vi);
	if(sd >= 0) close(sd);
	free(out);
	pthread_mutex_lock(&mu);
	st.light = 0;
	pthread_mutex_unlock(&mu);
	if(why) fail("the infrared camera: %s", why);
	return arg;
}

/* ------------------------------------------------------------ who is on */

static void
stop_any(void)
{
	if(ir_on) {
		__atomic_store_n(&ir_stop, 1, __ATOMIC_RELEASE);
		pthread_join(ir_t, NULL);
		ir_on = 0;
	}
	stop_colour();
}

static void *
boss_run(void *arg)
{
	int have = CAM_OFF;
	pthread_mutex_lock(&mu);
	while(!quitting || have != CAM_OFF) {
		int w = quitting ? CAM_OFF : want, ok = 1;
		if(w == have && !restart) {
			struct timespec ts;
			clock_gettime(CLOCK_REALTIME, &ts);
			ts.tv_nsec += 200000000;
			if(ts.tv_nsec >= 1000000000) ts.tv_nsec -= 1000000000, ts.tv_sec++;
			pthread_cond_timedwait(&cv, &mu, &ts);
			if(pipe_) {
				GstBus *bus = gst_element_get_bus(pipe_);
				GstMessage *m = gst_bus_pop_filtered(bus, GST_MESSAGE_ERROR);
				gst_object_unref(bus);
				if(m) {
					GError *e = NULL;
					gst_message_parse_error(m, &e, NULL);
					snprintf(st.error, sizeof st.error, "the %s camera: %s", cam_names[have], e ? e->message : "?");
					g_clear_error(&e);
					gst_message_unref(m);
					ui_wake();
				}
			}
			if(have < CAM_IR && last_frame > 0 && now_s() - last_frame > 6 && !*st.error)
				snprintf(st.error, sizeof st.error, "the %s camera sends no pictures; does another program use it?", cam_names[have]), ui_wake();
			continue;
		}
		restart = 0;
		st.starting = 1, st.which = CAM_OFF, st.page = 0;
		pthread_mutex_unlock(&mu);
		stop_any();
		pthread_mutex_lock(&mu);
		drop_shot();
		have = CAM_OFF;
		st.error[0] = 0, st.fps = 0, st.focusing = 0, st.lens = -1, last_frame = now_s();
		sw.state = SW_IDLE, lens_manual = 0, ref_sharp = 0, seen_n = still_n = changed_n = 0;
		roi[0] = roi[1] = 0.25, roi[2] = roi[3] = 0.75;
		pthread_mutex_unlock(&mu);
		if(w == CAM_IR) {
			ir_stop = 0;
			ir_on = ok = !pthread_create(&ir_t, NULL, ir_run, NULL);
		} else if(w != CAM_OFF) ok = start_colour(w);
		pthread_mutex_lock(&mu);
		have = w;
		st.which = w, st.starting = 0;
		if(!ok && !*st.error) snprintf(st.error, sizeof st.error, "the %s camera does not start; does another program use it?", cam_names[w]);
		ui_wake();
	}
	pthread_mutex_unlock(&mu);
	return arg;
}

void
cam_init(const char *rear, const char *front)
{
	setenv("LIBCAMERA_SOFTISP_MODE", "gpu", 0);
	setenv("LIBCAMERA_LOG_LEVELS", "*:FATAL", 0);
	if(rear) name[CAM_REAR] = rear;
	if(front) name[CAM_FRONT] = front;
	gst_init(NULL, NULL);
	pthread_create(&boss, NULL, boss_run, NULL);
}

void
cam_use(int which)
{
	pthread_mutex_lock(&mu);
	want = which;
	ir_light = 0;
	pthread_cond_signal(&cv);
	pthread_mutex_unlock(&mu);
}

void
cam_light(int on)
{
	pthread_mutex_lock(&mu);
	if(want == CAM_IR) ir_light = on, restart = 1;
	pthread_cond_signal(&cv);
	pthread_mutex_unlock(&mu);
}

void
cam_find_pages(int on)
{
	pthread_mutex_lock(&mu);
	find_pages = on;
	pthread_mutex_unlock(&mu);
}

void
cam_state(CamState *s)
{
	pthread_mutex_lock(&mu);
	*s = st;
	pthread_mutex_unlock(&mu);
}

int
cam_look(Img *o, unsigned *seq)
{
	int new;
	pthread_mutex_lock(&mu);
	new = look.d && look_seq != *seq;
	if(new) {
		if(o->w != look.w || o->h != look.h) { img_free(o); *o = img_new(look.w, look.h); }
		if(o->d) memcpy(o->d, look.d, (size_t)look.w * look.h * 4);
		*seq = look_seq;
	}
	pthread_mutex_unlock(&mu);
	return new && o->d;
}

void
cam_focus(double x, double y)
{
	pthread_mutex_lock(&mu);
	if(st.which == CAM_REAR) x = 1 - x;           /* it is measured on the mirrored picture */
	roi[0] = fmax(0, x - 0.12), roi[1] = fmax(0, y - 0.12), roi[2] = fmin(1, x + 0.12), roi[3] = fmin(1, y + 0.12);
	lens_manual = 0;
	if(lens_fd >= 0) sweep_start(&sw), st.focusing = 1;
	pthread_mutex_unlock(&mu);
}

void
cam_lens(int pos)
{
	pthread_mutex_lock(&mu);
	lens_manual = pos >= 0;
	sw.state = SW_IDLE, st.focusing = 0;
	if(pos >= 0 && lens_fd >= 0) lens_to(pos > 1023 ? 1023 : pos);
	else ref_sharp = 0, seen_n = 0;
	pthread_mutex_unlock(&mu);
}

void
cam_shoot(int n, int mean)
{
	pthread_mutex_lock(&mu);
	if(!shot.left && !have_taken && st.which != CAM_OFF) {
		drop_shot();
		shot.n = n < 1 ? 1 : n > 64 ? 64 : n, shot.mean = mean;
		shot.skip = 2, shot.deadline = now_s() + 5; /* what is on its way was seen before the press */
		shot.left = shot.n;
	}
	pthread_mutex_unlock(&mu);
}

int
cam_shot(Img *m)
{
	int have, colour;
	pthread_mutex_lock(&mu);
	have = have_taken;
	if(have) *m = taken, have_taken = 0, taken.d = NULL;
	colour = st.which != CAM_IR;
	pthread_mutex_unlock(&mu);
	if(have && colour) swap_rb(m);
	return have;
}

void
cam_quit(void)
{
	pthread_mutex_lock(&mu);
	quitting = 1;
	pthread_cond_signal(&cv);
	pthread_mutex_unlock(&mu);
	pthread_join(boss, NULL);
}
