/* SPDX-License-Identifier: MIT */
#include "../src/effects.h"
#include <assert.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
static pthread_t main_thread;
static _Atomic unsigned calls, resets, hold;
struct state { unsigned value; size_t bytes; };
static void *create(const struct ce_config *c)
{
	assert(!pthread_equal(pthread_self(), main_thread));
	struct state *s = malloc(sizeof(*s));
	assert(s);
	*s = (struct state){ c->background, (size_t)c->width*c->height*3/2 };
	return s;
}
static int process(void *opaque, const uint8_t *in, uint8_t *out, uint64_t pts)
{
	struct state *s = opaque;
	assert(!pthread_equal(pthread_self(), main_thread));
	assert(pts > 0);
	while (atomic_load(&hold)) { struct timespec pause={0,1000000};nanosleep(&pause,NULL); }
	memcpy(out, in, s->bytes);
	out[0] = (uint8_t)s->value;
	atomic_fetch_add(&calls, 1);
	return s->value == 2 ? -1 : 0; /* Simulate partial output before failure. */
}
static void reset(void *s) { (void)s; atomic_fetch_add(&resets, 1); }
static const struct ce_ops ops = {CE_ABI, create, process, reset, free};
static int take(struct cdn_effects *s, struct cdn_frame *f, uint64_t *pts, uint64_t *seq)
{
	struct timespec pause = {0,1000000};
	for (unsigned i=0; i<1000; i++) {
		if (cdn_effects_take(s,f,pts,seq)) return 1;
		nanosleep(&pause,NULL);
	}
	return 0;
}
static _Atomic unsigned readies;
static void count_ready(void *data)
{
	assert(!pthread_equal(pthread_self(), main_thread));
	atomic_fetch_add((_Atomic unsigned *)data, 1);
}
static int wait_ready(unsigned n)
{
	struct timespec pause = {0,1000000};
	for (unsigned i=0; i<1000 && atomic_load(&readies)<n; i++) nanosleep(&pause,NULL);
	return atomic_load(&readies)==n;
}
int main(void)
{
	main_thread = pthread_self();
	struct ce_config cfg = {.abi=CE_ABI,.width=8,.height=4,.background=1};
	struct cdn_effects *a=cdn_effects_new(&cfg,&ops);
	cfg.background=2;
	struct cdn_effects *b=cdn_effects_new(&cfg,&ops);
	assert(a && b);
	uint8_t src[72],dst[72];
	memset(src,77,sizeof(src)); memset(dst,0xa5,sizeof(dst));
	struct cdn_frame in={src,src+48,8,4,12,12},out={dst,dst+48,8,4,12,12};
	uint64_t pts=0,seq=0;
	/* Invalid handles, NULL planes, mismatched geometry, and short strides are rejected. */
	uint8_t *big = calloc(1, 16 * 8 * 3 / 2);
	uint8_t *small = calloc(1, 4 * 2 * 3 / 2);
	assert(big && small);
	struct cdn_frame too_big = {big, big + 16 * 8, 16, 8, 16, 16};
	struct cdn_frame too_small = {small, small + 4 * 2, 4, 2, 4, 4};
	struct cdn_frame bad_stride = {src, src + 48, 8, 4, 4, 12};
	struct cdn_frame null_uv = {src, NULL, 8, 4, 12, 12};
	assert(!cdn_effects_submit(NULL, &in, 1000, 1));
	assert(!cdn_effects_submit(a, NULL, 1000, 1));
	assert(!cdn_effects_submit(a, &null_uv, 1000, 1));
	assert(!cdn_effects_submit(a, &too_big, 1000, 1));
	assert(!cdn_effects_submit(a, &too_small, 1000, 1));
	assert(!cdn_effects_submit(a, &bad_stride, 1000, 1));
	assert(cdn_effects_submit(a,&in,1000,123));
	assert(!cdn_effects_take(NULL, &out, &pts, &seq));
	assert(!cdn_effects_take(a, NULL, &pts, &seq));
	assert(!cdn_effects_take(a, &out, NULL, &seq));
	assert(!cdn_effects_take(a, &out, &pts, NULL));
	assert(!cdn_effects_take(a, &too_small, &pts, &seq));
	assert(!cdn_effects_take(a, &bad_stride, &pts, &seq));
	free(big); free(small);
	assert(cdn_effects_submit(b,&in,2000,456));
	assert(take(a,&out,&pts,&seq));
	assert(pts==1000 && seq==123 && dst[0]==1 && dst[1]==77 && dst[48]==77);
	for (int row=0;row<6;row++) for (int col=8;col<12;col++) assert(dst[row*12+col]==0xa5);
	assert(take(b,&out,&pts,&seq));
	assert(pts==2000 && seq==456 && dst[0]==77); /* Failed frame is complete pass-through. */
	assert(cdn_effects_submit(a,&in,500,999)); /* Timestamp reversal resets crop history. */
	assert(take(a,&out,&pts,&seq));
	assert(pts==500 && seq==999 && atomic_load(&resets)>0);
	assert(cdn_effects_submit(a,&in,2000000501,1000));
	assert(take(a,&out,&pts,&seq));
	unsigned before=atomic_load(&resets);
	assert(before==2); /* Reversal and a gap over one second reset. */
	/* Saturating a slow consumer stays bounded, preserves complete frames and
	 * cannot reuse a ring slot still owned by the worker. */
	atomic_store(&hold,1);
	unsigned dropped=0;
	for (unsigned i=0;i<2000;i++) dropped+=!cdn_effects_submit(a,&in,2000100000+i,i);
	assert(dropped>0);
	atomic_store(&hold,0);
	assert(take(a,&out,&pts,&seq));
	assert(dst[0]==1 && dst[1]==77 && dst[48]==77);
	/* Cross the dropped admission interval with an actually processed marker.
	 * Without this, only the contiguous pre-drop burst would be observed. */
	struct timespec pause={0,1000000};
	int accepted=0,seen=0;
	for (unsigned i=0;i<1000;i++) {
		if (cdn_effects_submit(a,&in,2000200000,9000)) { accepted=1;break; }
		cdn_effects_take(a,&out,&pts,&seq);
		nanosleep(&pause,NULL);
	}
	assert(accepted);
	for (unsigned i=0;i<1000;i++) {
		if (cdn_effects_take(a,&out,&pts,&seq) && seq==9000) { seen=1;break; }
		nanosleep(&pause,NULL);
	}
	assert(seen && pts==2000200000);
	cdn_effects_free(a); cdn_effects_free(b);
	/* Each result is announced once it can be taken, without another frame,
	 * and also when nobody took the earlier ones and the queue is full. */
	cfg.background=1;
	struct cdn_effects *r=cdn_effects_new(&cfg,&ops);
	assert(r);
	cdn_effects_on_ready(r,count_ready,&readies);
	cdn_effects_on_ready(NULL,count_ready,&readies);
	for (unsigned i=1;i<=8;i++) {
		assert(cdn_effects_submit(r,&in,3000000000u+i,i) && wait_ready(i));
		if (i==1) assert(cdn_effects_take(r,&out,&pts,&seq) && seq==1);
	}
	assert(cdn_effects_take(r,&out,&pts,&seq));
	assert(!cdn_effects_take(r,&out,&pts,&seq));
	cdn_effects_free(r);
	assert(atomic_load(&resets)==before); /* Ordinary admission drops preserve crop history. */
	assert(atomic_load(&calls)>=4);
	/* Full-sensor tall modes (e.g. 2880x2880 and 3040x2880) are accepted up to
	 * CDN_MAX_FRAME_DIM, while dimensions past CDN_MAX_FRAME_DIM are rejected. */
	const struct ce_config tall_square = {.abi=CE_ABI,.width=2880,.height=2880,.framing=1};
	struct cdn_effects *t1 = cdn_effects_new(&tall_square, &ops);
	assert(t1 != NULL);
	cdn_effects_free(t1);
	const struct ce_config tall_wide = {.abi=CE_ABI,.width=3040,.height=2880,.framing=1};
	struct cdn_effects *t2 = cdn_effects_new(&tall_wide, &ops);
	assert(t2 != NULL);
	cdn_effects_free(t2);
	const struct ce_config too_tall = {.abi=CE_ABI,.width=64,.height=CDN_MAX_FRAME_DIM + 2,.framing=1};
	assert(cdn_effects_new(&too_tall, &ops) == NULL);
	const struct ce_config too_wide = {.abi=CE_ABI,.width=CDN_MAX_FRAME_DIM + 2,.height=64,.framing=1};
	assert(cdn_effects_new(&too_wide, &ops) == NULL);
	return 0;
}
