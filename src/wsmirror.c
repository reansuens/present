// wsmirror: show the windows of one workspace, live, in one fullscreen window.
//
// usage: wsmirror <screen_w> <screen_h> <screen_x> <screen_y> <monitor>
//        (logical size and position of the source monitor)
// SIGUSR1 shows or hides the mouse pointer.
//
// usage: wsmirror --pointer <output> <screen_w> <screen_h> <screen_x> <screen_y> <monitor>
//        draws only the pointer, as a clear layer on top of <output> (used over
//        wl-mirror, which cannot capture the pointer).
// stdin: an optional "screen <w> <h>" (size the windows are arranged for), then
//        "win <toplevel_id> <x> <y> <w> <h>" lines, bottom window first, then "end"
//
// Each window is captured through ext-image-copy-capture (this works while the
// window is on a hidden workspace) and shown as a subsurface, scaled by the
// compositor. Nothing is read or scaled on the CPU here.
#define _GNU_SOURCE
#include <errno.h>
#include <math.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/signalfd.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>
#include <wayland-client.h>
#include <wayland-cursor.h>
#include "capture-source.h"
#include "copy-capture.h"
#include "toplevel-list.h"
#include "viewporter.h"
#include "layer-shell.h"
#include "xdg-shell.h"

#define MAXWIN 32
#define MAXTOP 256
#define NBUF 3

struct win;
struct buf { struct wl_buffer *wl; int busy, w, h; struct win *owner; };
struct win {
	int used, seen;
	char id[64];
	int x, y, w, h;
	struct ext_image_capture_source_v1 *source;
	struct ext_image_copy_capture_session_v1 *session;
	struct ext_image_copy_capture_frame_v1 *frame;
	struct wl_surface *surface;
	struct wl_subsurface *sub;
	struct wp_viewport *vp;
	struct buf buf[NBUF];
	struct buf *capturing;
	int bw, bh;          // buffer size the session asks for
	uint32_t fmt;
	int have_fmt, ready; // ready = buffers allocated
	int shown_w, shown_h; // size of the buffer now on the surface
	int starting;         // new session, constraints not in yet
	double last;          // time of the last frame or session start
};
struct top { struct ext_foreign_toplevel_handle_v1 *handle; char id[64]; };

static struct wl_display *dpy;
static struct wl_compositor *compositor;
static struct wl_subcompositor *subcompositor;
static struct wl_shm *shm;
static struct xdg_wm_base *wm_base;
static struct wp_viewporter *viewporter;
static struct ext_foreign_toplevel_list_v1 *toplevel_list;
static struct ext_foreign_toplevel_image_capture_source_manager_v1 *source_mgr;
static struct ext_image_copy_capture_manager_v1 *copy_mgr;

static struct zwlr_layer_shell_v1 *layer_shell;
static const char *POINTER_OUTPUT;     // set in --pointer mode
static struct { struct wl_output *wl; char name[32]; } outputs[8];
static int noutputs;

static struct wl_surface *main_surface;
static struct wp_viewport *main_vp;
static struct wl_buffer *black;
static int W = 1920, H = 1080, LW, LH, mapped, running = 1;

static struct win wins[MAXWIN];
static struct top tops[MAXTOP];

// the pointer, drawn by us: capturing a window does not include it
static struct wl_surface *cursor_surface;
static struct wl_subsurface *cursor_sub;
static struct wl_buffer *cursor_buffer;
static int cursor_hot_x, cursor_hot_y;
static int MX, MY;            // position of the source monitor
static const char *MONITOR;   // and its name
static int pointer_on;        // toggled by SIGUSR1
static int shown_on_laptop;   // the laptop is looking at this workspace
static int pointer_drawn, pointer_x, pointer_y;

static void request_frame(struct win *w);

static double now(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec + t.tv_nsec * 1e-9;
}

