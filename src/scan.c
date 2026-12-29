/*
 * scan.c - see scan.h.
 *
 * MIT License.
 */
#define _GNU_SOURCE
#include "scan.h"

#include <cairo-pdf.h>
#include <errno.h>
#include <math.h>
#include <setjmp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <jpeglib.h>

const char *const look_names[LOOK_N] = { "colour", "grey", "photo" };

Img
img_new(int w, int h)
{
	Img m = { w, h, malloc((size_t)w * h * 4) };
	return m;
}

void img_free(Img *m) { free(m->d); memset(m, 0, sizeof *m); }

void
img_mirror(Img *m)
{
	for(int y = 0; y < m->h; y++) {
		unsigned *a = (unsigned *)(m->d + (size_t)y * m->w * 4), *b = a + m->w - 1;
		for(; a < b; a++, b--) { unsigned t = *a; *a = *b, *b = t; }
	}
}

Img
img_turn(const Img *m, int q)
{
	Img o;
	const unsigned *s = (const unsigned *)m->d;
	unsigned *d;
	q &= 3;
	o = q & 1 ? img_new(m->h, m->w) : img_new(m->w, m->h);
	if(!(d = (unsigned *)o.d)) return o;
	for(int y = 0; y < o.h; y++)
		for(int x = 0; x < o.w; x++) {
			int sx = q == 0 ? x : q == 1 ? y : q == 2 ? m->w - 1 - x : m->w - 1 - y;
			int sy = q == 0 ? y : q == 1 ? m->h - 1 - x : q == 2 ? m->h - 1 - y : x;
			d[(size_t)y * o.w + x] = s[(size_t)sy * m->w + sx];
		}
	return o;
}

Img
img_small(const Img *m, int by)
{
	Img o = img_new(m->w / by, m->h / by);
	if(!o.d) return o;
	for(int y = 0; y < o.h; y++)
		for(int x = 0; x < o.w; x++)
			for(int c = 0; c < 4; c++) {
				unsigned s = 0;
				for(int j = 0; j < by; j++)
					for(int i = 0; i < by; i++) s += m->d[((size_t)(y * by + j) * m->w + x * by + i) * 4 + c];
				o.d[((size_t)y * o.w + x) * 4 + c] = s / (by * by);
			}
	return o;
}

/* ------------------------------------------------------- finding the sheet */

typedef struct { double x, y; } V;
static double cross(V a, V b, V c) { return (b.x - a.x) * (c.y - a.y) - (b.y - a.y) * (c.x - a.x); }
static int v_cmp(const void *a, const void *b) { const V *p = a, *q = b; return p->x != q->x ? (p->x > q->x) - (p->x < q->x) : (p->y > q->y) - (p->y < q->y); }

static int
hull(V *p, int n, V *h)
{
	int k = 0;
	qsort(p, n, sizeof *p, v_cmp);
	for(int i = 0; i < n; i++) { while(k >= 2 && cross(h[k-2], h[k-1], p[i]) <= 0) k--; h[k++] = p[i]; }
	for(int i = n - 2, t = k + 1; i >= 0; i--) { while(k >= t && cross(h[k-2], h[k-1], p[i]) <= 0) k--; h[k++] = p[i]; }
	return k - 1;
}

static double
area(const V *p, int n)
{
	double a = 0;
	for(int i = 0; i < n; i++) a += p[i].x * p[(i+1)%n].y - p[(i+1)%n].x * p[i].y;
	return fabs(a) / 2;
}

/* The sheet is what is bright and in one piece: a threshold between the two
 * kinds of brightness there are (Otsu), the largest piece above it, the hull
 * of that and the four corners that fill the hull best. */
