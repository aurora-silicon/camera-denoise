/* SPDX-License-Identifier: MIT */
/* Plugin selection for framing: framing is only claimed and applied by the
 * framing plugin, alone or after a background backend that cannot frame.
 * test_effects_chain BACKGROUND.so FRAMING.so FRAMING-NO-VIEW.so (each case in its own process:
 * the loader keeps what it loaded). */
#include "../src/effects.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
static int failures;
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #c); failures++; } } while (0)
static char dir[] = "/tmp/cdn-chain-XXXXXX";
static void place(const char *src, const char *name)
{
	char path[512];
	snprintf(path, sizeof(path), "%s/%s", dir, name);
	unlink(path);
	if (src && symlink(src, path)) perror("symlink");
}
/* Run one frame through; returns bytes 0..2 of the output or -1. */
static int run_zoom(int background, int framing, float zoom, uint8_t mark[3])
{
	struct ce_config cfg = { .abi = CE_ABI, .width = 8, .height = 4, .background = (uint32_t)background,
				 .framing = (uint32_t)framing, .zoom_min = 1, .zoom_max = 2, .zoom_default = 1, .zoom = zoom };
	struct cdn_effects *e = cdn_effects_new(&cfg, NULL);
	if (!e) return -1;
	uint8_t src[48], dst[48];
	memset(src, 77, sizeof(src));
	struct cdn_frame in = { src, src + 32, 8, 4, 8, 8 }, out = { dst, dst + 32, 8, 4, 8, 8 };
	uint64_t pts, seq;
	int got = 0;
	CHECK(cdn_effects_submit(e, &in, 1000, 1));
	for (int i = 0; i < 1000 && !got; i++) {
		got = cdn_effects_take(e, &out, &pts, &seq);
		if (!got) { struct timespec p = { 0, 1000000 }; nanosleep(&p, NULL); }
	}
	cdn_effects_free(e);
	if (!got) return -1;
	memcpy(mark, dst, 3);
	return 0;
}
static int run(int background, int framing, uint8_t mark[3])
{
	return run_zoom(background, framing, 0, mark);
}
/* One frame through a running instance: the view its framing plugin shows. */
static int view(struct cdn_effects *e, uint64_t n)
{
	uint8_t src[48], dst[48];
	memset(src, 77, sizeof(src));
	struct cdn_frame in = { src, src + 32, 8, 4, 8, 8 }, out = { dst, dst + 32, 8, 4, 8, 8 };
	uint64_t pts, seq;
	CHECK(cdn_effects_submit(e, &in, n * 1000, n));
	for (int i = 0; i < 1000; i++) {
		if (cdn_effects_take(e, &out, &pts, &seq)) return dst[2] == 77 ? dst[3] : -2;
		struct timespec p = { 0, 1000000 }; nanosleep(&p, NULL);
	}
	return -1;
}
/* New controls reach a running instance; only the view may change that way. */
static void change(int background)
{
	struct ce_config cfg = { .abi = CE_ABI, .width = 8, .height = 4, .background = (uint32_t)background,
				 .zoom_min = 1, .zoom_max = 3, .zoom_default = 1, .zoom = 2 };
	struct cdn_effects *e = cdn_effects_new(&cfg, NULL);
	CHECK(e);
	if (!e) return;
	CHECK(view(e, 1) == 20);
	cfg.zoom = 1.5f; CHECK(cdn_effects_update(e, &cfg) && view(e, 2) == 15);
	cfg.framing = 1; CHECK(cdn_effects_update(e, &cfg) && view(e, 3) == 115);
	CHECK(!cdn_effects_whole(e));
	cfg.framing = 0; cfg.zoom = 0; CHECK(cdn_effects_update(e, &cfg));
	CHECK(!cdn_effects_whole(e)); /* not before a frame showed it */
	CHECK(view(e, 4) == 0);
	for (int i = 0; i < 1000 && !cdn_effects_whole(e); i++) { struct timespec p = { 0, 1000000 }; nanosleep(&p, NULL); }
	CHECK(cdn_effects_whole(e));
	cfg.zoom = 2; CHECK(cdn_effects_update(e, &cfg) && !cdn_effects_whole(e) && view(e, 5) == 20);
	cfg.background = !background; CHECK(!cdn_effects_update(e, &cfg));
	cfg.background = (uint32_t)background; cfg.width = 16; CHECK(!cdn_effects_update(e, &cfg));
	cdn_effects_free(e);
	/* Center Stage can not start: frames pass through. A fixed zoom still
	 * works afterwards, and so does the way back to the whole picture. */
	cfg.width = 8; cfg.framing = 1; cfg.zoom = 0;
	setenv("CHAIN_NO_MODEL", "1", 1);
	e = cdn_effects_new(&cfg, NULL);
	CHECK(e && view(e, 1) == 77);
	cfg.framing = 0; cfg.zoom = 2; CHECK(cdn_effects_update(e, &cfg) && view(e, 2) == 20);
	cdn_effects_free(e);
	cfg.framing = 1; cfg.zoom = 0;
	e = cdn_effects_new(&cfg, NULL);
	CHECK(e && view(e, 1) == 77);
	cfg.framing = 0; CHECK(cdn_effects_update(e, &cfg) && view(e, 2) == 0);
	for (int i = 0; i < 1000 && !cdn_effects_whole(e); i++) { struct timespec p = { 0, 1000000 }; nanosleep(&p, NULL); }
	CHECK(cdn_effects_whole(e));
	cdn_effects_free(e);
	unsetenv("CHAIN_NO_MODEL");
	cfg.zoom = 2;
	/* From the whole picture: created there, then told where to go. */
	cfg.width = 8;
	e = cdn_effects_new_glide(&cfg);
	CHECK(e && view(e, 1) == 20);
	cdn_effects_free(e);
}
static int child(const char *bg, const char *fr, int which)
{
	uint8_t m[3];
	failures = 0; /* forked: count this case only */
	place(bg, "libaurora-camera-effects.so");
	place(fr, "libaurora-camera-framing.so");
	setenv("CDN_BACKEND_DIR", dir, 1);
	switch (which) {
	case 0: /* background-only backend: framing is neither offered nor applied */
		CHECK(!cdn_effects_framing_available());
		CHECK(run(0, 1, m) == -1);
		CHECK(run(1, 1, m) == 0 && m[0] == 0xb0 && m[1] == 77);
		CHECK(run_zoom(0, 0, 2, m) == -1);
		break;
	case 1: /* framing plugin only */
		CHECK(cdn_effects_framing_available());
		CHECK(run(0, 1, m) == 0 && m[0] == 77 && m[1] == 0xf0 && m[2] == 77);
		CHECK(run(1, 1, m) == 0 && m[1] == 0xf0 && m[2] == 77); /* frames only */
		change(0);
		/* A fixed zoom needs the plugin without framing too, 1x does not. */
		CHECK(run_zoom(0, 0, 2, m) == 0 && m[0] == 77 && m[1] == 0xf0 && m[2] == 77);
		CHECK(run_zoom(0, 0, 1, m) == -1 && run_zoom(0, 0, 0, m) == -1);
		break;
	case 3: { /* a framing plugin that can not glide: a new instance each time */
		struct ce_config cfg = { .abi = CE_ABI, .width = 8, .height = 4, .zoom_min = 1,
					 .zoom_max = 3, .zoom_default = 1, .zoom = 2 };
		CHECK(!cdn_effects_new_glide(&cfg));
		struct cdn_effects *e = cdn_effects_new(&cfg, NULL);
		CHECK(e && view(e, 1) == 20);
		cfg.zoom = 1.5f;
		CHECK(!cdn_effects_update(e, &cfg));
		cdn_effects_free(e);
		break;
	}
	case 2: /* both: background, then framing */
		CHECK(cdn_effects_framing_available());
		CHECK(run(1, 1, m) == 0 && m[0] == 0xb0 && m[1] == 0xf0 && m[2] == 77);
		CHECK(run(0, 1, m) == 0 && m[0] == 77 && m[1] == 0xf0);
		CHECK(run(1, 0, m) == 0 && m[0] == 0xb0 && m[1] == 77);
		CHECK(run_zoom(1, 0, 2, m) == 0 && m[0] == 0xb0 && m[1] == 0xf0 && m[2] == 77);
		change(1);
		break;
	}
	return failures ? 1 : 0;
}
int main(int argc, char **argv)
{
	if (argc < 4) return 2;
	if (!mkdtemp(dir)) return 2;
	const char *bg[4] = { argv[1], NULL, argv[1], NULL }, *fr[4] = { NULL, argv[2], argv[2], argv[3] };
	for (int i = 0; i < 4; i++) {
		pid_t p = fork();
		if (!p) _exit(child(bg[i], fr[i], i));
		int st = 0;
		waitpid(p, &st, 0);
		if (!WIFEXITED(st) || WEXITSTATUS(st)) { fprintf(stderr, "case %d failed\n", i); failures++; }
	}
	place(NULL, "libaurora-camera-effects.so");
	place(NULL, "libaurora-camera-framing.so");
	rmdir(dir);
	return failures ? 1 : 0;
}