static struct wl_buffer *shm_buffer(int w, int h, uint32_t fmt, const uint32_t *fill)
{
	int stride = w * 4, size = stride * h;
	int fd = memfd_create("wsmirror", MFD_CLOEXEC);
	if (fd < 0 || ftruncate(fd, size) < 0 || (fill && write(fd, fill, 4) != 4)) {
		perror("shm");
		exit(1);
	}
	struct wl_shm_pool *pool = wl_shm_create_pool(shm, fd, size);
	struct wl_buffer *b = wl_shm_pool_create_buffer(pool, 0, w, h, stride, fmt);
	wl_shm_pool_destroy(pool);
	close(fd);
	return b;
}

// place one window: crop to the screen, drop client shadows, scale to the output
static void layout(struct win *w)
{
	if (!w->shown_w)
		return;
	double s = fmin((double)W / LW, (double)H / LH);
	double ox = (W - LW * s) / 2, oy = (H - LH * s) / 2;
	int x0 = w->x > 0 ? w->x : 0, y0 = w->y > 0 ? w->y : 0;
	int x1 = w->x + w->w < LW ? w->x + w->w : LW;
	int y1 = w->y + w->h < LH ? w->y + w->h : LH;
	if (x1 <= x0 || y1 <= y0 || w->w <= 0 || w->h <= 0) {
		wl_subsurface_set_position(w->sub, -30000, -30000); // off screen
		return;
	}
	int k = (w->shown_w + w->w / 2) / w->w;
	if (k < 1)
		k = 1;
	int padx = (w->shown_w - k * w->w) / 2, pady = (w->shown_h - k * w->h) / 2;
	if (padx < 0)
		padx = 0;
	if (pady < 0)
		pady = 0;
	int sx = padx + (x0 - w->x) * k, sy = pady + (y0 - w->y) * k;
	int sw = (x1 - x0) * k, sh = (y1 - y0) * k;
	// the source rectangle must stay inside the buffer (protocol error otherwise)
	if (sx > w->shown_w - 1)
		sx = w->shown_w - 1;
	if (sy > w->shown_h - 1)
		sy = w->shown_h - 1;
	if (sw > w->shown_w - sx)
		sw = w->shown_w - sx;
	if (sh > w->shown_h - sy)
		sh = w->shown_h - sy;
	int dx = lround(ox + x0 * s), dy = lround(oy + y0 * s);
	int dw = lround(ox + x1 * s) - dx, dh = lround(oy + y1 * s) - dy;
	if (dw < 1 || dh < 1)
		return;
	wp_viewport_set_source(w->vp, wl_fixed_from_int(sx), wl_fixed_from_int(sy),
			       wl_fixed_from_int(sw), wl_fixed_from_int(sh));
	wp_viewport_set_destination(w->vp, dw, dh);
	wl_subsurface_set_position(w->sub, dx, dy);
}

// ---- capture -------------------------------------------------------------

static void buffer_release(void *data, struct wl_buffer *wl)
{
	struct buf *b = data;
	b->busy = 0;
	if (b->owner && b->owner->used && !b->owner->frame)
		request_frame(b->owner);
}
static const struct wl_buffer_listener buffer_listener = { buffer_release };

static void drop_buffers(struct win *w)
{
	if (w->frame) {
		ext_image_copy_capture_frame_v1_destroy(w->frame);
		w->frame = NULL;
		w->capturing = NULL;
	}
	for (int i = 0; i < NBUF; i++) {
		if (w->buf[i].wl)
			wl_buffer_destroy(w->buf[i].wl);
		memset(&w->buf[i], 0, sizeof w->buf[i]);
	}
	w->ready = 0;
}

static void frame_transform(void *d, struct ext_image_copy_capture_frame_v1 *f, uint32_t t) {}
static void frame_damage(void *d, struct ext_image_copy_capture_frame_v1 *f,
			 int32_t x, int32_t y, int32_t w, int32_t h) {}
static void frame_time(void *d, struct ext_image_copy_capture_frame_v1 *f,
		       uint32_t hi, uint32_t lo, uint32_t ns) {}