int
page_find(const Img *m, double q[8])
{
	int w = m->w, h = m->h, n = w * h, thr = 0, best = 0, bestn = 0, found = 0;
	unsigned char *g = malloc(n);
	int *lab = calloc(n, sizeof *lab), *st = malloc(n * sizeof *st), hist[256] = { 0 }, nl = 0;
	V *e = NULL, *hl = NULL;
	if(!g || !lab || !st) goto out;
	for(int i = 0; i < n; i++) g[i] = (m->d[i*4] * 29 + m->d[i*4+1] * 150 + m->d[i*4+2] * 77) >> 8;
	for(int y = 0; y < h; y++)               /* a little blur, against noise */
		for(int x = 1, p = g[y*w]; x < w - 1; x++) { int c = g[y*w+x]; g[y*w+x] = (p + 2 * c + g[y*w+x+1]) / 4; p = c; }
	for(int i = 0; i < n; i++) hist[g[i]]++;
	{
		double sum = 0, sb = 0, wb = 0, top = -1;
		for(int i = 0; i < 256; i++) sum += (double)i * hist[i];
		for(int i = 0; i < 256; i++) {
			double wf, d;
			wb += hist[i], wf = n - wb, sb += (double)i * hist[i];
			if(!wb || !wf) continue;
			d = sb / wb - (sum - sb) / wf;
			if(wb * wf * d * d > top) top = wb * wf * d * d, thr = i;
		}
	}
	for(int i = 0; i < n; i++) {
		int sp = 0, cnt = 0;
		if(lab[i] || g[i] <= thr) continue;
		lab[i] = ++nl, st[sp++] = i;
		while(sp) {
			int c = st[--sp], x = c % w;
			cnt++;
#define GO(t) do { int t_ = (t); if(!lab[t_] && g[t_] > thr) lab[t_] = nl, st[sp++] = t_; } while(0)
			if(x) GO(c - 1);
			if(x < w - 1) GO(c + 1);
			if(c >= w) GO(c - w);
			if(c < n - w) GO(c + w);
		}
		if(cnt > bestn) bestn = cnt, best = nl;
	}
	if(bestn > n / 10 && (e = malloc(2 * h * sizeof *e)) && (hl = malloc((4 * h + 2) * sizeof *hl))) {
		int ne = 0, nh, b[4] = { 0 };
		double ha, qa = 0;
		V c[4];
		for(int y = 0; y < h; y++) {
			int l = 0, r = w - 1;
			while(l < w && lab[y*w+l] != best) l++;
			if(l == w) continue;
			while(lab[y*w+r] != best) r--;
			e[ne++] = (V){ l, y }, e[ne++] = (V){ r + 1, y };
		}
		nh = hull(e, ne, hl);
		ha = area(hl, nh);
		while(nh > 32) {                 /* drop the corner that matters least */
			int k = 0;
			double least = 1e18;
			for(int i = 0; i < nh; i++) {
				double a = fabs(cross(hl[(i+nh-1)%nh], hl[i], hl[(i+1)%nh]));
				if(a < least) least = a, k = i;
			}
			memmove(hl + k, hl + k + 1, (nh - k - 1) * sizeof *hl), nh--;
		}
		for(int i = 0; i < nh; i++) for(int j = i + 1; j < nh; j++) for(int k = j + 1; k < nh; k++) for(int l = k + 1; l < nh; l++) {
			V t[4] = { hl[i], hl[j], hl[k], hl[l] };
			double a = area(t, 4);
			if(a > qa) qa = a, b[0] = i, b[1] = j, b[2] = k, b[3] = l;
		}
		if(nh >= 4 && qa > 0.92 * ha && bestn > 0.7 * ha && qa > 0.1 * n && qa < 0.985 * n) {
			int first = 0;
			found = 1;
			for(int i = 0; i < 4; i++) c[i] = hl[b[i]];
			for(int i = 0; i < 4; i++) {
				V p = c[(i+3)%4], o = c[i], r = c[(i+1)%4];
				double co = ((p.x - o.x) * (r.x - o.x) + (p.y - o.y) * (r.y - o.y)) / (hypot(p.x - o.x, p.y - o.y) * hypot(r.x - o.x, r.y - o.y) + 1e-9);
				if(fabs(co) > 0.6) found = 0;     /* 53 to 127 degrees */
				if(c[i].x + c[i].y < c[first].x + c[first].y) first = i;
			}
			/* the hull runs clockwise on a screen, where y points down */
			for(int i = 0; i < 4 && found; i++) q[2*i] = c[(first+i)%4].x / w, q[2*i+1] = c[(first+i)%4].y / h;
		}
	}
out:
	free(g), free(lab), free(st), free(e), free(hl);
	return found;
}

/* ------------------------------------------------------- laying it flat */

