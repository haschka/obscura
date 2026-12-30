/*
 * obscura - photographs and scans with a tablet, on X11
 *
 * A large button under the thumb. In document mode the sheet is found, laid
 * flat and made white, and the pages of a document grow into a PDF.
 *
 * MIT License, see LICENSE.
 */
#define _GNU_SOURCE
#include "camera.h"
#include "ui.h"

#include <errno.h>
#include <getopt.h>
#include <limits.h>
#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#ifndef VERSION
#define VERSION "0.1"
#endif
#ifndef TUNINGDIR
#define TUNINGDIR "/usr/local/share/obscura/tuning"
#endif

static char *root;                       /* where the pictures go */
static int cam = CAM_REAR, doc = 1, look = LOOK_COLOUR, turn, night, left_hand, in_memory;
enum { LIVE, WAITING, REVIEW, VIEW };
static int mode = LIVE;
static double wait_from, flash_at = -1;

static Img live;                         /* what the camera sees            */
static unsigned live_seq;
static CamState cs;
static Img shot, shot_small;             /* the picture that is looked over */
static double corner[8];
static int drag = -1, corners_found;
static double lens_drag = -1;

static double vx, vy, vk;                /* the picture in the window       */
static double sx, sy, sr;                /* the shutter: centre and radius  */

/* ------------------------------------------------- what is being written */

/* one thread writes, in order; a page is safe on the disk, and in the PDF,
 * before the next one is begun */
typedef struct Job { struct Job *next; Img m; int doc, look, turn, cam, fresh; double q[8]; } Job;
static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t cv = PTHREAD_COND_INITIALIZER;
static pthread_t writer;
static Job *jobs;
static int njobs, stopping, writer_on;
static struct { char msg[PATH_MAX + 64]; int bad, news; } said;
static Img last;                         /* the last result, small          */
static char last_path[PATH_MAX];
static char docname[PATH_MAX];           /* its directory, "" before a page */
static char *pages[1000];
static int npages, next_page = 1;

static void
say(int bad, const char *fmt, const char *a)
{
	pthread_mutex_lock(&mu);
	snprintf(said.msg, sizeof said.msg, fmt, a);
	said.bad = bad, said.news = 1;
	pthread_mutex_unlock(&mu);
	ui_wake();
}

static int
mkdirs(const char *path)
{
	char p[PATH_MAX];
	snprintf(p, sizeof p, "%s", path);
	for(char *q = p + 1; *q; q++)
		if(*q == '/') { *q = 0; if(mkdir(p, 0777) && errno != EEXIST) return 0; *q = '/'; }
	return !mkdir(p, 0777) || errno == EEXIST;
}

/* a name with the time in it that is not taken */
static void
free_name(char *out, size_t n, const char *kind, const char *ext)
{
	char t[32];
	time_t now = time(NULL);
	strftime(t, sizeof t, "%Y%m%d-%H%M%S", localtime(&now));
	snprintf(out, n, "%s/%s-%s%s", root, kind, t, ext);
	for(int i = 2; !access(out, F_OK) && i < 1000; i++) snprintf(out, n, "%s/%s-%s-%d%s", root, kind, t, i, ext);
}

static const char *
base(const char *p)
{
	const char *s = strrchr(p, '/');
	return s ? s + 1 : p;
}

static int
write_pdf(void)
{
	char p[PATH_MAX + 8];
	snprintf(p, sizeof p, "%s.pdf", docname);
	return pdf_write(p, pages, npages);
}

static void
set_last(const Img *m, const char *path)
{
	int by = (int)fmax(1, ceil(fmax(m->w / 1400.0, m->h / 1100.0)));
	Img s = img_small(m, by);
	pthread_mutex_lock(&mu);
	img_free(&last);
	last = s;
	snprintf(last_path, sizeof last_path, "%s", path);
	pthread_mutex_unlock(&mu);
}

static void
do_job(Job *j)
{
	static const char *const model[] = { "rear camera", "front camera", "infrared camera" };
	char path[PATH_MAX], b[PATH_MAX];
	int ok;
	if(!mkdirs(root)) { say(1, "cannot make the directory: %s", strerror(errno)); return; }
	if(j->doc) {
		Img f = page_flat(&j->m, j->q), t;
		img_free(&j->m);
		if(!f.d) { say(1, "%s", "not enough memory for the page"); return; }
		page_look(&f, j->look);
		t = f;
		if(j->turn) { t = img_turn(&f, j->turn); img_free(&f); }
		if(!t.d) { say(1, "%s", "not enough memory for the page"); return; }
		if(j->fresh || !*docname) {
			free_name(docname, sizeof docname, "scan", "");
			for(int i = 0; i < npages; i++) free(pages[i]);
			pthread_mutex_lock(&mu);
			npages = 0;
			pthread_mutex_unlock(&mu);
			next_page = 1;
		}
		if(npages == 1000) { say(1, "%s", "a document has at most 1000 pages"); img_free(&t); return; }
		if(!mkdirs(docname)) { say(1, "cannot make the directory: %s", strerror(errno)); img_free(&t); return; }
		snprintf(path, sizeof path, "%.*s/page-%02d.jpg", PATH_MAX - 32, docname, next_page);
		ok = jpeg_write(path, &t, 85, j->look == LOOK_GREY, (t.w > t.h ? t.w : t.h) / (297 / 25.4), model[j->cam]);
		if(ok) {
			char *p = strdup(path);
			set_last(&t, path);
			next_page++;
			pthread_mutex_lock(&mu);
			if(p) pages[npages++] = p;
			pthread_mutex_unlock(&mu);
			if(!write_pdf()) say(1, "the page is written, but not the PDF %s", docname);
			else snprintf(b, sizeof b, "page %d of %.*s.pdf", npages, PATH_MAX - 64, docname), say(0, "%s", b);
		} else say(1, "the page is NOT saved: %s", strerror(errno));
		img_free(&t);
		return;
	}
	free_name(path, sizeof path, "photo", ".jpg");
	ok = jpeg_write(path, &j->m, 95, j->cam == CAM_IR, 0, model[j->cam]);
	if(ok) set_last(&j->m, path), say(0, "%s", path);
	else say(1, "the photograph is NOT saved: %s", strerror(errno));
	img_free(&j->m);
}

static void *
write_run(void *arg)
{
	pthread_mutex_lock(&mu);
	for(;;) {
		Job *j = jobs;
		if(!j) {
			if(stopping) break;
			pthread_cond_wait(&cv, &mu);
			continue;
		}
		pthread_mutex_unlock(&mu);
		do_job(j);
		pthread_mutex_lock(&mu);
		jobs = j->next, njobs--;
		free(j);
		ui_wake();
	}
	pthread_mutex_unlock(&mu);
	return arg;
}