static void frame_ready(void *data, struct ext_image_copy_capture_frame_v1 *f)
{
	struct win *w = data;
	struct buf *b = w->capturing;
	ext_image_copy_capture_frame_v1_destroy(f);
	w->frame = NULL;
	w->capturing = NULL;
	if (!b)
		return;
	w->last = now();
	b->busy = 1;
	w->shown_w = b->w;
	w->shown_h = b->h;
	wl_surface_attach(w->surface, b->wl, 0, 0);
	wl_surface_damage_buffer(w->surface, 0, 0, b->w, b->h);
	layout(w);
	wl_surface_commit(w->surface);
	wl_surface_commit(main_surface); // applies the subsurface position
	if (getenv("WSMIRROR_DEBUG"))
		fprintf(stderr, "frame %.8s %dx%d\n", w->id, b->w, b->h);
	request_frame(w);
}
static void frame_failed(void *data, struct ext_image_copy_capture_frame_v1 *f, uint32_t why)
{
	struct win *w = data; // tried again on the next window list update
	ext_image_copy_capture_frame_v1_destroy(f);
	w->frame = NULL;
	w->capturing = NULL;
}
static const struct ext_image_copy_capture_frame_v1_listener frame_listener = {
	frame_transform, frame_damage, frame_time, frame_ready, frame_failed
};

static void request_frame(struct win *w)
{
	if (!w->ready || w->frame || w->starting)
		return;
	for (int i = 0; i < NBUF; i++) {
		struct buf *b = &w->buf[i];
		if (b->busy)
			continue;
		w->capturing = b;
		w->frame = ext_image_copy_capture_session_v1_create_frame(w->session);
		ext_image_copy_capture_frame_v1_add_listener(w->frame, &frame_listener, w);
		ext_image_copy_capture_frame_v1_attach_buffer(w->frame, b->wl);
		ext_image_copy_capture_frame_v1_damage_buffer(w->frame, 0, 0, b->w, b->h);
		ext_image_copy_capture_frame_v1_capture(w->frame);
		return;
	}
}

static void session_size(void *data, struct ext_image_copy_capture_session_v1 *s,
			 uint32_t width, uint32_t height)
{
	struct win *w = data;
	w->bw = width;
	w->bh = height;
	w->have_fmt = 0; // a new set of constraints follows
}
static void session_format(void *data, struct ext_image_copy_capture_session_v1 *s, uint32_t f)
{
	struct win *w = data;
	int alpha = f == WL_SHM_FORMAT_ARGB8888 || f == WL_SHM_FORMAT_ABGR8888;
	int opaque = f == WL_SHM_FORMAT_XRGB8888 || f == WL_SHM_FORMAT_XBGR8888;
	if (alpha || (opaque && !w->have_fmt)) {
		w->fmt = f;
		w->have_fmt = 1;
	}
}
static void session_dev(void *d, struct ext_image_copy_capture_session_v1 *s, struct wl_array *a) {}
static void session_dmabuf(void *d, struct ext_image_copy_capture_session_v1 *s,
			   uint32_t f, struct wl_array *m) {}
static void session_done(void *data, struct ext_image_copy_capture_session_v1 *s)
{
	struct win *w = data;
	if (!w->have_fmt || w->bw <= 0 || w->bh <= 0)
		return;
	w->starting = 0;
	if (w->ready && w->buf[0].w == w->bw && w->buf[0].h == w->bh) {
		request_frame(w);
		return;
	}
	drop_buffers(w);
	for (int i = 0; i < NBUF; i++) {
		struct buf *b = &w->buf[i];
		b->wl = shm_buffer(w->bw, w->bh, w->fmt, NULL);
		b->w = w->bw;
		b->h = w->bh;
		b->owner = w;
		wl_buffer_add_listener(b->wl, &buffer_listener, b);
	}
	w->ready = 1;
	request_frame(w);
}
static void destroy_win(struct win *w);
static void session_stopped(void *data, struct ext_image_copy_capture_session_v1 *s)
{
	destroy_win(data);
}
static const struct ext_image_copy_capture_session_v1_listener session_listener = {
	session_size, session_format, session_dev, session_dmabuf, session_done, session_stopped
};

