/* SPDX-License-Identifier: MIT */
#include "effects.h"
#include <dlfcn.h>
#include <errno.h>
#include <pthread.h>
#include <semaphore.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#ifndef CDN_BACKEND_DIR
#define CDN_BACKEND_DIR "/usr/lib/aurora-camera-denoise"
#endif
#define QUEUE 4u
struct slot { uint8_t *data; uint64_t pts, seq, enqueued; };
struct queue { _Atomic unsigned read, write; struct slot slots[QUEUE]; };
struct cdn_effects {
	struct ce_config cfg;
	const struct ce_ops *ops;
	/* Framing after a background backend: second stage, its own config. */
	struct ce_config frame_cfg;
	const struct ce_ops *frame_ops;
	uint8_t *tmp;
	size_t bytes;
	struct queue input, output;
	pthread_t worker;
	sem_t wake;
	_Atomic unsigned stop;
	void (*ready)(void *);
	void *ready_data;
	/* Changes of the view (framing and zoom) while running */
	struct ce_config given;          /* as the caller asked for it */
	const struct ce_view_ops *view;  /* of the framing plugin, if it has them */
	pthread_mutex_t view_lock;
	struct ce_config view_cfg;       /* under view_lock */
	_Atomic unsigned view_changed, view_whole;
};
static uint64_t now_ns(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return (uint64_t)t.tv_sec * 1000000000u + (uint64_t)t.tv_nsec;
}
struct plugin { const char *file; void *library; const struct ce_ops *ops; const struct ce_view_ops *view; };
static const struct ce_ops *load_one(struct plugin *p)
{
	const struct ce_ops *(*entry)(void);
	char path[4096];
	if (p->ops) return p->ops;
	if (!p->library) {
		/* Same directory override as the denoise backends (backend.c), for tests. */
		const char *dir = getenv("CDN_BACKEND_DIR");
		if (!dir || !*dir) dir = CDN_BACKEND_DIR;
		if (snprintf(path, sizeof(path), "%s/%s", dir, p->file) >= (int)sizeof(path)) return NULL;
		p->library = dlopen(path, RTLD_NOW | RTLD_LOCAL | RTLD_NODELETE);
	}
	if (!p->library) { fprintf(stderr, "camera-effects: %s\n", dlerror()); return NULL; }
	*(void **)(&entry) = dlsym(p->library, CE_ENTRY);
	p->ops = entry ? entry() : NULL;
	if (!p->ops || p->ops->abi != CE_ABI || !p->ops->create || !p->ops->process || !p->ops->destroy) {
		fprintf(stderr, "camera-effects: incompatible plugin %s\n", p->file);
		p->ops = NULL;
	}
	const struct ce_view_ops *(*view)(void);
	*(void **)(&view) = p->ops ? dlsym(p->library, CE_VIEW_ENTRY) : NULL;
	p->view = view ? view() : NULL;
	if (p->view && (p->view->abi != CE_ABI || !p->view->set || !p->view->whole)) p->view = NULL;
	return p->ops;
}
/* The companion model backend does background effects; the project's own
 * framing plugin does framing. The backend's ABI says nothing about framing,
 * so framing is always the framing plugin's: alone for framing-only streams,
 * as a second stage after the backend when both are asked for. Both are
 * loaded only on the main loop; keep the Python interpreter DSO resident. */