static int fresh_doc;

static void
hand_over(Img m, int as_page)
{
	Job *j = calloc(1, sizeof *j), **e;
	if(!j) { img_free(&m); ui_msg(&c_err, "no memory"); return; }
	j->m = m, j->doc = as_page, j->look = look, j->turn = turn, j->cam = cam;
	if(as_page) j->fresh = fresh_doc, fresh_doc = 0;
	memcpy(j->q, corner, sizeof corner);
	pthread_mutex_lock(&mu);
	for(e = &jobs; *e; e = &(*e)->next) {}
	*e = j, njobs++;
	pthread_cond_signal(&cv);
	pthread_mutex_unlock(&mu);
	if(!writer_on) {                         /* in a test there is no thread */
		jobs = NULL, njobs = 0;
		do_job(j);
		free(j);
	}
}

/* --------------------------------------------------------------- commands */

static void
to_live(void)
{
	img_free(&shot), img_free(&shot_small);
	mode = LIVE, drag = -1;
	ui_redraw();
}

static void
to_review(Img m)
{
	int by = (int)fmax(1, round(m.w / 1000.0));
	shot = m;
	shot_small = img_small(&m, by);
	corners_found = shot_small.d && page_find(&shot_small, corner);
	if(!corners_found) {
		static const double all[8] = { 0, 0, 1, 0, 1, 1, 0, 1 };
		memcpy(corner, all, sizeof corner);
	}
	mode = REVIEW;
	ui_redraw();
}

/* one button for the thumb: it takes the picture, and then keeps the page */
static void
cmd_shoot(int arg)
{
	int busy;
	(void)arg;
	if(mode == VIEW) { mode = LIVE; return; }
	if(mode == REVIEW) {
		Img m = shot;
		shot.d = NULL;
		hand_over(m, 1);
		to_live();
		ui_msg(&c_dim, "working on the page");
		return;
	}
	if(mode == WAITING) return;
	pthread_mutex_lock(&mu);
	busy = njobs;
	pthread_mutex_unlock(&mu);
	if(busy > 2) { ui_msg(&c_warn, "still writing, a moment"); return; }
	if(cs.which == CAM_OFF || !live.d) { ui_msg(&c_warn, "the camera is not ready"); return; }
	cam_shoot(night ? 12 : 5, night);
	mode = WAITING, wait_from = now_s();
}

static void
cmd_again(int arg)
{
	(void)arg;
	if(mode == REVIEW || mode == VIEW) to_live();
}

static void
cmd_camera(int which)
{
	if(which < 0) which = (cam + 1) % CAM_N;
	if(mode != LIVE) to_live();
	cam = which;
	img_free(&live);
	cam_use(cam);
	cam_find_pages(doc && cam == CAM_REAR);
}

static void
cmd_document(int arg)
{
	(void)arg;
	doc = !doc;
	cam_find_pages(doc && cam == CAM_REAR);
	ui_msg(&c_dim, doc ? "document: the sheet is found and laid flat" : "photograph: the picture as it is");
}

static void
cmd_look(int l)
{
	look = l < 0 ? (look + 1) % LOOK_N : l;
	ui_msg(&c_dim, "pages in %s%s", look == LOOK_PHOTO ? "their own light" : look_names[look], look == LOOK_PHOTO ? "" : " on white paper");
}

static void cmd_turn(int by) { turn = (turn + by) & 3; }
static void cmd_night(int arg) { (void)arg; night = !night; ui_msg(&c_dim, night ? "night: the mean of 12 pictures, hold still for a second" : "the sharpest of 5 pictures"); }
static void cmd_side(int arg) { (void)arg; left_hand = !left_hand; }

/* another place for the pictures, from now on */
static void
accept_dir(const char *t)
{
	char *new;
	int busy;
	if(!*t) return;
	pthread_mutex_lock(&mu);
	busy = njobs;
	pthread_mutex_unlock(&mu);
	if(busy) { ui_msg(&c_warn, "still writing, a moment"); return; }
	new = ui_path(t);
	if(!ui_mkdirs(new)) { ui_msg(&c_err, "%s: %s", new, strerror(errno)); free(new); return; }
	/* the writer rests, the name is ours; a document stays where it was begun */
	free(root);
	root = new, fresh_doc = 1;
	in_memory = ui_on_tmpfs(root);
	if(!ui_dir_keep(root)) ui_msg(&c_warn, "pictures go to %s now, but this cannot be remembered: %s", root, strerror(errno));
	else ui_msg(in_memory ? &c_warn : &c_ok, "pictures go to %s from now on%s", root, in_memory ? "; it is in memory and is lost at the next boot" : "");
}

static void
cmd_dir(int arg)
{
	char p[PATH_MAX];
	(void)arg;
	snprintf(p, sizeof p, "%s/", strcmp(root, "/") ? root : "");
	ui_ask("pictures to", p, ui_dirs, accept_dir);
}

static void
cmd_new_doc(int arg)
{
	(void)arg;
	fresh_doc = 1;
	ui_msg(&c_ok, "the next page begins a new document");
}

static void
cmd_light(int arg)
{
	(void)arg;
	if(cam != CAM_IR) { ui_msg(&c_dim, "the light belongs to the infrared camera"); return; }
	cam_light(!cs.light);
	if(!cs.light) ui_msg(&c_warn, "infrared light for two minutes at most: keep 40 cm away, do not stare into it");
}

/* what is deleted keeps its data under another name, but leaves the PDF */
static void
cmd_delete(int arg)
{
	char to[PATH_MAX + 16], what[PATH_MAX];
	int busy, was_page = 0;
	(void)arg;
	pthread_mutex_lock(&mu);
	busy = njobs;
	snprintf(what, sizeof what, "%s", last_path);
	pthread_mutex_unlock(&mu);
	if(busy) { ui_msg(&c_warn, "still writing, a moment"); return; }
	if(!*what) { ui_msg(&c_dim, "nothing was taken yet"); return; }
	snprintf(to, sizeof to, "%s.deleted", what);
	if(rename(what, to)) { ui_msg(&c_err, "cannot delete it: %s", strerror(errno)); return; }
	/* the writer rests: npages and pages are ours */
	if(npages && !strcmp(pages[npages-1], what)) free(pages[--npages]), was_page = 1;
	last_path[0] = 0;
	img_free(&last);
	if(was_page && npages) {
		if(!write_pdf()) { ui_msg(&c_err, "cannot write %s.pdf", docname); return; }
	} else if(was_page) {
		char p[PATH_MAX + 8];
		snprintf(p, sizeof p, "%s.pdf", docname);
		unlink(p);
	}
	if(mode == VIEW) mode = LIVE;
	ui_msg(&c_warn, "deleted; it is still there as %s", base(to));
}