static void start_session(struct win *w)
{
	w->session = ext_image_copy_capture_manager_v1_create_session(copy_mgr, w->source, 0);
	ext_image_copy_capture_session_v1_add_listener(w->session, &session_listener, w);
	w->starting = 1;
	w->last = now();
}

// The compositor only tells a hidden window to draw its next frame when
// something already changed, so an animation on a hidden workspace can stall
// forever. A new capture session wakes it, after which it runs by itself.
static void wake(struct win *w)
{
	if (now() - w->last < 0.3)
		return;
	if (w->frame) {
		ext_image_copy_capture_frame_v1_destroy(w->frame);
		w->frame = NULL;
		w->capturing = NULL;
	}
	ext_image_copy_capture_session_v1_destroy(w->session);
	start_session(w);
}

static struct win *create_win(const char *id)
{
	struct top *t = NULL;
	for (int i = 0; i < MAXTOP; i++)
		if (tops[i].handle && !strcmp(tops[i].id, id))
			t = &tops[i];
	if (!t)
		return NULL; // not announced yet, the next update tries again
	for (int i = 0; i < MAXWIN; i++) {
		struct win *w = &wins[i];
		if (w->used)
			continue;
		memset(w, 0, sizeof *w);
		w->used = 1;
		snprintf(w->id, sizeof w->id, "%.63s", id);
		w->surface = wl_compositor_create_surface(compositor);
		w->sub = wl_subcompositor_get_subsurface(subcompositor, w->surface, main_surface);
		wl_subsurface_set_desync(w->sub);
		w->vp = wp_viewporter_get_viewport(viewporter, w->surface);
		w->source = ext_foreign_toplevel_image_capture_source_manager_v1_create_source(
			source_mgr, t->handle);
		start_session(w);
		return w;
	}
	return NULL;
}

static void destroy_win(struct win *w)
{
	if (!w->used)
		return;
	drop_buffers(w);
	wp_viewport_destroy(w->vp);
	wl_subsurface_destroy(w->sub);
	wl_surface_destroy(w->surface);
	ext_image_copy_capture_session_v1_destroy(w->session);
	ext_image_capture_source_v1_destroy(w->source);
	w->used = 0;
	wl_surface_commit(main_surface);
}

// ---- pointer -------------------------------------------------------------

// ask mango where the mouse is; one question per connection
static int cursor_position(double *x, double *y, char *mon, size_t monlen)
{
	const char *path = getenv("MANGO_INSTANCE_SIGNATURE");
	struct sockaddr_un a = { .sun_family = AF_UNIX };
	if (!path)
		return 0;
	snprintf(a.sun_path, sizeof a.sun_path, "%s", path);
	int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
	if (fd < 0)
		return 0;
	char r[512];
	ssize_t n = -1;
	if (connect(fd, (struct sockaddr *)&a, sizeof a) == 0 &&
	    send(fd, "get cursorpos\n", 14, MSG_NOSIGNAL) == 14)
		n = recv(fd, r, sizeof r - 1, 0);
	close(fd);
	if (n <= 0)
		return 0;
	r[n] = 0;
	char *px = strstr(r, "\"x\":"), *py = strstr(r, "\"y\":"), *pm = strstr(r, "\"monitor\":\"");
	if (!px || !py || !pm)
		return 0;
	*x = atof(px + 4);
	*y = atof(py + 4);
	pm += 11;
	snprintf(mon, monlen, "%.*s", (int)strcspn(pm, "\""), pm);
	return 1;
}

