/* SPDX-License-Identifier: MIT */
/* Host test plugin, never installed by the project. Built twice: ROLE_BACKGROUND
 * marks byte 0 like a background backend that cannot frame, ROLE_FRAMING marks
 * byte 1 like the framing plugin. Each flags a config it should not get. */
#include "../src/camera_effects.h"
#include <stdlib.h>
#include <string.h>
struct state { size_t bytes; int wrong; };
static void *create(const struct ce_config *c)
{
	struct state *s = calloc(1, sizeof(*s));
	if (!s) return NULL;
	s->bytes = (size_t)c->width * c->height * 3 / 2;
#ifdef ROLE_FRAMING
	s->wrong = c->background != 0;   /* framing must never be asked for background */
#else
	(void)c;
#endif
	return s;
}
static int process(void *opaque, const uint8_t *in, uint8_t *out, uint64_t pts)
{
	struct state *s = opaque;
	(void)pts;
	memcpy(out, in, s->bytes);
#ifdef ROLE_FRAMING
	out[1] = 0xf0;
#else
	out[0] = 0xb0;
#endif
	if (s->wrong) out[2] = 0xee;
	return 0;
}
const struct ce_ops *camera_effects_entry(void)
{
	static const struct ce_ops ops = { CE_ABI, create, process, NULL, free };
	return &ops;
}