static void
cmd_view(int arg)
{
	(void)arg;
	if(mode == VIEW) mode = LIVE;
	else if(mode == LIVE && last.d) mode = VIEW;
	else if(mode == LIVE) ui_msg(&c_dim, "nothing was taken yet");
}

static void
cmd_focus(int by)
{
	if(!by) { cam_lens(-1); ui_msg(&c_dim, "the focus is found by itself"); return; }
	if(cs.lens < 0) { ui_msg(&c_dim, "this camera has no focus"); return; }
	cam_lens((int)fmax(0, fmin(1023, cs.lens + by)));
}

static void
cmd_whole(int arg)
{
	static const double all[8] = { 0, 0, 1, 0, 1, 1, 0, 1 };
	(void)arg;
	if(mode == REVIEW) memcpy(corner, all, sizeof corner);
}

static void
cmd_quit(int arg)
{
	(void)arg;
	if(mode == REVIEW || mode == VIEW) to_live();
	else ui_msg(&c_dim, "quit");
}

static const Cmd cmds[] = {
	{ "shoot", cmd_shoot, 0, "take the picture; after a scan: keep the page" },
	{ "again", cmd_again, 0, "drop this scan and look through the camera again" },
	{ "camera-rear", cmd_camera, CAM_REAR, "the camera on the back, 8 megapixels" },
	{ "camera-front", cmd_camera, CAM_FRONT, "the camera above the screen, 5 megapixels" },
	{ "camera-infrared", cmd_camera, CAM_IR, "the infrared camera, it sees in the dark" },
	{ "next-camera", cmd_camera, -1, "one after the other" },
	{ "toggle-document", cmd_document, 0, "scan sheets, or take photographs" },
	{ "next-look", cmd_look, -1, "pages in colour, in grey, or as photographed" },
	{ "turn-right", cmd_turn, 1, "turn this page and those that follow" },
	{ "turn-left", cmd_turn, 3, "turn them the other way" },
	{ "whole-picture", cmd_whole, 0, "the corners of the picture instead of those of the sheet" },
	{ "new-document", cmd_new_doc, 0, "the next page begins another PDF" },
	{ "change-directory", cmd_dir, 0, "where pictures go; it is remembered" },
	{ "delete-last", cmd_delete, 0, "take back the last page or photograph" },
	{ "view-last", cmd_view, 0, "look at the last page or photograph" },
	{ "toggle-night", cmd_night, 0, "the mean of 12 pictures, against noise" },
	{ "toggle-light", cmd_light, 0, "the infrared LED, for two minutes at most" },
	{ "focus-auto", cmd_focus, 0, "let the focus be found" },
	{ "focus-nearer", cmd_focus, 16, "the lens by hand" },
	{ "focus-farther", cmd_focus, -16, "the lens by hand" },
	{ "swap-side", cmd_side, 0, "the buttons under the other thumb" },
	{ "keyboard-quit", cmd_quit, 0, "leave the scan, the last picture or a prefix" },
	{ "toggle-fullscreen", NULL, 0, "the whole screen, or a window" },
	{ "text-scale-increase", NULL, 0, "make the interface bigger" },
	{ "text-scale-decrease", NULL, 0, "make the interface smaller" },
	{ "text-scale-reset", NULL, 0, "the interface at its own size" },
	{ "describe-key", NULL, 0, "say what the next key does" },
	{ "describe-function", NULL, 0, "say what a command does" },
	{ "help", NULL, 0, "show or hide this list" },
	{ "quit", NULL, 0, "finish writing and leave" },
	{ NULL, NULL, 0, NULL }
};

static const Key keys[] = {
	{ "SPC", "shoot" }, { "RET", "shoot" }, { "a", "again" }, { "DEL", "again" },
	{ "r", "camera-rear" }, { "f", "camera-front" }, { "i", "camera-infrared" }, { "TAB", "next-camera" },
	{ "d", "toggle-document" }, { "c", "next-look" }, { "]", "turn-right" }, { "[", "turn-left" }, { "w", "whole-picture" },
	{ "n", "new-document" }, { "C-c C-n", "new-document" }, { "C-x d", "change-directory" }, { "C-/", "delete-last" }, { "C-_", "delete-last" }, { "C-z", "delete-last" },
	{ "v", "view-last" }, { "m", "toggle-night" }, { "l", "toggle-light" },
	{ "0", "focus-auto" }, { "+", "focus-nearer" }, { "=", "focus-nearer" }, { "-", "focus-farther" }, { "s", "swap-side" },
	{ "C-g", "keyboard-quit" }, { "ESC", "keyboard-quit" }, { "<f11>", "toggle-fullscreen" },
	{ "C-x C-=", "text-scale-increase" }, { "C-x C-+", "text-scale-increase" }, { "C-x C--", "text-scale-decrease" }, { "C-x C-0", "text-scale-reset" },
	{ "M-x", "execute-extended-command" }, { "<f1>", "help" }, { "C-h b", "help" }, { "C-h ?", "help" },
	{ "C-h k", "describe-key" }, { "C-h f", "describe-function" }, { "C-x C-c", "quit" },
	{ NULL, NULL }
};

static const char *const hints[] = {
	"the large button takes the picture when it is let go, the sharpest of five",
	"a tap on the picture focuses there",
	"a scan is shown with its corners: drag them if need be, and press the large button again to keep the page",
	"every page goes into the PDF at once; the file symbol begins the next document",
	NULL
};

/* ------------------------------------------------------------------ icons */