// show, move or hide the pointer. It is only shown while the laptop is on the
// streamed workspace, so nothing done elsewhere reaches the second screen.
static void update_pointer(void)
{
	double cx, cy;
	char mon[64];
	int want = pointer_on && shown_on_laptop && cursor_buffer && mapped &&
		   cursor_position(&cx, &cy, mon, sizeof mon) && !strcmp(mon, MONITOR);
	if (!want) {
		if (!pointer_drawn)
			return;
		pointer_drawn = 0;
		wl_surface_attach(cursor_surface, NULL, 0, 0);
		wl_surface_commit(cursor_surface);
		wl_surface_commit(main_surface);
		return;
	}
	double s = fmin((double)W / LW, (double)H / LH);
	int x = lround((W - LW * s) / 2 + (cx - MX) * s) - cursor_hot_x;
	int y = lround((H - LH * s) / 2 + (cy - MY) * s) - cursor_hot_y;
	if (pointer_drawn && x == pointer_x && y == pointer_y)
		return;
	wl_subsurface_set_position(cursor_sub, x, y);
	if (!pointer_drawn) {
		wl_surface_attach(cursor_surface, cursor_buffer, 0, 0);
		wl_surface_damage_buffer(cursor_surface, 0, 0, INT32_MAX, INT32_MAX);
	}
	wl_surface_commit(cursor_surface);
	wl_surface_commit(main_surface);
	pointer_drawn = 1;
	pointer_x = x;
	pointer_y = y;
}

static void load_pointer(void)
{
	struct wl_cursor_theme *theme = wl_cursor_theme_load(getenv("XCURSOR_THEME"), 32, shm);
	struct wl_cursor *c = theme ? wl_cursor_theme_get_cursor(theme, "left_ptr") : NULL;
	if (theme && !c)
		c = wl_cursor_theme_get_cursor(theme, "default");
	if (!c) {
		fprintf(stderr, "wsmirror: no cursor theme, the pointer cannot be shown\n");
		return;
	}
	cursor_buffer = wl_cursor_image_get_buffer(c->images[0]);
	cursor_hot_x = c->images[0]->hotspot_x;
	cursor_hot_y = c->images[0]->hotspot_y;
	cursor_surface = wl_compositor_create_surface(compositor);
	cursor_sub = wl_subcompositor_get_subsurface(subcompositor, cursor_surface, main_surface);
	wl_subsurface_set_desync(cursor_sub);
}

// ---- window list from stdin ----------------------------------------------

struct want { char id[64]; int x, y, w, h; };

static void apply(const struct want *want, int n)
{
	struct wl_surface *below = main_surface;
	for (int i = 0; i < MAXWIN; i++)
		wins[i].seen = 0;
	for (int i = 0; i < n; i++) {
		struct win *w = NULL;
		for (int j = 0; j < MAXWIN; j++)
			if (wins[j].used && !strcmp(wins[j].id, want[i].id))
				w = &wins[j];
		if (!w)
			w = create_win(want[i].id);
		if (!w)
			continue;
		w->seen = 1;
		w->x = want[i].x;
		w->y = want[i].y;
		w->w = want[i].w;
		w->h = want[i].h;
		wl_subsurface_place_above(w->sub, below);
		below = w->surface;
		layout(w);
		wl_surface_commit(w->surface);
		wake(w);
		request_frame(w);
	}
	for (int i = 0; i < MAXWIN; i++)
		if (wins[i].used && !wins[i].seen)
			destroy_win(&wins[i]);
	if (cursor_sub)
		wl_subsurface_place_above(cursor_sub, below); // on top of the windows
	wl_surface_commit(main_surface);
}

static int read_list(void)
{
	static char line[4096];
	static size_t len;
	static struct want want[MAXWIN];
	static int n;
	ssize_t got = read(0, line + len, sizeof line - len - 1);
	if (got <= 0)
		return got < 0 && errno == EINTR;
	len += got;
	line[len] = 0;
	char *p = line, *nl;
	while ((nl = strchr(p, '\n'))) {
		*nl = 0;
		struct want *w = &want[n];
		int sw, sh;
		if (sscanf(p, "shown %d", &sw) == 1) {
			shown_on_laptop = sw;
		} else if (sscanf(p, "screen %d %d", &sw, &sh) == 2 && sw > 0 && sh > 0) {
			LW = sw;
			LH = sh;
		} else if (n < MAXWIN && sscanf(p, "win %63s %d %d %d %d", w->id, &w->x, &w->y, &w->w, &w->h) == 5) {
			n++;
		} else if (!strcmp(p, "end")) {
			if (mapped)
				apply(want, n);
			n = 0;
		}
		p = nl + 1;
	}
	len -= p - line;
	memmove(line, p, len);
	if (len >= sizeof line - 1)
		len = 0;
	return 1;
}