/* the projective map that takes the unit square to the corners */
static void
square_to(const double q[8], double m[9])
{
	double dx1 = q[2] - q[4], dx2 = q[6] - q[4], dx3 = q[0] - q[2] + q[4] - q[6];
	double dy1 = q[3] - q[5], dy2 = q[7] - q[5], dy3 = q[1] - q[3] + q[5] - q[7];
	double d = dx1 * dy2 - dx2 * dy1;
	double g = d ? (dx3 * dy2 - dx2 * dy3) / d : 0, h = d ? (dx1 * dy3 - dx3 * dy1) / d : 0;
	m[0] = q[2] - q[0] + g * q[2], m[1] = q[6] - q[0] + h * q[6], m[2] = q[0];
	m[3] = q[3] - q[1] + g * q[3], m[4] = q[7] - q[1] + h * q[7], m[5] = q[1];
	m[6] = g, m[7] = h, m[8] = 1;
}

Img
page_flat(const Img *m, const double in[8])
{
	double q[8], M[9], w, h, r;
	Img o;
	for(int i = 0; i < 4; i++) q[2*i] = in[2*i] * m->w, q[2*i+1] = in[2*i+1] * m->h;
	w = fmax(hypot(q[2] - q[0], q[3] - q[1]), hypot(q[4] - q[6], q[5] - q[7]));
	h = fmax(hypot(q[6] - q[0], q[7] - q[1]), hypot(q[4] - q[2], q[5] - q[3]));
	w = fmax(w, 16), h = fmax(h, 16);
	r = fmax(w, h) / fmin(w, h);
	if(r > 1.32 && r < 1.52) {               /* nearly A4 is A4 */
		if(w > h) h = w / M_SQRT2; else w = h / M_SQRT2;
	}
	o = img_new((int)w, (int)h);
	if(!o.d) return o;
	square_to(q, M);
	for(int y = 0; y < o.h; y++) {
		/* a hair inside, so that no table shows at the rim */
		double v = 0.002 + 0.996 * (y + 0.5) / o.h;
		unsigned char *d = o.d + (size_t)y * o.w * 4;
		for(int x = 0; x < o.w; x++, d += 4) {
			double u = 0.002 + 0.996 * (x + 0.5) / o.w, z = M[6] * u + M[7] * v + 1;
			double sx = (M[0] * u + M[1] * v + M[2]) / z - 0.5, sy = (M[3] * u + M[4] * v + M[5]) / z - 0.5;
			int ix, iy, fx, fy;
			const unsigned char *s;
			sx = sx < 0 ? 0 : sx > m->w - 1.001 ? m->w - 1.001 : sx;
			sy = sy < 0 ? 0 : sy > m->h - 1.001 ? m->h - 1.001 : sy;
			ix = (int)sx, iy = (int)sy, fx = (int)((sx - ix) * 256), fy = (int)((sy - iy) * 256);
			s = m->d + ((size_t)iy * m->w + ix) * 4;
			for(int c = 0; c < 3; c++) {
				int a = s[c] * (256 - fx) + s[c+4] * fx, b = s[m->w*4+c] * (256 - fx) + s[m->w*4+c+4] * fx;
				d[c] = (a * (256 - fy) + b * fy) >> 16;
			}
			d[3] = 255;
		}
	}
	return o;
}

/* Paper is what is bright in its neighbourhood. Its brightness and tint, by
 * tiles, is what the light of the room did to white, and is divided away. */