#define M(x, y) cairo_move_to(cr, x, y)
#define L(x, y) cairo_line_to(cr, x, y)
static void circle(cairo_t *cr, double x, double y, double r) { cairo_new_sub_path(cr); cairo_arc(cr, x, y, r, 0, 2 * M_PI); }
static void ic_rear(cairo_t *cr) { M(4, 8); L(8, 8); L(9.5, 5.5); L(14.5, 5.5); L(16, 8); L(20, 8); L(20, 18.5); L(4, 18.5); L(4, 8); circle(cr, 12, 13, 3.4); }
static void ic_front(cairo_t *cr) { circle(cr, 12, 9, 4.2); M(4.5, 20); cairo_curve_to(cr, 5, 13.5, 19, 13.5, 19.5, 20); }
static void ic_ir(cairo_t *cr) { M(3.5, 12); cairo_curve_to(cr, 8, 5.5, 16, 5.5, 20.5, 12); cairo_curve_to(cr, 16, 18.5, 8, 18.5, 3.5, 12); circle(cr, 12, 12, 2.8); }
static void ic_doc(cairo_t *cr) { M(6, 4); L(14, 4); L(18, 8); L(18, 20); L(6, 20); L(6, 4); M(9, 11); L(15, 11); M(9, 15); L(15, 15); }
static void ic_photo(cairo_t *cr) { cairo_rectangle(cr, 4, 5, 16, 14); M(4, 16); L(9, 11); L(13, 15); L(15.5, 12.5); L(20, 17); circle(cr, 15, 8.8, 1); }
static void ic_look(cairo_t *cr) { circle(cr, 9.5, 9.5, 5); circle(cr, 14.5, 14.5, 5); }
static void ic_night(cairo_t *cr) { M(18.5, 14.5); cairo_curve_to(cr, 10, 17, 6.5, 10, 10, 4.5); cairo_curve_to(cr, 2.5, 7.5, 3.5, 19.5, 12, 19.7); cairo_curve_to(cr, 15, 19.7, 17.5, 17.5, 18.5, 14.5); }
static void ic_light(cairo_t *cr) { circle(cr, 12, 12, 3); for(int i = 0; i < 8; i++) { double c = cos(i * M_PI / 4), s = sin(i * M_PI / 4); M(12 + 5.5 * c, 12 + 5.5 * s); L(12 + 8 * c, 12 + 8 * s); } }
static void ic_turn(cairo_t *cr) { cairo_new_sub_path(cr); cairo_arc(cr, 12, 12.5, 6.5, -M_PI * 0.35, M_PI * 1.3); M(15.2, 2.8); L(15, 6.8); L(19, 7); }
static void ic_newdoc(cairo_t *cr) { M(18, 12); L(18, 8); L(14, 4); L(5, 4); L(5, 20); L(12, 20); M(17.5, 15.5); L(17.5, 21); M(14.8, 18.2); L(20.3, 18.2); }
static void ic_undo(cairo_t *cr) { M(8.5, 5); L(4.5, 9); L(8.5, 13); M(4.5, 9); L(14, 9); cairo_curve_to(cr, 21, 9, 21, 19, 14, 19); L(9, 19); }
static void ic_again(cairo_t *cr) { M(6, 6); L(18, 18); M(18, 6); L(6, 18); }
static void ic_side(cairo_t *cr) { M(8, 5); L(4, 9); L(8, 13); M(4, 9); L(15, 9); M(16, 11); L(20, 15); L(16, 19); M(20, 15); L(9, 15); }
static void ic_whole(cairo_t *cr) { M(4, 8); L(4, 4); L(8, 4); M(16, 4); L(20, 4); L(20, 8); M(20, 16); L(20, 20); L(16, 20); M(8, 20); L(4, 20); L(4, 16); }
static void ic_folder(cairo_t *cr) { M(3.5, 18.5); L(3.5, 5.5); L(9.5, 5.5); L(11.5, 8); L(20.5, 8); L(20.5, 18.5); L(3.5, 18.5); M(3.5, 11); L(20.5, 11); }
static void ic_obscura(cairo_t *cr) { cairo_rectangle(cr, 4, 5, 16, 14); circle(cr, 12, 12, 1.2); M(4, 8); L(20, 16); M(4, 16); L(20, 8); }

/* ------------------------------------------------------------------- draw */

static void
draw_img(cairo_t *cr, const Img *m, double x, double y, double w, double h, int fast)
{
	cairo_surface_t *s;
	if(!m->d) return;
	s = cairo_image_surface_create_for_data(m->d, CAIRO_FORMAT_RGB24, m->w, m->h, m->w * 4);
	cairo_save(cr);
	cairo_rectangle(cr, x, y, w, h);
	cairo_clip(cr);
	cairo_translate(cr, x, y);
	cairo_scale(cr, w / m->w, h / m->h);
	cairo_set_source_surface(cr, s, 0, 0);
	cairo_pattern_set_filter(cairo_get_source(cr), fast ? CAIRO_FILTER_BILINEAR : CAIRO_FILTER_GOOD);
	cairo_pattern_set_extend(cairo_get_source(cr), CAIRO_EXTEND_PAD);
	cairo_paint(cr);
	cairo_restore(cr);
	cairo_surface_destroy(s);
}

static void
quad(cairo_t *cr, const double q[8], double x, double y, double w, double h)
{
	for(int i = 0; i < 4; i++) (i ? cairo_line_to : cairo_move_to)(cr, x + q[2*i] * w, y + q[2*i+1] * h);
	cairo_close_path(cr);
}

/* the button: a ring and a disc, white to take, green to keep */
static void
draw_shutter(cairo_t *cr)
{
	const Color *c = mode == REVIEW ? &c_ok : mode == WAITING ? &c_warn : &c_fg;
	double d = 2 * sr, in = hit_is_down(sx - sr, sy - sr) ? 0.62 : 0.78;
	hit(sx - sr, sy - sr, d, d, "shoot", NULL);
	if(!ui_visible(cr, sx - sr, sy - sr, d, d)) return;
	cairo_new_path(cr);
	cairo_arc(cr, sx, sy, sr - 3 * lw, 0, 2 * M_PI);
	cairo_set_source_rgba(cr, c_accent.r, c_accent.g, c_accent.b, 0.22);
	cairo_set_line_width(cr, 6 * lw), cairo_stroke_preserve(cr);
	set_color(cr, &c_accent), cairo_set_line_width(cr, 2 * lw), cairo_stroke(cr);
	cairo_arc(cr, sx, sy, sr * in, 0, 2 * M_PI);
	set_color(cr, c), cairo_fill(cr);
	if(mode == REVIEW) {
		cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND), cairo_set_line_join(cr, CAIRO_LINE_JOIN_ROUND);
		cairo_move_to(cr, sx - sr * 0.33, sy + sr * 0.02), cairo_line_to(cr, sx - sr * 0.08, sy + sr * 0.28), cairo_line_to(cr, sx + sr * 0.36, sy - sr * 0.26);
		set_color(cr, &c_bg), cairo_set_line_width(cr, sr * 0.11), cairo_stroke(cr);
	}
}

static double tools_from, tools_end;      /* the room there is for buttons */

static void
put(cairo_t *cr, double *x, double *y, int down, IconFn fn, const Color *c, int on, const char *cmd)
{
	/* a small window has them in several columns, or rows */
	if((down ? *y : *x) + touch > tools_end + 0.5) *(down ? y : x) = tools_from, *(down ? x : y) += touch;
	button(cr, *x, *y, touch, fn, c, on, cmd);
	*(down ? y : x) += touch;
}