// ---- toplevel list and our own window ------------------------------------

static void out_geometry(void *d, struct wl_output *o, int32_t x, int32_t y, int32_t pw, int32_t ph,
			 int32_t sub, const char *mk, const char *md, int32_t tr) {}
static void out_mode(void *d, struct wl_output *o, uint32_t f, int32_t w, int32_t h, int32_t r) {}
static void out_done(void *d, struct wl_output *o) {}
static void out_scale(void *d, struct wl_output *o, int32_t f) {}
static void out_name(void *data, struct wl_output *o, const char *name)
{
	snprintf(data, sizeof outputs[0].name, "%s", name);
}
static void out_desc(void *d, struct wl_output *o, const char *s) {}
static const struct wl_output_listener output_listener = {
	out_geometry, out_mode, out_done, out_scale, out_name, out_desc
};

// --pointer mode: a see-through layer above everything on the output
static void layer_configure(void *d, struct zwlr_layer_surface_v1 *ls, uint32_t serial,
			    uint32_t w, uint32_t h)
{
	zwlr_layer_surface_v1_ack_configure(ls, serial);
	if (w && h) {
		W = w;
		H = h;
	}
	wl_surface_attach(main_surface, black, 0, 0);
	wl_surface_damage_buffer(main_surface, 0, 0, 1, 1);
	wp_viewport_set_destination(main_vp, W, H);
	wl_surface_commit(main_surface);
	mapped = 1;
}
static void layer_closed(void *d, struct zwlr_layer_surface_v1 *ls) { running = 0; }
static const struct zwlr_layer_surface_v1_listener layer_listener = { layer_configure, layer_closed };

static int make_pointer_layer(void)
{
	struct wl_output *out = NULL;
	for (int i = 0; i < noutputs; i++)
		if (!strcmp(outputs[i].name, POINTER_OUTPUT))
			out = outputs[i].wl;
	if (!layer_shell || !out) {
		fprintf(stderr, "wsmirror: no layer on output %s\n", POINTER_OUTPUT);
		return 0;
	}
	struct zwlr_layer_surface_v1 *ls = zwlr_layer_shell_v1_get_layer_surface(
		layer_shell, main_surface, out, 3 /* overlay */, "present-pointer");
	zwlr_layer_surface_v1_add_listener(ls, &layer_listener, NULL);
	zwlr_layer_surface_v1_set_anchor(ls, 15); // all four edges
	zwlr_layer_surface_v1_set_exclusive_zone(ls, -1);
	struct wl_region *none = wl_compositor_create_region(compositor);
	wl_surface_set_input_region(main_surface, none); // clicks go through
	wl_region_destroy(none);
	return 1;
}

static void tl_closed(void *data, struct ext_foreign_toplevel_handle_v1 *h)
{
	struct top *t = data;
	ext_foreign_toplevel_handle_v1_destroy(h);
	t->handle = NULL;
}
static void tl_done(void *d, struct ext_foreign_toplevel_handle_v1 *h) {}
static void tl_str(void *d, struct ext_foreign_toplevel_handle_v1 *h, const char *s) {}
static void tl_id(void *data, struct ext_foreign_toplevel_handle_v1 *h, const char *id)
{
	struct top *t = data;
	snprintf(t->id, sizeof t->id, "%s", id);
}
static const struct ext_foreign_toplevel_handle_v1_listener handle_listener = {
	.closed = tl_closed, .done = tl_done, .title = tl_str, .app_id = tl_str, .identifier = tl_id
};
static void list_toplevel(void *d, struct ext_foreign_toplevel_list_v1 *l,
			  struct ext_foreign_toplevel_handle_v1 *h)
{
	for (int i = 0; i < MAXTOP; i++) {
		if (tops[i].handle)
			continue;
		tops[i].handle = h;
		tops[i].id[0] = 0;
		ext_foreign_toplevel_handle_v1_add_listener(h, &handle_listener, &tops[i]);
		return;
	}
	ext_foreign_toplevel_handle_v1_destroy(h);
}
static void list_finished(void *d, struct ext_foreign_toplevel_list_v1 *l) {}
static const struct ext_foreign_toplevel_list_v1_listener list_listener = { list_toplevel, list_finished };