static struct plugin backend = { "libaurora-camera-effects.so", NULL, NULL, NULL };
static struct plugin framing = { "libaurora-camera-framing.so", NULL, NULL, NULL };
int cdn_effects_framing_available(void)
{
	return load_one(&framing) != NULL;
}
static struct cdn_frame frame(struct cdn_effects *s, uint8_t *data)
{
	return (struct cdn_frame) { data, data+(size_t)s->cfg.width*s->cfg.height,
		(int)s->cfg.width, (int)s->cfg.height, (int)s->cfg.width, (int)s->cfg.width };
}
static void *work(void *opaque)
{
	struct cdn_effects *s = opaque;
	void *state = s->ops->create(&s->cfg);
	void *frame_state = s->frame_ops ? s->frame_ops->create(&s->frame_cfg) : NULL;
	uint64_t last_pts = 0;
	int reported = 0;
	if (!state) fprintf(stderr, "camera-effects: model initialization failed; frames pass through\n");
	if (s->frame_ops && !frame_state) fprintf(stderr, "camera-effects: framing initialization failed; no framing\n");
	while (!atomic_load_explicit(&s->stop, memory_order_acquire)) {
		while (sem_wait(&s->wake) && errno == EINTR) {}
		if (atomic_load_explicit(&s->stop, memory_order_acquire)) break;
		unsigned r = atomic_load_explicit(&s->input.read, memory_order_relaxed);
		unsigned w = atomic_load_explicit(&s->input.write, memory_order_acquire);
		if (r == w) continue;
		/* Process the newest queued frame. A worker slower than the camera
		 * otherwise works through a full FIFO and every result is older than
		 * the freshness limit when it completes, so nothing is ever output. */
		if (w - r > 1) {
			r = w - 1;
			atomic_store_explicit(&s->input.read, r, memory_order_release);
		}
		struct slot *in = &s->input.slots[r % QUEUE];
		unsigned ow = atomic_load_explicit(&s->output.write, memory_order_relaxed);
		unsigned or = atomic_load_explicit(&s->output.read, memory_order_acquire);
		if (ow - or < QUEUE) {
			struct slot *out = &s->output.slots[ow % QUEUE];
			int jump = last_pts && (in->pts <= last_pts || in->pts-last_pts > 1000000000u);
			if (state && s->ops->reset && jump)
				s->ops->reset(state);
			if (frame_state && s->frame_ops->reset && jump)
				s->frame_ops->reset(frame_state);
			void **view_state = s->frame_ops ? &frame_state : &state;
			if (s->view && atomic_exchange_explicit(&s->view_changed, 0, memory_order_acquire)) {
				pthread_mutex_lock(&s->view_lock);
				struct ce_config view_cfg = s->view_cfg;
				pthread_mutex_unlock(&s->view_lock);
				if (!*view_state) /* failed with the controls before; these may work */
					*view_state = (s->frame_ops ? s->frame_ops : s->ops)->create(&view_cfg);
				else if (s->view->set(*view_state, &view_cfg))
					fprintf(stderr, "camera-effects: new framing or zoom failed; the view stays\n");
			}
			uint8_t *first = frame_state ? s->tmp : out->data;
			int rc = state ? s->ops->process(state, in->data, first, in->pts) : -EIO;
			if (rc) {
				memcpy(first, in->data, s->bytes);
				if (!reported++) fprintf(stderr, "camera-effects: inference failed (%d); frame passed through\n", rc);
			}
			if (frame_state && s->frame_ops->process(frame_state, first, out->data, in->pts)) {
				memcpy(out->data, first, s->bytes);
				if (!reported++) fprintf(stderr, "camera-effects: framing failed; frame not framed\n");
			}
			if (s->view)
				atomic_store_explicit(&s->view_whole, !*view_state || s->view->whole(*view_state),
						      memory_order_relaxed);
			out->pts = in->pts; out->seq = in->seq; out->enqueued = in->enqueued;
			last_pts = in->pts;
			atomic_store_explicit(&s->output.write, ow + 1, memory_order_release);
		}
		atomic_store_explicit(&s->input.read, r + 1, memory_order_release);
		/* Also when the output queue was full, so the caller empties it. */
		if (s->ready) s->ready(s->ready_data);
	}
	if (state) s->ops->destroy(state);
	if (frame_state) s->frame_ops->destroy(frame_state);
	return NULL;
}
static struct cdn_effects *start(const struct ce_config *cfg, const struct ce_ops *ops, int glide)
{
	if (!cfg || cfg->abi != CE_ABI || cfg->width < 2 || cfg->height < 2 ||
		cfg->width > CDN_MAX_FRAME_DIM || cfg->height > CDN_MAX_FRAME_DIM ||
		((cfg->width | cfg->height) & 1)) return NULL;
	const struct ce_ops *frame_ops = NULL;
	const struct ce_view_ops *view = NULL;
	int framing_alone = 0;
	if (!ops) {
		if (cfg->background) {
			ops = load_one(&backend);
			if (cdn_effects_crop(cfg)) {
				const struct ce_ops *f = load_one(&framing);
				/* Without the backend the framing plugin frames only. */
				if (ops) frame_ops = f; else { ops = f; framing_alone = 1; }
			}
		} else if (cdn_effects_crop(cfg)) {
			ops = load_one(&framing);
		}
		if (cdn_effects_crop(cfg)) view = framing.view;
	}
	if (glide && !view) return NULL;
	if (!ops || ops->abi != CE_ABI || !ops->create || !ops->process || !ops->destroy) return NULL;
	struct cdn_effects *s = calloc(1, sizeof(*s));
	if (!s) return NULL;
	s->cfg = s->given = *cfg; s->ops = ops; s->view = view;
	s->bytes = (size_t)cfg->width * cfg->height * 3 / 2;
	if (framing_alone) {
		s->cfg.background = 0;           /* no backend: frame only */
		s->cfg.replacement[0] = 0;
	}
	if (frame_ops) {
		s->frame_ops = frame_ops;
		s->cfg.framing = 0;              /* the backend does the background */
		s->cfg.zoom = 0;
		s->frame_cfg = *cfg;
		s->frame_cfg.background = 0;     /* the framing plugin frames */
		s->frame_cfg.replacement[0] = 0;
		if (!(s->tmp = malloc(s->bytes))) { free(s); return NULL; }
	}
	atomic_init(&s->view_changed, 0); atomic_init(&s->view_whole, 0);
	if (glide) {
		struct ce_config *first = s->frame_ops ? &s->frame_cfg : &s->cfg;
		s->view_cfg = *first;
		first->framing = 0;
		first->zoom = 0;
		atomic_init(&s->view_changed, 1);
	}
	atomic_init(&s->stop, 0);
	atomic_init(&s->input.read, 0); atomic_init(&s->input.write, 0);
	atomic_init(&s->output.read, 0); atomic_init(&s->output.write, 0);
	if (!atomic_is_lock_free(&s->input.write)) goto fail;
	for (unsigned i = 0; i < QUEUE; i++) {
		s->input.slots[i].data = malloc(s->bytes);
		s->output.slots[i].data = malloc(s->bytes);
		if (!s->input.slots[i].data || !s->output.slots[i].data) goto fail;
	}
	if (sem_init(&s->wake, 0, 0)) goto fail;
	if (pthread_mutex_init(&s->view_lock, NULL)) { sem_destroy(&s->wake); goto fail; }
	if (pthread_create(&s->worker, NULL, work, s)) {
		pthread_mutex_destroy(&s->view_lock);
		sem_destroy(&s->wake);
		goto fail;
	}
	return s;
fail:
	for (unsigned i = 0; i < QUEUE; i++) { free(s->input.slots[i].data); free(s->output.slots[i].data); }
	free(s->tmp);
	free(s);
	return NULL;
}
struct cdn_effects *cdn_effects_new(const struct ce_config *cfg, const struct ce_ops *ops)
{
	return start(cfg, ops, 0);
}
struct cdn_effects *cdn_effects_new_glide(const struct ce_config *cfg)
{
	return start(cfg, NULL, 1);
}
int cdn_effects_update(struct cdn_effects *s, const struct ce_config *cfg)
{
	if (!s || !s->view || !cfg) return 0;
	struct ce_config same = s->given;
	same.framing = cfg->framing;
	same.zoom = cfg->zoom;
	if (memcmp(&same, cfg, sizeof(same))) return 0; /* more than the view changed */
	pthread_mutex_lock(&s->view_lock);
	s->view_cfg = s->frame_ops ? s->frame_cfg : s->cfg;
	s->view_cfg.framing = cfg->framing;
	s->view_cfg.zoom = cfg->zoom;
	pthread_mutex_unlock(&s->view_lock);
	atomic_store_explicit(&s->view_changed, 1, memory_order_release);
	s->given = *cfg;
	return 1;
}
int cdn_effects_whole(struct cdn_effects *s)
{
	return s && !cdn_effects_crop(&s->given) &&
	       !atomic_load_explicit(&s->view_changed, memory_order_acquire) &&
	       atomic_load_explicit(&s->input.read, memory_order_acquire) ==
	       atomic_load_explicit(&s->input.write, memory_order_relaxed) &&
	       atomic_load_explicit(&s->output.read, memory_order_relaxed) ==
	       atomic_load_explicit(&s->output.write, memory_order_acquire) &&
	       atomic_load_explicit(&s->view_whole, memory_order_relaxed);
}
void cdn_effects_free(struct cdn_effects *s)
{
	if (!s) return;
	atomic_store_explicit(&s->stop, 1, memory_order_release);
	sem_post(&s->wake);
	pthread_join(s->worker, NULL);
	pthread_mutex_destroy(&s->view_lock);
	sem_destroy(&s->wake);
	for (unsigned i = 0; i < QUEUE; i++) { free(s->input.slots[i].data); free(s->output.slots[i].data); }
	free(s->tmp);
	free(s);
}
void cdn_effects_on_ready(struct cdn_effects *s, void (*ready)(void *), void *data)
{
	if (!s) return;
	s->ready_data = data;
	s->ready = ready;
}
static int valid_frame(const struct cdn_effects *s, const struct cdn_frame *f)
{
	return f && f->y && f->uv &&
	       f->width == (int)s->cfg.width && f->height == (int)s->cfg.height &&
	       f->stride_y >= f->width && f->stride_uv >= f->width;
}
int cdn_effects_submit(struct cdn_effects *s, const struct cdn_frame *in, uint64_t pts, uint64_t seq)
{
	if (!s || !valid_frame(s, in)) return 0;
	unsigned w = atomic_load_explicit(&s->input.write, memory_order_relaxed);
	unsigned r = atomic_load_explicit(&s->input.read, memory_order_acquire);
	if (w-r == QUEUE) return 0;
	struct slot *out = &s->input.slots[w % QUEUE];
	struct cdn_frame packed = frame(s, out->data);
	cdn_frame_copy(in, &packed);
	out->pts = pts; out->seq = seq; out->enqueued = now_ns();
	atomic_store_explicit(&s->input.write, w+1, memory_order_release);
	sem_post(&s->wake);
	return 1;
}
int cdn_effects_take(struct cdn_effects *s, struct cdn_frame *out, uint64_t *pts, uint64_t *seq)
{
	if (!s || !valid_frame(s, out) || !pts || !seq) return 0;
	unsigned r = atomic_load_explicit(&s->output.read, memory_order_relaxed);
	unsigned w = atomic_load_explicit(&s->output.write, memory_order_acquire);
	if (r == w) return 0;
	struct slot *in = &s->output.slots[(w-1) % QUEUE];
	int fresh = now_ns()-in->enqueued <= 200000000u;
	if (fresh) {
		struct cdn_frame packed = frame(s, in->data);
		cdn_frame_copy(&packed, out);
		*pts = in->pts; *seq = in->seq;
	}
	atomic_store_explicit(&s->output.read, w, memory_order_release);
	return fresh;
}