static void
draw(cairo_t *cr, double w, double h)
{
	int wide = w >= h, page = doc && cam == CAM_REAR, n, busy;
	double top = bar_h, bot = h - bar_h, lines, tool, side = 28 * mm;
	double x0, y0, x1, y1, bx, by, tx, ty;
	const Img *m = mode == REVIEW ? &shot_small : mode == VIEW ? &last : &live;
	char right[160], detail[PATH_MAX + 64], state[48];

	/* wide: the tools on one side and the shutter on the other, at the height
	 * of a thumb. upright: tools above, shutter below */
	tools_from = wide ? top : 0, tools_end = wide ? bot : w;
	lines = ceil((11 * touch + touch / 3) / (floor((tools_end - tools_from) / touch) * touch));
	tool = fmax(1, lines) * touch + lw;
	if(wide) {
		side = fmin(side, w * 0.2);
		x0 = left_hand ? side : tool, x1 = left_hand ? w - tool : w - side, y0 = top, y1 = bot;
		sx = left_hand ? side / 2 : w - side / 2, sy = (top + bot) / 2, sr = side * 0.42;
		tx = left_hand ? w - tool + lw : 0, ty = top;
		fill_rect(cr, left_hand ? w - tool : tool - lw, top, lw, bot - top, &c_grid);
	} else {
		side = fmin(side, h * 0.2);
		x0 = 0, x1 = w, y0 = top + tool, y1 = bot - side;
		sx = w / 2, sy = bot - side / 2, sr = side * 0.42;
		tx = 0, ty = top;
		fill_rect(cr, 0, top + tool - lw, w, lw, &c_grid);
	}
	put(cr, &tx, &ty, wide, ic_rear, &c_accent, cam == CAM_REAR, "camera-rear");
	put(cr, &tx, &ty, wide, ic_front, &c_accent, cam == CAM_FRONT, "camera-front");
	put(cr, &tx, &ty, wide, ic_ir, &c_accent, cam == CAM_IR, "camera-infrared");
	*(wide ? &ty : &tx) += touch / 3;
	if(cam == CAM_REAR) {
		put(cr, &tx, &ty, wide, doc ? ic_doc : ic_photo, &c_ok, doc, "toggle-document");
		if(doc) {
			put(cr, &tx, &ty, wide, ic_look, look == LOOK_COLOUR ? &c_magenta : look == LOOK_GREY ? &c_text : &c_warn, 0, "next-look");
			put(cr, &tx, &ty, wide, ic_turn, &c_magenta, turn != 0, "turn-right");
			put(cr, &tx, &ty, wide, ic_newdoc, &c_ok, fresh_doc, "new-document");
		}
	}
	if(cam == CAM_IR) put(cr, &tx, &ty, wide, ic_light, &c_err, cs.light, "toggle-light");
	put(cr, &tx, &ty, wide, ic_night, &c_warn, night, "toggle-night");
	put(cr, &tx, &ty, wide, ic_undo, &c_warn, 0, "delete-last");
	put(cr, &tx, &ty, wide, ic_folder, &c_dim, 0, "change-directory");
	if(wide) put(cr, &tx, &ty, wide, ic_side, &c_dim, left_hand, "swap-side");

	/* the picture */
	if(m->d) {
		double mg = mode == REVIEW ? 5 * mm : 0;
		vk = fmin((x1 - x0 - 2 * mg) / m->w, (y1 - y0 - 2 * mg) / m->h);
		vx = floor((x0 + x1 - vk * m->w) / 2), vy = floor((y0 + y1 - vk * m->h) / 2);
		draw_img(cr, m, vx, vy, vk * m->w, vk * m->h, mode != VIEW);
	} else {
		vk = 0;
		draw_centred(cr, *cs.error ? cs.error : "the camera is starting", x0, y0, x1 - x0, y1 - y0, *cs.error ? &c_err : &c_dim);
	}
	if(m->d && (mode == LIVE || mode == WAITING)) {
		double W = vk * m->w, H = vk * m->h;
		if(page && cs.page) {
			quad(cr, cs.q, vx, vy, W, H);
			cairo_set_source_rgba(cr, c_accent.r, c_accent.g, c_accent.b, 0.12), cairo_fill_preserve(cr);
			set_color(cr, &c_accent), cairo_set_line_width(cr, 2 * lw), cairo_stroke(cr);
		}
		if(cs.focusing || mode == WAITING) chip(cr, cs.focusing ? "focus" : "hold still", vx + pad, vy + pad, bar_h, &c_bg, &c_warn);
		if(*cs.error) draw_centred(cr, cs.error, vx, vy, W, H, &c_err);
	}
	if(mode == REVIEW && m->d) {
		double W = vk * m->w, H = vk * m->h, r = 2.2 * mm;
		cairo_set_fill_rule(cr, CAIRO_FILL_RULE_EVEN_ODD);
		cairo_rectangle(cr, vx, vy, W, H);
		quad(cr, corner, vx, vy, W, H);
		cairo_set_source_rgba(cr, 0, 0, 0, 0.6), cairo_fill(cr);
		quad(cr, corner, vx, vy, W, H);
		set_color(cr, &c_accent), cairo_set_line_width(cr, 2 * lw), cairo_stroke(cr);
		for(int i = 0; i < 4; i++) {
			cairo_new_path(cr);
			cairo_arc(cr, vx + corner[2*i] * W, vy + corner[2*i+1] * H, r, 0, 2 * M_PI);
			set_color(cr, i == drag ? &c_warn : &c_accent), cairo_stroke(cr);
		}
		if(drag >= 0) {          /* a finger hides what it moves: show it elsewhere */
			double R = 15 * mm, z = 1.6, cx = corner[2*drag] < 0.5 ? vx + W - R - 2 * mm : vx + R + 2 * mm, cy = corner[2*drag+1] < 0.5 ? vy + H - R - 2 * mm : vy + R + 2 * mm;
			cairo_save(cr);
			cairo_new_path(cr), cairo_arc(cr, cx, cy, R, 0, 2 * M_PI), cairo_clip(cr);
			fill_rect(cr, cx - R, cy - R, 2 * R, 2 * R, &c_bg);
			cairo_translate(cr, cx - corner[2*drag] * W * z, cy - corner[2*drag+1] * H * z);
			cairo_scale(cr, W * z / m->w, H * z / m->h);
			{
				cairo_surface_t *s = cairo_image_surface_create_for_data(m->d, CAIRO_FORMAT_RGB24, m->w, m->h, m->w * 4);
				cairo_set_source_surface(cr, s, 0, 0), cairo_paint(cr);
				cairo_surface_destroy(s);
			}
			cairo_restore(cr);
			set_color(cr, &c_accent), cairo_set_line_width(cr, 2 * lw);
			cairo_new_path(cr), cairo_arc(cr, cx, cy, R, 0, 2 * M_PI), cairo_stroke(cr);
			cairo_move_to(cr, cx - 3 * mm, cy), cairo_line_to(cr, cx + 3 * mm, cy), cairo_move_to(cr, cx, cy - 3 * mm), cairo_line_to(cr, cx, cy + 3 * mm);
			cairo_set_line_width(cr, lw), cairo_stroke(cr);
		}
		chip(cr, corners_found ? "the sheet; drag its corners if need be" : "no sheet found: drag the corners", vx + pad, vy + pad, bar_h, &c_bg, corners_found ? &c_accent : &c_warn);
	}

	/* beside the shutter: the last result, or what else to do with a scan */
	draw_shutter(cr);
	bx = wide ? sx - side * 0.42 : sx - sr - 24 * mm, by = wide ? sy - sr - 22 * mm : sy - 8 * mm;
	if(mode == REVIEW) {
		double s = 1.6 * touch;
		if(wide) button(cr, sx - s / 2, sy + sr + 8 * mm, s, ic_again, &c_err, 0, "again"), button(cr, sx - s / 2, sy - sr - 8 * mm - s, s, ic_whole, &c_magenta, 0, "whole-picture");
		else button(cr, sx + sr + 8 * mm, sy - s / 2, s, ic_again, &c_err, 0, "again"), button(cr, sx - sr - 8 * mm - s, sy - s / 2, s, ic_whole, &c_magenta, 0, "whole-picture");
	} else {
		double tw = wide ? side * 0.84 : 20 * mm, th = 16 * mm;
		pthread_mutex_lock(&mu);
		if(last.d) {
			double k = fmin(tw / last.w, th / last.h), lx = bx + (tw - k * last.w) / 2, ly = by + (th - k * last.h) / 2;
			draw_img(cr, &last, lx, ly, k * last.w, k * last.h, 1);
			outline(cr, lx - 2 * lw, ly - 2 * lw, k * last.w + 4 * lw, k * last.h + 4 * lw, 2 * lw, mode == VIEW ? &c_accent : &c_dim);
			hit(bx, by, tw, th, "view-last", NULL);
		}
		pthread_mutex_unlock(&mu);
	}
	if(flash_at > 0 && now_s() - flash_at < 0.12) fill_rect(cr, vx, vy, vk * m->w, vk * m->h, &c_fg);

	pthread_mutex_lock(&mu);
	n = npages, busy = njobs;
	pthread_mutex_unlock(&mu);
	if(fresh_doc) n = 0;
	if(page) snprintf(detail, sizeof detail, "%s  %d page%s%s", n ? base(docname) : "new document", n, n == 1 ? "" : "s", busy ? "  writing" : "");
	else snprintf(detail, sizeof detail, "%s", busy ? "writing" : *last_path ? base(last_path) : "");
	snprintf(right, sizeof right, "%s%.0f fps", in_memory ? "in memory only, lost at the next boot  " : "", cs.fps);
	top_bar(cr, w, cam_names[cam], 0, detail, right);
	snprintf(state, sizeof state, "%s", mode == REVIEW ? "review" : mode == VIEW ? "last" : page ? "document" : "photograph");
	if(cs.lens >= 0) snprintf(right, sizeof right, "%s  lens %d", page ? look_names[look] : "", cs.lens);
	else snprintf(right, sizeof right, "%s", cs.light ? "infrared light is on" : "");
	bottom_bar(cr, h - bar_h, w, state, right);
}