static void ping(void *d, struct xdg_wm_base *b, uint32_t serial) { xdg_wm_base_pong(b, serial); }
static const struct xdg_wm_base_listener wm_listener = { ping };

static void surface_configure(void *d, struct xdg_surface *xs, uint32_t serial)
{
	xdg_surface_ack_configure(xs, serial);
	wl_surface_attach(main_surface, black, 0, 0);
	wl_surface_damage_buffer(main_surface, 0, 0, 1, 1);
	wp_viewport_set_destination(main_vp, W, H);
	mapped = 1;
	for (int i = 0; i < MAXWIN; i++)
		if (wins[i].used) {
			layout(&wins[i]);
			wl_surface_commit(wins[i].surface);
		}
	wl_surface_commit(main_surface);
}
static const struct xdg_surface_listener xdg_surface_listener = { surface_configure };

static void top_configure(void *d, struct xdg_toplevel *t, int32_t w, int32_t h, struct wl_array *s)
{
	if (w > 0 && h > 0) {
		W = w;
		H = h;
	}
}
static void top_close(void *d, struct xdg_toplevel *t) { running = 0; }
static void top_bounds(void *d, struct xdg_toplevel *t, int32_t w, int32_t h) {}
static void top_caps(void *d, struct xdg_toplevel *t, struct wl_array *c) {}
static const struct xdg_toplevel_listener toplevel_listener = {
	top_configure, top_close, top_bounds, top_caps
};

