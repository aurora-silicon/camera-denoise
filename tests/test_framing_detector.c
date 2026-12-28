/* SPDX-License-Identifier: MIT */
/* Smoke test of the framing plugin with the real YuNet model on synthetic
 * frames (drawn shapes, no people): the model loads, detection runs at the
 * reduced rate, shapes are not faces, the default framing crops the centre,
 * and framing off passes through. Skips (77) without the model.
 *
 * test_framing_detector MODEL [PLUGIN.so] [FRAMES]
 * prints the per-frame cost at 1920x1080 for detect and other frames. */
#include "../src/backend.h"
#include "../src/camera_effects.h"
#include "../src/framing/framing.h"
#include <dlfcn.h>
#include <errno.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static int failures;
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #c); failures++; } } while (0)

enum { W = 1920, H = 1080 };

static double now_ms(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec * 1e3 + t.tv_nsec / 1e6;
}

/* Grey ramp with rectangles, stripes and disks; a bright disk at the centre. */
static void draw(uint8_t *f, unsigned shift)
{
	uint8_t *uv = f + W * H;
	for (int y = 0; y < H; y++)
		for (int x = 0; x < W; x++) {
			int v = 40 + (x + y) / 24;
			if (x > 200 && x < 520 && y > 150 && y < 400) v = 200;
			if (x > 1400 && x < 1700 && ((y / 20) & 1)) v = 180;
			int dx = x - 300 - (int)shift, dy = y - 800, ex = x - 1500, ey = y - 300;
			if (dx * dx + dy * dy < 120 * 120) v = 90;
			if (ex * ex + ey * ey < 60 * 60) v = 30;
			int cx = x - W / 2, cy = y - H / 2;
			if (cx * cx + cy * cy < 40 * 40) v = 235;
			f[y * W + x] = (uint8_t)v;
		}
	for (int i = 0; i < W * H / 2; i += 2) { uv[i] = 110; uv[i + 1] = 150; }
}