/* ---------------------------------------------------------------- pointer */

static void
pointer(const Ptr *p)
{
	static int id;
	const Img *m = mode == REVIEW ? &shot_small : &live;
	double x, y;
	ui_cursor(p->tool != T_TOUCH);
	if(!m->d || vk <= 0) return;
	x = (p->x - vx) / (vk * m->w), y = (p->y - vy) / (vk * m->h);
	if(mode == REVIEW) {
		if(p->type == P_DOWN && drag < 0) {
			double best = 14 * mm;
			for(int i = 0; i < 4; i++) {
				double d = hypot(p->x - vx - corner[2*i] * vk * m->w, p->y - vy - corner[2*i+1] * vk * m->h);
				if(d < best) best = d, drag = i;
			}
			id = p->id, lens_drag = 0;
		} else if(p->type == P_MOVE && drag >= 0 && p->id == id) {
			corner[2*drag] = fmax(0, fmin(1, x)), corner[2*drag+1] = fmax(0, fmin(1, y));
			ui_redraw();
		} else if((p->type == P_UP || p->type == P_CANCEL) && p->id == id) drag = -1, ui_redraw();
		return;
	}
	if(mode == VIEW) { if(p->type == P_UP) mode = LIVE, ui_redraw(); return; }
	if(p->type == P_WHEEL && cs.lens >= 0) cmd_focus(p->button < 0 ? 16 : -16);
	if(p->type == P_DOWN && x >= 0 && y >= 0 && x <= 1 && y <= 1 && cs.lens >= 0 && mode == LIVE) cam_focus(x, y), ui_redraw();
}

static void
wake(void)
{
	Img m;
	int changed = cam_look(&live, &live_seq);
	CamState o = cs;
	cam_state(&cs);
	if(*cs.error && strcmp(cs.error, o.error)) ui_msg(&c_err, "%s", cs.error);
	if(cam_shot(&m)) {
		if(mode != WAITING) img_free(&m);
		else {
			flash_at = now_s();
			if(doc && cam == CAM_REAR) to_review(m);
			else hand_over(m, 0), mode = LIVE;
			ui_redraw();
		}
	}
	pthread_mutex_lock(&mu);
	if(said.news) {
		char b[sizeof said.msg];
		int bad = said.bad;
		snprintf(b, sizeof b, "%s", said.msg);
		said.news = 0;
		pthread_mutex_unlock(&mu);
		ui_msg(bad ? &c_err : &c_ok, "%s", b);
	} else pthread_mutex_unlock(&mu);
	if((changed && mode != REVIEW && mode != VIEW) || o.focusing != cs.focusing || o.which != cs.which || o.light != cs.light) ui_redraw();
}

static void
tick(void)
{
	if(flash_at > 0 && now_s() - flash_at > 0.12) flash_at = -1, ui_redraw();
	if(mode == WAITING && now_s() - wait_from > 9) mode = LIVE, ui_msg(&c_err, "no picture came from the camera");
}