static void global(void *d, struct wl_registry *r, uint32_t name, const char *iface, uint32_t ver)
{
#define BIND(var, type, v) \
	if (!strcmp(iface, type##_interface.name)) \
		var = wl_registry_bind(r, name, &type##_interface, v)
	BIND(compositor, wl_compositor, 4);
	BIND(subcompositor, wl_subcompositor, 1);
	BIND(shm, wl_shm, 1);
	BIND(wm_base, xdg_wm_base, 1);
	BIND(viewporter, wp_viewporter, 1);
	BIND(toplevel_list, ext_foreign_toplevel_list_v1, 1);
	BIND(source_mgr, ext_foreign_toplevel_image_capture_source_manager_v1, 1);
	BIND(copy_mgr, ext_image_copy_capture_manager_v1, 1);
	BIND(layer_shell, zwlr_layer_shell_v1, 1);
	if (!strcmp(iface, wl_output_interface.name) && ver >= 4 && noutputs < 8) {
		outputs[noutputs].wl = wl_registry_bind(r, name, &wl_output_interface, 4);
		wl_output_add_listener(outputs[noutputs].wl, &output_listener, outputs[noutputs].name);
		noutputs++;
	}
}
static void global_remove(void *d, struct wl_registry *r, uint32_t name) {}
static const struct wl_registry_listener registry_listener = { global, global_remove };

int main(int argc, char **argv)
{
	if (argc == 8 && !strcmp(argv[1], "--pointer")) {
		POINTER_OUTPUT = argv[2];
		argv += 2;
		argc -= 2;
		shown_on_laptop = 1; // the whole screen is mirrored
	}
	if (argc != 6 || (LW = atoi(argv[1])) <= 0 || (LH = atoi(argv[2])) <= 0) {
		fprintf(stderr, "usage: wsmirror <screen_w> <screen_h> <screen_x> <screen_y> <monitor>\n");
		return 2;
	}
	MX = atoi(argv[3]);
	MY = atoi(argv[4]);
	MONITOR = argv[5];
	// SIGUSR1 (the pointer toggle) is read in the main loop
	sigset_t usr1;
	sigemptyset(&usr1);
	sigaddset(&usr1, SIGUSR1);
	sigprocmask(SIG_BLOCK, &usr1, NULL);
	int sigfd = signalfd(-1, &usr1, SFD_CLOEXEC);
	if (!(dpy = wl_display_connect(NULL))) {
		fprintf(stderr, "wsmirror: no wayland display\n");
		return 1;
	}
	struct wl_registry *reg = wl_display_get_registry(dpy);
	wl_registry_add_listener(reg, &registry_listener, NULL);
	wl_display_roundtrip(dpy);
	if (!compositor || !subcompositor || !shm || !wm_base || !viewporter || !toplevel_list ||
	    !source_mgr || !copy_mgr) {
		fprintf(stderr, "wsmirror: the compositor lacks window capture\n");
		return 1;
	}
	// listen before the next roundtrip, or the windows already open are lost
	ext_foreign_toplevel_list_v1_add_listener(toplevel_list, &list_listener, NULL);
	wl_display_roundtrip(dpy); // also brings the output names
	xdg_wm_base_add_listener(wm_base, &wm_listener, NULL);

	// the background: black, or see-through when only the pointer is drawn
	uint32_t px = POINTER_OUTPUT ? 0 : 0xff000000;
	black = shm_buffer(1, 1, POINTER_OUTPUT ? WL_SHM_FORMAT_ARGB8888 : WL_SHM_FORMAT_XRGB8888, &px);
	main_surface = wl_compositor_create_surface(compositor);
	main_vp = wp_viewporter_get_viewport(viewporter, main_surface);
	if (POINTER_OUTPUT) {
		if (!make_pointer_layer())
			return 1;
	} else {
		struct xdg_surface *xs = xdg_wm_base_get_xdg_surface(wm_base, main_surface);
		xdg_surface_add_listener(xs, &xdg_surface_listener, NULL);
		struct xdg_toplevel *top = xdg_surface_get_toplevel(xs);
		xdg_toplevel_add_listener(top, &toplevel_listener, NULL);
		xdg_toplevel_set_app_id(top, "wsmirror");
		xdg_toplevel_set_title(top, "wsmirror");
	}
	wl_surface_commit(main_surface);
	wl_display_roundtrip(dpy);
	wl_display_roundtrip(dpy);
	load_pointer();

	while (running) {
		while (wl_display_prepare_read(dpy) != 0)
			wl_display_dispatch_pending(dpy);
		wl_display_flush(dpy);
		struct pollfd p[3] = { { wl_display_get_fd(dpy), POLLIN, 0 },
				       { POINTER_OUTPUT ? -1 : 0, POLLIN, 0 }, // no window list then
				       { sigfd, POLLIN, 0 } };
		// follow the mouse at 60 a second, but only while the pointer can show
		if (poll(p, 3, pointer_on && shown_on_laptop ? 16 : -1) < 0) {
			wl_display_cancel_read(dpy);
			if (errno == EINTR)
				continue;
			break;
		}
		if (p[0].revents & POLLIN)
			wl_display_read_events(dpy);
		else
			wl_display_cancel_read(dpy);
		if (wl_display_dispatch_pending(dpy) < 0 || (p[0].revents & (POLLERR | POLLHUP)))
			break;
		if (p[1].revents && !read_list())
			break;
		if (p[2].revents & POLLIN) {
			struct signalfd_siginfo si;
			if (read(sigfd, &si, sizeof si) == sizeof si) {
				pointer_on = !pointer_on;
				if (getenv("WSMIRROR_DEBUG"))
					fprintf(stderr, "pointer %s\n", pointer_on ? "on" : "off");
			}
		}
		if (cursor_sub)
			update_pointer();
	}
	return 0;
}
