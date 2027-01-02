// SPDX-License-Identifier: MIT
#include <errno.h>
#include <fcntl.h>
#include <glob.h>
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

static int fails;
#define CHECK(c) do { \
	if (!(c)) { \
		fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #c); \
		fails++; \
	} \
} while (0)

static int mock_ioctl(int fd, unsigned long req, void *arg)
{
	(void)fd;
	(void)req;
	(void)arg;
	return 0;
}

#define ioctl mock_ioctl
#include "../src/ane/backend_ane.c"
#undef ioctl

/* All 256 codes in each plane, a scalar tail and padding in both layouts. */
static void check_input(bool fp16)
{
	enum { gw = 259, h = 4, w = gw * 2, stride = w + 7, pitch = (gw + 31) & ~31 };
	uint8_t y[stride * h], uv[stride * h / 2];
	uint8_t out_y[stride * h], out_uv[stride * h / 2];
	struct cdn_frame in = { y, uv, w, h, stride, stride };
	struct cdn_frame out = { out_y, out_uv, w, h, stride, stride };
	_Float16 input[IN_PLANES * pitch * (h / 2)];
	_Float16 residual[IN_PLANES * pitch * (h / 2)] = { 0 };
	struct ane a = {
		.fd = -1, .gw = gw, .gh = h / 2, .row = pitch * sizeof(_Float16),
		.in = input, .out = residual, .mapped = true, .fp16 = fp16,
	};

	for (int i = 0; i < 256; i++)
		a.lut[i] = (_Float16)(i / 255.0f);
	memset(y, 0, sizeof(y));
	for (size_t i = 0; i < sizeof(uv); i++)
		uv[i] = (uint8_t)(i * 13);
	memset(out_y, 0xa5, sizeof(out_y));
	memset(out_uv, 0xa5, sizeof(out_uv));
	for (int r = 0; r < h; r++)
		for (int x = 0; x < w; x++)
			y[r * stride + x] = (uint8_t)(x / 2 + 17 * (x % 2) + 43 * r);
	for (size_t i = 0; i < sizeof(input) / sizeof(input[0]); i++)
		input[i] = -1;
	CHECK(ane_process(&a, &in, &out, NULL, 1.0f) == 0);
	/* A zero residual must preserve the frame and leave row padding alone. */
	for (int r = 0; r < h; r++) {
		CHECK(!memcmp(out_y + r * stride, y + r * stride, w));
		if (r < h / 2)
			CHECK(!memcmp(out_uv + r * stride, uv + r * stride, w));
		for (int x = w; x < stride; x++) {
			CHECK(out_y[r * stride + x] == 0xa5);
			if (r < h / 2)
				CHECK(out_uv[r * stride + x] == 0xa5);
		}
	}
	for (int c = 0; c < IN_PLANES; c++) {
		for (int r = 0; r < h / 2; r++) {
			_Float16 *row = input + (c * (h / 2) + r) * pitch;
			const uint8_t *src = y + (2 * r + c / 2) * stride + c % 2;

			for (int x = 0; x < gw; x++)
				CHECK(row[x] == a.lut[src[2 * x]]);
			for (int x = gw; x < pitch; x++)
				CHECK(row[x] == -1);
		}
	}
}

int main(void)
{
	/* 6x4 frame -> gw = 3 (< 8), so scalar tail runs even on aarch64 NEON. */
	const int w = 6, h = 4;
	struct ane a;
	uint8_t in_y[6 * 4], in_uv[6 * 2];
	uint8_t out_y[6 * 4], out_uv[6 * 2];
	struct cdn_frame in = { in_y, in_uv, w, h, w, w };
	struct cdn_frame out = { out_y, out_uv, w, h, w, w };
	struct cdn_frame bad_out = { out_y, out_uv, w - 2, h, w, w };

	check_input(false);
#ifdef ANE_NEON
	if (getauxval(AT_HWCAP) & HWCAP_ASIMDHP)
		check_input(true);
#endif

	/* Oversized frame dimensions must be rejected cleanly. */
	CHECK(!ane_create(CDN_MAX_FRAME_DIM + 2, 16, 0));

	memset(&a, 0, sizeof(a));
	a.fd = -1;
	a.gw = w / 2;
	a.gh = h / 2;
	a.row = ((size_t)a.gw * 2 + 63) & ~(size_t)63;
	a.in_size = IN_PLANES * a.row * (size_t)a.gh;
	a.out_size = OUT_PLANES * a.row * (size_t)a.gh;
	a.in = calloc(1, a.in_size);
	a.out = calloc(1, a.out_size);
	CHECK(a.in && a.out);
	for (int i = 0; i < 256; i++)
		a.lut[i] = (_Float16)(i / 255.0f);

	memset(in_y, 100, sizeof(in_y));
	memset(in_uv, 128, sizeof(in_uv));

	/* Output geometry mismatch must be rejected. */
	CHECK(ane_process(&a, &in, &bad_out, NULL, 1.0f) == -EINVAL);

	/* NaN strength must clamp to 0 without float-cast-overflow UB. */
	memset(a.out, 0, a.out_size);
	memset(out_y, 0, sizeof(out_y));
	CHECK(ane_process(&a, &in, &out, NULL, NAN) == 0);
	CHECK(out_y[0] == 100 && out_y[1] == 100);

	/* FP16 NaN and +Inf residuals from the ANE surface must clamp without UB. */
	{
		_Float16 *r0 = plane(a.out, a.row, a.gh, 0);
		_Float16 *r1 = plane(a.out, a.row, a.gh, 1);

		r0[0] = (_Float16)(NAN);
		r1[0] = (_Float16)(INFINITY);
		r0[1] = (_Float16)(-INFINITY);
	}
	CHECK(ane_process(&a, &in, &out, NULL, 1.0f) == 0);
	CHECK(out_y[0] == 0);
	CHECK(out_y[1] == 255);
	CHECK(out_y[2] == 0);

	free(a.in);
	free(a.out);
	printf(fails ? "FAIL\n" : "PASS\n");
	return fails != 0;
}