static void
finish(void)
{
	cam_quit();
	if(writer_on) {
		pthread_mutex_lock(&mu);
		stopping = 1;
		pthread_cond_signal(&cv);
		pthread_mutex_unlock(&mu);
		pthread_join(writer, NULL);
	}
	if(said.news && said.bad) fprintf(stderr, "obscura: %s\n", said.msg);
}

static const UiApp me = { "obscura", "obscura", VERSION, cmds, keys, hints, ic_obscura, draw, pointer, tick, wake, finish };

/* -------------------------------------------------------------- self test */

static int failed;
#define CHECK(c) do { if(!(c)) printf("FAILED line %d: %s\n", __LINE__, #c), failed++; } while(0)

/* a sheet with lines of writing on a dark table, in slanting light */
static Img
fake(int w, int h, const double q[8])
{
	Img m = img_new(w, h);
	cairo_surface_t *s;
	cairo_t *cr;
	unsigned r = 1;
	if(!m.d) exit(1);
	s = cairo_image_surface_create_for_data(m.d, CAIRO_FORMAT_RGB24, w, h, w * 4);
	cr = cairo_create(s);
	cairo_set_source_rgb(cr, 0.32, 0.24, 0.18), cairo_paint(cr);
	quad(cr, q, 0, 0, w, h);
	cairo_set_source_rgb(cr, 0.93, 0.91, 0.84), cairo_fill(cr);
	cairo_set_source_rgb(cr, 0.12, 0.12, 0.15), cairo_set_line_width(cr, h / 200.0);
	for(int i = 2; i < 18; i++) {
		double a = i / 20.0;
		for(int e = 0; e < 2; e++) {
			double u = e ? 0.85 : 0.15;
			double x = (1-a) * ((1-u) * q[0] + u * q[2]) + a * ((1-u) * q[6] + u * q[4]), y = (1-a) * ((1-u) * q[1] + u * q[3]) + a * ((1-u) * q[7] + u * q[5]);
			(e ? cairo_line_to : cairo_move_to)(cr, x * w, y * h);
		}
	}
	cairo_stroke(cr);
	cairo_destroy(cr);
	cairo_surface_destroy(s);
	for(int y = 0; y < h; y++) for(int x = 0; x < w; x++) for(int c = 0; c < 3; c++) {
		unsigned char *p = &m.d[((size_t)y * w + x) * 4 + c];
		r = r * 1103515245 + 12345;
		int v = (int)(*p * (0.60 + 0.40 * x / w)) + (int)(r >> 16) % 9 - 4;
		*p = v < 0 ? 0 : v > 255 ? 255 : v;
	}
	return m;
}

/* a lens whose picture comes `lag` frames late, sharpest at `at` */
static int
sweep_test(int at, int lag)
{
	Sweep s;
	int hist[64] = { 0 }, n = 0, done = 0;
	sweep_start(&s);
	while(!done && n < 200) {
		int seen = n >= lag ? hist[(n - lag) & 63] : 300;
		double d = (seen - at) / 60.0;
		done = sweep_step(&s, 0.3 + 1 / (1 + d * d));
		hist[n++ & 63] = s.pos;
	}
	if(abs(s.pos - at) > 20 || n > 75) printf("lens at %d, %d frames late: found %d after %d frames\n", at, lag, s.pos, n);
	return abs(s.pos - at) <= 20 && n <= 75;
}

static int
selftest(void)
{
	static const double sheets[][8] = {
		{ 0.2, 0.12, 0.78, 0.15, 0.82, 0.9, 0.17, 0.88 }, { 0.3, 0.1, 0.8, 0.25, 0.68, 0.92, 0.16, 0.75 }, { 0.08, 0.2, 0.93, 0.2, 0.9, 0.85, 0.1, 0.85 },
	};
	char dir[] = "/tmp/obscura-test-XXXXXX", cmd[64], pdf[PATH_MAX + 8];
	struct stat sb;
	double q[8];
	if(!mkdtemp(dir)) { perror("mkdtemp"); return 1; }
	root = dir;
	for(int at = 60; at <= 800; at += 74) for(int lag = 3; lag <= 5; lag++) CHECK(sweep_test(at, lag));
	for(size_t i = 0; i < sizeof sheets / sizeof *sheets; i++) {
		Img m = fake(1000, 750, sheets[i]);
		CHECK(page_find(&m, q));
		for(int k = 0; k < 8; k++) CHECK(fabs(q[k] - sheets[i][k]) < 0.006);
		img_free(&m);
	}
	{       /* nothing there, nothing found */
		Img m = img_new(800, 600);
		unsigned r = 7;
		for(int i = 0; i < 800 * 600 * 4; i++) r = r * 1103515245 + 12345, m.d[i] = 100 + (r >> 16) % 20;
		CHECK(!page_find(&m, q));
		img_free(&m);
	}
	{       /* turning */
		Img m = img_new(3, 2), t;
		for(int i = 0; i < 24; i++) m.d[i] = i / 4;
		t = img_turn(&m, 1);
		CHECK(t.w == 2 && t.h == 3 && t.d[0] == 3 && t.d[4] == 0 && t.d[20] == 2);
		img_free(&t);
		img_free(&m);
	}
	{       /* the whole way: a page is A4, white and as dark as ink where there is ink */
		Img m = fake(3256, 2448, sheets[0]), f = page_flat(&m, sheets[0]);
		long white = 0, black = 0, n = (long)f.w * f.h;
		CHECK(fabs((double)f.h / f.w - M_SQRT2) < 0.01 || fabs((double)f.w / f.h - M_SQRT2) < 0.01 || (double)f.w / f.h < 1.32);
		page_look(&f, LOOK_COLOUR);
		for(long i = 0; i < n; i++) white += f.d[i*4] > 245 && f.d[i*4+1] > 245 && f.d[i*4+2] > 245, black += f.d[i*4+1] < 60;
		CHECK(white > 0.85 * n && black > 0.02 * n);
		img_free(&f);
		memcpy(corner, sheets[0], sizeof corner);
		doc = 1, cam = CAM_REAR;
		to_review(m);
		CHECK(mode == REVIEW && corners_found && fabs(corner[0] - 0.2) < 0.006);
		ui_shot("/dev/null", 1920, 1280);
		cmd_shoot(0);
		CHECK(mode == LIVE && npages == 1 && last.d);
	}
	look = LOOK_GREY, turn = 1;
	to_review(fake(1600, 1200, sheets[1])), cmd_shoot(0);
	CHECK(npages == 2);
	snprintf(pdf, sizeof pdf, "%s.pdf", docname);
	CHECK(!stat(pdf, &sb) && sb.st_size > 20000);
	cmd_delete(0);
	CHECK(npages == 1 && !stat(pdf, &sb));
	cmd_new_doc(0), to_review(fake(800, 600, sheets[2])), cmd_shoot(0);
	{ char was[PATH_MAX + 8]; snprintf(was, sizeof was, "%s.pdf", docname); CHECK(npages == 1 && strcmp(was, pdf) && !stat(was, &sb)); }
	doc = 0, hand_over(fake(800, 600, sheets[2]), 0);
	{ int w = 0, h = 0; CHECK(jpeg_size(last_path, &w, &h) && w == 800 && h == 600); }
	{       /* another directory: the next page begins a document there */
		char two[PATH_MAX], line[PATH_MAX + 32], *p;
		root = strdup(root);
		setenv("XDG_CONFIG_HOME", dir, 1), unsetenv("OBSCURA_DIR");
		snprintf(two, sizeof two, "%s/a b/two", dir), snprintf(line, sizeof line, "change-directory %s/", two);
		CHECK(ui_command(line) && !strcmp(root, two));
		p = ui_dir("OBSCURA_DIR", "pictures", "~/pictures"); CHECK(!strcmp(p, two)); free(p);
		doc = 1, to_review(fake(800, 600, sheets[2])), cmd_shoot(0);
		CHECK(!strncmp(docname, two, strlen(two)) && npages == 1);
		accept_dir("/proc/nowhere"); CHECK(!strcmp(root, two));
		doc = 0;
	}
	root = "/proc/nowhere", hand_over(fake(80, 60, sheets[2]), 0);
	CHECK(said.bad);
	{       /* the help: read, and left by any of these; nothing happens behind it */
		static const char *const out[] = { "<f1>", "ESC", "q", "C-g", "RET", "e" };
		for(size_t i = 0; i < sizeof out / sizeof *out; i++) {
			ui_press("<f1>"); CHECK(ui_helping());
			ui_press("SPC"), ui_press("<up>"); CHECK(ui_helping());
			ui_shot("/dev/null", 1000, 700);
			ui_press(out[i]); CHECK(!ui_helping());
		}
	}
	for(const Key *k = keys; k->seq; k++) {
		const Cmd *c;
		for(c = cmds; c->name && strcmp(c->name, k->cmd); c++) {}
		CHECK(c->name || !strcmp(k->cmd, "execute-extended-command"));
	}
	snprintf(cmd, sizeof cmd, "rm -r '%s'", dir);
	if(system(cmd)) {}
	printf(failed ? "%d checks failed\n" : "all checks passed\n", failed);
	return failed != 0;
}

