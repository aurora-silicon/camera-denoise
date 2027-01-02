/* SPDX-License-Identifier: MIT */
/* Host test plugin, never installed by the project. Built twice: ROLE_BACKGROUND
 * marks byte 0 like a background backend that cannot frame, ROLE_FRAMING marks
 * byte 1 like the framing plugin. Each flags a config it should not get. */
#include "../src/camera_effects.h"
#include <stdlib.h>
#include <string.h>
struct state { size_t bytes; int wrong; float zoom; unsigned framing; };
static void *create(const struct ce_config *c)
{
	/* Like a framing plugin whose face model is missing. */
	if (c->framing && getenv("CHAIN_NO_MODEL")) return NULL;
	struct state *s = calloc(1, sizeof(*s));
	if (!s) return NULL;
	s->bytes = (size_t)c->width * c->height * 3 / 2;
#ifdef ROLE_FRAMING
	s->wrong = c->background != 0;   /* framing must never be asked for background */
	s->zoom = c->zoom; s->framing = c->framing;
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
	out[3] = (uint8_t)(s->zoom * 10 + (s->framing ? 100 : 0)); /* the view it shows */
#else
	out[0] = 0xb0;
#endif
	if (s->wrong) out[2] = 0xee;
	return 0;
}
#if defined(ROLE_FRAMING) && !defined(NO_VIEW)
static int set(void *opaque, const struct ce_config *c)
{
	struct state *s = opaque;
	s->zoom = c->zoom; s->framing = c->framing;
	s->wrong |= c->background != 0;
	return 0;
}
static int whole(void *opaque)
{
	const struct state *s = opaque;
	return !s->framing && s->zoom == 0;
}
const struct ce_view_ops *camera_effects_view_entry(void)
{
	static const struct ce_view_ops ops = { CE_ABI, set, whole };
	return &ops;
}
#endif
const struct ce_ops *camera_effects_entry(void)
{
	static const struct ce_ops ops = { CE_ABI, create, process, NULL, free };
	return &ops;
}