void
page_look(Img *m, int look)
{
	enum { T = 64 };
	int tw = (m->w + T - 1) / T, th = (m->h + T - 1) / T, glob[3] = { 1, 1, 1 };
	float *bg, *sm;
	if(look == LOOK_PHOTO) return;
	bg = malloc((size_t)tw * th * 3 * sizeof *bg), sm = malloc((size_t)tw * th * 3 * sizeof *sm);
	if(!bg || !sm) { free(bg), free(sm); return; }
	for(int c = 0; c < 3; c++) {
		int all[256] = { 0 }, tot = 0, acc = 0;
		for(int ty = 0; ty < th; ty++)
			for(int tx = 0; tx < tw; tx++) {
				int hist[256] = { 0 }, n = 0, a = 0, v = 255;
				for(int y = ty * T; y < (ty + 1) * T && y < m->h; y += 2)
					for(int x = tx * T; x < (tx + 1) * T && x < m->w; x += 2) hist[m->d[((size_t)y * m->w + x) * 4 + c]]++, n++;
				for(int i = 0; i < 256; i++) all[i] += hist[i];
				tot += n;
				while(v > 1 && (a += hist[v]) < n / 5) v--;
				bg[(ty * tw + tx) * 3 + c] = v;
			}
		for(glob[c] = 255; glob[c] > 1 && (acc += all[glob[c]]) < tot / 5; glob[c]--) {}
	}
	/* a dark picture on the page is no shadow */
	for(int i = 0; i < tw * th; i++) for(int c = 0; c < 3; c++) if(bg[i*3+c] < 0.45f * glob[c]) bg[i*3+c] = glob[c];
	for(int pass = 0; pass < 2; pass++) {
		for(int y = 0; y < th; y++) for(int x = 0; x < tw; x++) for(int c = 0; c < 3; c++) {
			float s = 0;
			int n = 0;
			for(int j = -1; j <= 1; j++) for(int i = -1; i <= 1; i++)
				if(y + j >= 0 && y + j < th && x + i >= 0 && x + i < tw) s += bg[((y+j)*tw+x+i)*3+c], n++;
			sm[(y*tw+x)*3+c] = s / n;
		}
		memcpy(bg, sm, (size_t)tw * th * 3 * sizeof *bg);
	}
	for(int y = 0; y < m->h; y++) {
		float gy = fmaxf(0, fminf(th - 1, (y + 0.5f) / T - 0.5f));
		int y0 = (int)gy, y1 = y0 + 1 < th ? y0 + 1 : y0;
		unsigned char *d = m->d + (size_t)y * m->w * 4;
		gy -= y0;
		for(int x = 0; x < m->w; x++, d += 4) {
			float gx = fmaxf(0, fminf(tw - 1, (x + 0.5f) / T - 0.5f)), v[3];
			int x0 = (int)gx, x1 = x0 + 1 < tw ? x0 + 1 : x0;
			gx -= x0;
			for(int c = 0; c < 3; c++) {
				float a = bg[(y0*tw+x0)*3+c] * (1 - gx) + bg[(y0*tw+x1)*3+c] * gx;
				float b = bg[(y1*tw+x0)*3+c] * (1 - gx) + bg[(y1*tw+x1)*3+c] * gx;
				/* white from 93 % of the paper on, black a little early */
				float t = d[c] / (a * (1 - gy) + b * gy);
				v[c] = (t - 0.08f) / (0.93f - 0.08f) * 255;
			}
			if(look == LOOK_GREY) v[0] = v[1] = v[2] = 0.114f * v[0] + 0.587f * v[1] + 0.299f * v[2];
			for(int c = 0; c < 3; c++) d[c] = v[c] < 0 ? 0 : v[c] > 255 ? 255 : (unsigned char)(v[c] + 0.5f);
		}
	}
	free(bg), free(sm);
}

/* ------------------------------------------------------------------ files */

struct err { struct jpeg_error_mgr m; jmp_buf j; };
static void on_err(j_common_ptr c) { longjmp(((struct err *)c->err)->j, 1); }

/* make, model and time, as cameras write them */
static size_t
exif(unsigned char *o, const char *model)
{
	static const char mk[] = "obscura";
	char dt[20];
	time_t t = time(NULL);
	size_t ml = strlen(model) + 1, off = 8 + 2 + 3 * 12 + 4, p = 6 + 8;
	const struct { int tag; size_t len; const char *s; } e[3] = { { 0x010f, sizeof mk, mk }, { 0x0110, ml, model }, { 0x0132, 20, dt } };
	strftime(dt, sizeof dt, "%Y:%m:%d %H:%M:%S", localtime(&t));
	memset(o, 0, 256);
	memcpy(o, "Exif\0\0II*\0\10\0\0\0", 14);
	o[p++] = 3, o[p++] = 0;
	for(int i = 0; i < 3; i++) {
		o[p] = e[i].tag & 255, o[p+1] = e[i].tag >> 8, o[p+2] = 2, o[p+4] = (unsigned char)e[i].len;
		o[p+8] = (unsigned char)off;                /* never four bytes or less */
		memcpy(o + 6 + off, e[i].s, e[i].len);
		off += e[i].len, p += 12;
	}
	return 6 + off;
}