static void
usage(FILE *f)
{
	fputs("usage: obscura [options]\n"
	      "  -c, --camera NAME  rear, front or infrared\n"
	      "  -p, --photo        photographs instead of documents\n"
	      "  -l, --left         the shutter under the left thumb\n"
	      "  -d, --dir DIR      where pictures go, this time; C-x d chooses for good\n"
	      "  --tuning DIR       the colour tuning of libcamera, instead of the one installed\n"
	      "  -f, --fullscreen   begin on the whole screen; F11 changes it\n"
	      "  -e, --eval CMD     run a command as M-x does; may be repeated\n"
	      "  --selftest, -V, --version, -h, --help\n", f);
}

int
main(int argc, char **argv)
{
	static const struct option lo[] = {
		{ "camera", 1, 0, 'c' }, { "photo", 0, 0, 'p' }, { "left", 0, 0, 'l' }, { "dir", 1, 0, 'd' }, { "fullscreen", 0, 0, 'f' },
		{ "eval", 1, 0, 'e' }, { "selftest", 0, 0, 1 }, { "shot", 1, 0, 2 }, { "tuning", 1, 0, 3 }, { "version", 0, 0, 'V' }, { "help", 0, 0, 'h' }, { 0, 0, 0, 0 }
	};
	const char *dir = NULL, *ev[64], *tuning = NULL;
	int c, whole = 0, test = 0, nev = 0, told = 0;
	char *probe;
	while((c = getopt_long(argc, argv, "c:pld:fe:Vh", lo, NULL)) != -1)
		switch(c) {
		case 'c':
			for(cam = 0; cam < CAM_N && strncmp(cam_names[cam], optarg, strlen(optarg)); cam++) {}
			if(cam == CAM_N) { usage(stderr); return 2; }
			break;
		case 'p': doc = 0; break;
		case 'l': left_hand = 1; break;
		case 'd': dir = optarg; break;
		case 'f': whole = 1; break;
		case 'e': if(nev < 64) ev[nev++] = optarg; break;
		case 1: test = 1; break;
		case 3: tuning = optarg, told = 1; break;
		case 2: ui_headless(&me, 220); cs.lens = 304; to_review(fake(1000, 750, (double[8]){ 0.2, 0.12, 0.78, 0.15, 0.82, 0.9, 0.17, 0.88 })); ui_shot(optarg, 1920, 1280); return 0;
		case 'V': puts("obscura " VERSION); return 0;
		case 'h': usage(stdout); return 0;
		default: usage(stderr); return 2;
		}
	if(optind < argc) { usage(stderr); return 2; }
	if(test) { ui_headless(&me, 220); return selftest(); }
	if(!ui_open(&me, whole)) { fprintf(stderr, "obscura: cannot open the display\n"); return 1; }
	root = dir ? ui_path(dir) : ui_dir("OBSCURA_DIR", "pictures", "~/pictures");
	if(!ui_mkdirs(root)) ui_msg(&c_err, "%s: %s", root, strerror(errno));
	in_memory = ui_on_tmpfs(root);
	if(in_memory) ui_msg(&c_warn, "%s is in memory and is lost at the next boot; C-x d chooses another place", root);
	/* the colours of the cameras: as told, or those that came with obscura */
	if(!tuning) tuning = ui_resource("tuning");
	if(tuning) probe = ui_path(tuning), setenv("LIBCAMERA_IPA_CONFIG_PATH", probe, told), free(probe);
	else if(!access(TUNINGDIR, R_OK)) setenv("LIBCAMERA_IPA_CONFIG_PATH", TUNINGDIR, 0);
	cam_init(ui_resource("rear"), ui_resource("front"));
	cam_state(&cs);
	writer_on = !pthread_create(&writer, NULL, write_run, NULL);
	cmd_camera(cam);
	for(int i = 0; i < nev; i++) if(!ui_command(ev[i])) fprintf(stderr, "obscura: %s: no such command\n", ev[i]);
	ui_run();
	return 0;
}