int main(int argc, char **argv)
{
	if (argc < 2 || access(argv[1], R_OK)) {
		printf("SKIP: no face model at %s\n", argc > 1 ? argv[1] : "(none)");
		return 77;
	}
	unsigned frames = argc > 3 ? (unsigned)atoi(argv[3]) : 30;
	const struct ce_ops *ops = NULL;
	if (argc > 2) {
		/* The installed module exports the ABI 1 entry. */
		void *lib = dlopen(argv[2], RTLD_NOW | RTLD_LOCAL);
		CHECK(lib);
		const struct ce_ops *(*entry)(void) = NULL;
		if (lib) *(void **)(&entry) = dlsym(lib, CE_ENTRY);
		CHECK(entry);
		if (lib) CHECK(!dlsym(lib, "cdn_nv12_crop_scale")); /* nothing else exported */
		if (entry) {
			const struct ce_ops *m = entry();
			CHECK(m && m->abi == CE_ABI && m->create && m->process && m->reset && m->destroy);
		}
	}
	ops = camera_effects_entry();
	struct ce_config cfg = { .abi = CE_ABI, .width = W, .height = H, .framing = 1,
		.zoom_min = 1.0f, .zoom_max = 3.0f, .zoom_default = 1.5f, .zoom = 0,
		.matrix = 709, .full_range = 0 };
	struct cdn_framing_params inline_params;
	cdn_framing_params_default(&inline_params);
	inline_params.detect_async = 0;
	CHECK(!cdn_framing_create(&cfg, "/nonexistent/model.onnx", NULL));
	const size_t bytes = (size_t)W * H * 3 / 2;
	uint8_t *in = malloc(bytes), *out = malloc(bytes);
	draw(in, 0);
	unsigned detections, faces, total_faces = 0;
	double detect_ms;
	uint64_t pts = 1000000000ull;

	/* Inline detection: deterministic rate, cost of detect vs other frames. */
	void *s = cdn_framing_create(&cfg, argv[1], &inline_params);
	CHECK(s);
	if (!s) return 1;
	double det_ms = 0, det_max = 0, other_ms = 0, other_max = 0;
	unsigned det_n = 0, other_n = 0;
	for (unsigned i = 0; i < frames; i++, pts += 33333333ull) {
		unsigned before;
		cdn_framing_stats(s, &before, &faces, &detect_ms);
		double t = now_ms();
		CHECK(ops->process(s, in, out, pts) == 0);
		t = now_ms() - t;
		cdn_framing_stats(s, &detections, &faces, &detect_ms);
		if (detections != before) {
			det_ms += t; det_max = fmax(det_max, t); det_n++;
			total_faces += faces;
		} else {
			other_ms += t; other_max = fmax(other_max, t); other_n++;
		}
	}
	/* Every third frame at 30 fps (10 Hz). */
	CHECK(det_n == (frames + 2) / 3);
	CHECK(total_faces == 0);
	printf("inline, 1920x1080 NV12, %u frames: detect frames %u, mean %.2f ms, max %.2f ms "
	       "(network %.2f ms); other frames %u, mean %.2f ms, max %.2f ms\n", frames, det_n,
	       det_n ? det_ms / det_n : 0, det_max, det_n ? detect_ms / det_n : 0,
	       other_n, other_n ? other_ms / other_n : 0, other_max);
	ops->reset(s);
	CHECK(ops->process(s, in, out, pts) == 0);
	cdn_framing_stats(s, &detections, &faces, &detect_ms);
	CHECK(detections == det_n + 1); /* reset detects again at once */
	ops->destroy(s);

	/* Frames without timestamps (pts 0, as the host passes for missing ones)
	 * still advance: detection stays due at its rate in real time. */
	s = cdn_framing_create(&cfg, argv[1], &inline_params);
	CHECK(s);
	if (!s) return 1;
	double t0 = now_ms();
	for (unsigned i = 0; i < 12; i++) {
		CHECK(ops->process(s, in, out, 0) == 0);
		struct timespec pause = { 0, 50000000 };
		nanosleep(&pause, NULL);
	}
	double elapsed = now_ms() - t0;
	cdn_framing_stats(s, &detections, &faces, &detect_ms);
	/* >= 600 ms at <= 10 Hz: more than the first detection, at most one per
	 * 90 ms of the time that really passed (a slow or emulated builder spends
	 * longer per detection, so more of them fall due). */
	CHECK(detections >= 3 && detections <= 1 + (unsigned)(elapsed / 90));
	ops->destroy(s);

	/* Default (threaded) detection, paced at 30 fps in real time. */
	s = cdn_framing_create(&cfg, argv[1], NULL);
	CHECK(s);
	if (!s) return 1;
	double frame_ms = 0, frame_max = 0;
	for (unsigned i = 0; i < frames; i++, pts += 33333333ull) {
		double t = now_ms();
		CHECK(ops->process(s, in, out, pts) == 0);
		t = now_ms() - t;
		frame_ms += t; frame_max = fmax(frame_max, t);
		struct timespec pause = { 0, (long)fmax(0, 33.333 - t) * 1000000 };
		nanosleep(&pause, NULL);
	}
	cdn_framing_idle(s);
	cdn_framing_stats(s, &detections, &faces, &detect_ms);
	CHECK(detections >= 1 && detections <= (frames + 2) / 3 && faces == 0);
	printf("threaded, paced 30 fps, %u frames: frame mean %.2f ms, max %.2f ms; "
	       "%u detections on the detector thread, mean %.2f ms\n", frames, frame_ms / frames,
	       frame_max, detections, detections ? detect_ms / detections : 0);
	ops->reset(s);
	ops->destroy(s);

	s = cdn_framing_create(&cfg, argv[1], &inline_params);
	CHECK(s);
	if (!s) return 1;
	CHECK(ops->process(s, in, out, pts) == 0);
	/* No faces: the default 1.5x centre crop. The centre disk is 1.5x bigger. */
	CHECK(out[(H / 2) * W + W / 2] == 235);
	CHECK(out[(H / 2) * W + W / 2 + 55] == 235 && in[(H / 2) * W + W / 2 + 55] != 235);
	CHECK(out[(size_t)W * H] == 110 && out[(size_t)W * H + 1] == 150);
	ops->destroy(s);

	/* framing off (a background-only request): pass-through. */
	cfg.framing = 0;
	cfg.background = 1;
	s = cdn_framing_create(&cfg, argv[1], NULL);
	CHECK(s);
	if (s) {
		memset(out, 0, bytes);
		CHECK(ops->process(s, in, out, pts) == 0 && !memcmp(in, out, bytes));
		cdn_framing_stats(s, &detections, &faces, &detect_ms);
		CHECK(detections == 0);
		ops->destroy(s);
	}
	/* A fixed zoom without framing: the middle of the picture from the first
	 * frame on, standing still, with neither the model nor a detection. */
	cfg.background = 0;
	cfg.zoom = 2.0f;
	s = cdn_framing_create(&cfg, "/nonexistent/model.onnx", NULL);
	CHECK(s);
	if (s) {
		for (unsigned i = 0; i < 40; i++) {
			memset(out, 0, bytes);
			CHECK(ops->process(s, in, out, pts + i * 33333333ull) == 0);
			CHECK(out[(H / 2) * W + W / 2 + 75] == 235 && out[(H / 2) * W + W / 2 + 85] != 235);
			CHECK(out[(H / 2) * W + W / 2 - 75] == 235 && out[(H / 2) * W + W / 2 - 85] != 235);
			if (i == 20) ops->reset(s);
		}
		cdn_framing_idle(s);
		cdn_framing_stats(s, &detections, &faces, &detect_ms);
		CHECK(detections == 0 && faces == 0);
		ops->destroy(s);
	}
	/* The same through new controls while it runs: whole, Center Stage with
	 * detections, the fixed zoom without, and whole again, bit for bit. */
	const struct ce_view_ops *view = camera_effects_view_entry();
	struct ce_config now = cfg;
	now.zoom = 0;
	s = cdn_framing_create(&now, argv[1], NULL);
	CHECK(s && view && view->abi == CE_ABI);
	if (s) {
		uint64_t t = pts;
		unsigned off;
		CHECK(ops->process(s, in, out, t) == 0 && !memcmp(in, out, bytes) && view->whole(s) == 1);
		now.framing = 1;
		CHECK(view->set(s, &now) == 0 && view->whole(s) == 0);
		for (unsigned i = 0; i < 60; i++) {
			CHECK(ops->process(s, in, out, t += 33333333ull) == 0);
			cdn_framing_idle(s);
		}
		cdn_framing_stats(s, &detections, &faces, &detect_ms);
		CHECK(detections >= 18 && detections <= 21);
		CHECK(out[(H / 2) * W + W / 2 + 55] == 235); /* the default 1.5x */
		now.framing = 0; now.zoom = 2.0f;
		CHECK(view->set(s, &now) == 0);
		for (unsigned i = 0; i < 60; i++) CHECK(ops->process(s, in, out, t += 33333333ull) == 0);
		CHECK(out[(H / 2) * W + W / 2 + 75] == 235 && out[(H / 2) * W + W / 2 + 85] != 235);
		cdn_framing_stats(s, &off, &faces, &detect_ms);
		CHECK(off == detections && view->whole(s) == 0);
		now.zoom = 0;
		CHECK(view->set(s, &now) == 0);
		for (unsigned i = 0; i < 60; i++) CHECK(ops->process(s, in, out, t += 33333333ull) == 0);
		CHECK(view->whole(s) == 1 && !memcmp(in, out, bytes));
		ops->destroy(s);
	}
	/* No face model: Center Stage is refused, the picture goes on. */
	s = cdn_framing_create(&now, "/nonexistent/model.onnx", NULL);
	CHECK(s);
	if (s) {
		now.framing = 1;
		CHECK(view->set(s, &now) != 0);
		CHECK(ops->process(s, in, out, pts) == 0 && !memcmp(in, out, bytes));
		ops->destroy(s);
	}
	cfg.background = 1;
	/* Manual zoom 2, framing and background both requested: framing only. */
	cfg.framing = 1;
	cfg.zoom = 2.0f;
	s = cdn_framing_create(&cfg, argv[1], &inline_params);
	CHECK(s);
	if (s) {
		CHECK(ops->process(s, in, out, pts) == 0);
		CHECK(out[(H / 2) * W + W / 2 + 75] == 235 && out[(H / 2) * W + W / 2 + 85] != 235);
		ops->destroy(s);
	}

	/* Reset clears stale input timestamps: a post-reset pts=0 frame followed
	 * immediately by a higher pts must not jump by (pts - pre_reset_in_last)
	 * and trigger a spurious second detection. */
	cfg.zoom = 0;
	cfg.background = 0;
	struct cdn_framing_params slow_inline = inline_params;
	slow_inline.detect_interval = 10.0f;
	s = cdn_framing_create(&cfg, argv[1], &slow_inline);
	CHECK(s);
	if (s) {
		CHECK(ops->process(s, in, out, 100000000ull) == 0);
		ops->reset(s);
		unsigned before_det = 0;
		cdn_framing_stats(s, &before_det, &faces, &detect_ms);
		CHECK(ops->process(s, in, out, 0) == 0);
		CHECK(ops->process(s, in, out, 20000000000ull) == 0);
		cdn_framing_stats(s, &detections, &faces, &detect_ms);
		CHECK(detections == before_det + 1);
		ops->destroy(s);
	}

	/* Invalid dimensions, model paths, and framing params are rejected cleanly. */
	struct ce_config bad_cfg = cfg;
	bad_cfg.width = CDN_MAX_FRAME_DIM + 2;
	CHECK(!cdn_framing_create(&bad_cfg, argv[1], &inline_params));
	bad_cfg = cfg;
	bad_cfg.height = CDN_MAX_FRAME_DIM + 2;
	CHECK(!cdn_framing_create(&bad_cfg, argv[1], &inline_params));
	CHECK(!cdn_framing_create(&cfg, "", &inline_params));
	struct cdn_framing_params bad_p = inline_params;
	bad_p.detect_interval = NAN;
	CHECK(!cdn_framing_create(&cfg, argv[1], &bad_p));
	bad_p = inline_params;
	bad_p.detect_interval = -1.0f;
	CHECK(!cdn_framing_create(&cfg, argv[1], &bad_p));
	bad_p = inline_params;
	bad_p.score_threshold = NAN;
	CHECK(!cdn_framing_create(&cfg, argv[1], &bad_p));
	bad_p = inline_params;
	bad_p.nms_threshold = 2.0f;
	CHECK(!cdn_framing_create(&cfg, argv[1], &bad_p));
	bad_p = inline_params;
	bad_p.max_faces = 0;
	CHECK(!cdn_framing_create(&cfg, argv[1], &bad_p));

	/* NULL arguments to plugin ops and stats helpers are handled safely. */
	s = cdn_framing_create(&cfg, argv[1], &inline_params);
	CHECK(s);
	if (s) {
		CHECK(ops->process(NULL, in, out, pts) == -EINVAL);
		CHECK(ops->process(s, NULL, out, pts) == -EINVAL);
		CHECK(ops->process(s, in, NULL, pts) == -EINVAL);
		ops->reset(NULL);
		cdn_framing_idle(NULL);
		cdn_framing_stats(NULL, &detections, &faces, &detect_ms);
		detections = 999;
		cdn_framing_stats(s, &detections, NULL, NULL);
		CHECK(detections == 0);
		ops->destroy(s);
	}
	free(in); free(out);
	if (failures) fprintf(stderr, "%d failures\n", failures);
	return failures != 0;
}