int
jpeg_write(const char *path, const Img *m, int quality, int grey, double dpi, const char *model)
{
	struct jpeg_compress_struct c;
	struct err e;
	unsigned char *volatile row = malloc((size_t)m->w * 3);
	char tmp[4096];
	FILE *f;
	int ok;
	snprintf(tmp, sizeof tmp, "%s.part", path);
	if(!row || !(f = fopen(tmp, "wb"))) { free(row); return 0; }
	c.err = jpeg_std_error(&e.m);
	e.m.error_exit = on_err;
	if(setjmp(e.j)) { jpeg_destroy_compress(&c); fclose(f); unlink(tmp); free(row); return 0; }
	jpeg_create_compress(&c);
	jpeg_stdio_dest(&c, f);
	c.image_width = m->w, c.image_height = m->h;
	c.input_components = grey ? 1 : 3, c.in_color_space = grey ? JCS_GRAYSCALE : JCS_RGB;
	jpeg_set_defaults(&c);
	jpeg_set_quality(&c, quality, TRUE);
	c.optimize_coding = TRUE;
	if(!grey && quality >= 92) c.comp_info[0].h_samp_factor = c.comp_info[0].v_samp_factor = 1;
	c.density_unit = 1, c.X_density = c.Y_density = (UINT16)(dpi > 0 ? dpi + 0.5 : 72);
	jpeg_start_compress(&c, TRUE);
	if(model && strlen(model) < 100) {
		unsigned char x[256];
		jpeg_write_marker(&c, JPEG_APP0 + 1, x, (unsigned)exif(x, model));
	}
	while(c.next_scanline < c.image_height) {
		const unsigned char *s = m->d + (size_t)c.next_scanline * m->w * 4;
		JSAMPROW r = row;
		if(grey) for(int x = 0; x < m->w; x++) row[x] = s[x*4+1];
		else for(int x = 0; x < m->w; x++) row[x*3] = s[x*4+2], row[x*3+1] = s[x*4+1], row[x*3+2] = s[x*4];
		jpeg_write_scanlines(&c, &r, 1);
	}
	jpeg_finish_compress(&c);
	jpeg_destroy_compress(&c);
	free(row);
	ok = !fflush(f) && !ferror(f) && !fsync(fileno(f));
	ok = !fclose(f) && ok && !rename(tmp, path);
	if(!ok) { int k = errno; unlink(tmp); errno = k; }
	return ok;
}

int
jpeg_size(const char *path, int *w, int *h)
{
	struct jpeg_decompress_struct c;
	struct err e;
	FILE *f = fopen(path, "rb");
	int ok = 0;
	if(!f) return 0;
	c.err = jpeg_std_error(&e.m);
	e.m.error_exit = on_err;
	if(!setjmp(e.j)) {
		jpeg_create_decompress(&c);
		jpeg_stdio_src(&c, f);
		ok = jpeg_read_header(&c, TRUE) == JPEG_HEADER_OK;
		*w = c.image_width, *h = c.image_height;
	}
	jpeg_destroy_decompress(&c);
	fclose(f);
	return ok;
}

int
pdf_write(const char *path, char *const *jpegs, int n)
{
	const double a4 = 297 / 25.4 * 72;
	char tmp[4096];
	cairo_surface_t *pdf;
	cairo_t *cr;
	int ok = 1;
	snprintf(tmp, sizeof tmp, "%s.part", path);
	pdf = cairo_pdf_surface_create(tmp, 595, 842);
	cr = cairo_create(pdf);
	for(int i = 0; i < n && ok; i++) {
		int w, h;
		long len = 0;
		unsigned char *b = NULL;
		cairo_surface_t *s;
		double k;
		FILE *f;
		if(!jpeg_size(jpegs[i], &w, &h) || !(f = fopen(jpegs[i], "rb"))) { ok = 0; break; }
		if(!fseek(f, 0, SEEK_END) && (len = ftell(f)) > 0 && (b = malloc(len))) rewind(f), ok = fread(b, 1, len, f) == (size_t)len;
		else ok = 0;
		fclose(f);
		if(!ok) { free(b); break; }
		s = cairo_image_surface_create(CAIRO_FORMAT_RGB24, w, h);   /* only its size matters */
		if(cairo_surface_set_mime_data(s, CAIRO_MIME_TYPE_JPEG, b, len, free, b)) { free(b); ok = 0; }
		else {
			k = a4 / (w > h ? w : h);
			cairo_pdf_surface_set_size(pdf, w * k, h * k);
			cairo_save(cr);
			cairo_scale(cr, k, k);
			cairo_set_source_surface(cr, s, 0, 0);
			cairo_paint(cr);
			cairo_restore(cr);
			cairo_show_page(cr);
		}
		cairo_surface_destroy(s);
	}
	cairo_destroy(cr);
	cairo_surface_finish(pdf);
	ok = ok && n > 0 && cairo_surface_status(pdf) == CAIRO_STATUS_SUCCESS;
	cairo_surface_destroy(pdf);
	if(!ok || rename(tmp, path)) { unlink(tmp); return 0; }
	return 1;
}
