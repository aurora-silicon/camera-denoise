/* SPDX-License-Identifier: MIT */
/* Unit tests for the V4L2 M2M hardware framing scaler (src/framing/hw_scaler.c)
 * using mocked V4L2 device ioctls, mmap/munmap, poll, and glob. */
#include <errno.h>
#include <fcntl.h>
#include <glob.h>
#include <math.h>
#include <poll.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

#include <linux/videodev2.h>

#include "../src/framing/framing.h"
#include "../src/framing/hw_scaler.h"

static int fails;
#define CHECK(c) do { \
	if (!(c)) { \
		fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #c); \
		fails++; \
	} \
} while (0)

enum mock_kind {
	KIND_NONE = 0,
	KIND_NON_M2M,
	KIND_NO_CROP,
	KIND_SCALER,
	KIND_MSR20,
};

#define MOCK_FD_BASE 2000
#define MOCK_MAX_FDS 16

struct mock_dev {
	bool used;
	enum mock_kind kind;
	uint32_t w, h, bpl, size;
	struct v4l2_pix_format_mplane source, capture;
	bool mapped_out, mapped_cap;
	uint8_t ycbcr_enc, quantization;
	bool streaming_out, streaming_cap;
	struct v4l2_rect crop;
	void *out_mem[2];
	void *cap_mem[2];
	uint32_t queued_out, queued_cap;
	bool out_ready, cap_ready;
};

static struct mock_dev devs[MOCK_MAX_FDS];
static int live_fds;
static int live_maps;
static bool reject_live_selection;
static bool refuse_selection;
static bool fail_reqbufs;
static bool fail_querybuf_short;
static bool bad_fmt_resp;
static bool dqbuf_error_flag;
static int poll_eintr_once;
static int poll_timeout;
static uint32_t bpl_padding;
static _Atomic bool hold_job; /* jobs take until this is cleared, like powered-down hardware */
static int stat_s_selection;
static int stat_streamon;
static int stat_streamoff;
static int stat_qbuf;
static int stat_open;
static int stat_resize;
static bool use_msr20;
static enum fault_case {
	NO_ERROR, BAD_BUS, BAD_DRIVER, NO_STREAM, SELECT_IO_ERROR,
	STALE_COLOR, STALE_SIZE, SHORT_FRAME, WRONG_INDEX,
	WRONG_OFFSET, RELEASE_FAIL, GROW_FAIL
} fault;

static void mock_reset(void)
{
	for (int i = 0; i < MOCK_MAX_FDS; i++) {
		free(devs[i].out_mem[0]);
		free(devs[i].out_mem[1]);
		free(devs[i].cap_mem[0]);
		free(devs[i].cap_mem[1]);
	}
	memset(devs, 0, sizeof(devs));
	live_fds = 0;
	live_maps = 0;
	reject_live_selection = false;
	refuse_selection = false;
	fail_reqbufs = false;
	fail_querybuf_short = false;
	bad_fmt_resp = false;
	dqbuf_error_flag = false;
	poll_eintr_once = 0;
	poll_timeout = 0;
	bpl_padding = 0;
	atomic_store(&hold_job, false);
	stat_s_selection = 0;
	stat_streamon = 0;
	stat_streamoff = 0;
	stat_qbuf = 0;
	stat_open = 0;
	stat_resize = 0;
	use_msr20 = false;
	fault = NO_ERROR;
}

static struct mock_dev *fd_dev(int fd)
{
	int idx = fd - MOCK_FD_BASE;

	if (idx < 0 || idx >= MOCK_MAX_FDS || !devs[idx].used)
		return NULL;
	return &devs[idx];
}

static int mock_glob(const char *pattern, int flags,
		     int (*errfunc)(const char *, int), glob_t *pglob)
{
	static const char *const paths[] = {
		"/dev/video0",
		"/dev/video10",
		"/dev/video17",
	};

	(void)pattern;
	(void)flags;
	(void)errfunc;
	pglob->gl_pathc = 3;
	pglob->gl_pathv = calloc(4, sizeof(char *));
	for (size_t i = 0; i < 3; i++)
		pglob->gl_pathv[i] = strdup(paths[i]);
	return 0;
}

static void mock_globfree(glob_t *pglob)
{
	for (size_t i = 0; i < pglob->gl_pathc; i++)
		free(pglob->gl_pathv[i]);
	free(pglob->gl_pathv);
	memset(pglob, 0, sizeof(*pglob));
}

static int mock_open(const char *path, int flags, ...)
{
	enum mock_kind kind = KIND_NONE;

	(void)flags;
	stat_open++;
	if (!strcmp(path, "/dev/video0"))
		kind = KIND_NON_M2M;
	else if (!strcmp(path, "/dev/video10"))
		kind = KIND_NO_CROP;
	else if (!strcmp(path, "/dev/video17"))
		kind = use_msr20 ? KIND_MSR20 : KIND_SCALER;
	else {
		errno = ENOENT;
		return -1;
	}
	for (int i = 0; i < MOCK_MAX_FDS; i++) {
		if (!devs[i].used) {
			devs[i].used = true;
			devs[i].kind = kind;
			live_fds++;
			return MOCK_FD_BASE + i;
		}
	}
	errno = EMFILE;
	return -1;
}

static int mock_close(int fd)
{
	struct mock_dev *d = fd_dev(fd);

	if (!d) {
		errno = EBADF;
		return -1;
	}
	d->used = false;
	live_fds--;
	return 0;
}

/* Simple nearest-neighbor mock of hardware crop+scale on NV12 into cap_mem. */
static void run_mock_job(struct mock_dev *d)
{
	const uint8_t *src = d->out_mem[d->queued_out];
	uint8_t *dst = d->cap_mem[d->queued_cap];
	const uint32_t w = d->w, h = d->h, bpl = d->bpl;
	const uint32_t src_bpl = d->kind == KIND_MSR20 ? d->source.plane_fmt[0].bytesperline : bpl;
	const uint32_t src_h = d->kind == KIND_MSR20 ? d->source.height : h;
	const uint8_t *suv = src + (size_t)src_bpl * src_h;
	uint8_t *duv = dst + (size_t)bpl * h;

	for (uint32_t y = 0; y < h; y++) {
		uint32_t sy = (uint32_t)d->crop.top + (uint32_t)((uint64_t)y * d->crop.height / h);

		for (uint32_t x = 0; x < w; x++) {
			uint32_t sx = (uint32_t)d->crop.left +
				      (uint32_t)((uint64_t)x * d->crop.width / w);

			dst[(size_t)y * bpl + x] = src[(size_t)sy * src_bpl + sx];
		}
	}
	for (uint32_t y = 0; y < h / 2; y++) {
		uint32_t sy = (uint32_t)(d->crop.top / 2) +
			      (uint32_t)((uint64_t)y * (d->crop.height / 2) / (h / 2));

		for (uint32_t x = 0; x < w / 2; x++) {
			uint32_t sx = (uint32_t)(d->crop.left / 2) +
				      (uint32_t)((uint64_t)x * (d->crop.width / 2) / (w / 2));

			duv[(size_t)y * bpl + 2 * x] = suv[(size_t)sy * src_bpl + 2 * sx];
			duv[(size_t)y * bpl + 2 * x + 1] = suv[(size_t)sy * src_bpl + 2 * sx + 1];
		}
	}
	d->out_ready = true;
	d->cap_ready = true;
}

static int mock_ioctl(int fd, unsigned long req, void *arg)
{
	struct mock_dev *d = fd_dev(fd);

	if (!d) {
		errno = EBADF;
		return -1;
	}
	switch (req) {
	case VIDIOC_QUERYCAP: {
		struct v4l2_capability *cap = arg;

		cap->device_caps = d->kind == KIND_NON_M2M
			? V4L2_CAP_VIDEO_CAPTURE
			: V4L2_CAP_VIDEO_M2M_MPLANE;
		if (d->kind == KIND_MSR20) {
			cap->capabilities = V4L2_CAP_DEVICE_CAPS;
			if (fault != NO_STREAM)
				cap->device_caps |= V4L2_CAP_STREAMING;
			strcpy((char *)cap->driver, fault == BAD_DRIVER ? "other" : "apple-scaler");
			strcpy((char *)cap->card, "Apple scaler/CSC");
			strcpy((char *)cap->bus_info, fault == BAD_BUS ?
			       "platform:other" : "platform:505000000.scaler");
		}
		return 0;
	}
	case VIDIOC_ENUM_FMT: {
		struct v4l2_fmtdesc *f = arg;

		if (f->index == 0) {
			f->pixelformat = V4L2_PIX_FMT_NV12;
			return 0;
		}
		errno = EINVAL;
		return -1;
	}
	case VIDIOC_S_FMT: {
		struct v4l2_format *f = arg;

		if (bad_fmt_resp) {
			f->fmt.pix_mp.width = 0;
			return 0;
		}
		if (d->kind == KIND_MSR20) {
			struct v4l2_pix_format_mplane *p = &f->fmt.pix_mp;
			uint32_t stride = (p->width + 127u) & ~127u;

			CHECK(!d->mapped_out && !d->mapped_cap);
			CHECK(!d->streaming_out && !d->streaming_cap);
			CHECK(p->pixelformat == V4L2_PIX_FMT_NV12 && p->num_planes == 1);
			p->plane_fmt[0].bytesperline = stride;
			p->plane_fmt[0].sizeimage = stride * (p->height + p->height / 2);
			if (f->type == V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE) {
				d->source = *p;
				d->crop = (struct v4l2_rect){ 0, 0, p->width, p->height };
			} else {
				CHECK(p->width <= 4 * d->source.width && p->height <= 4 * d->source.height);
				CHECK(p->ycbcr_enc == d->source.ycbcr_enc);
				CHECK(p->quantization == d->source.quantization);
				d->capture = *p;
				d->w = p->width;
				d->h = p->height;
				d->bpl = stride;
				d->size = p->plane_fmt[0].sizeimage;
			}
			return 0;
		}
		d->w = f->fmt.pix_mp.width;
		d->h = f->fmt.pix_mp.height;
		d->bpl = d->w + bpl_padding;
		d->size = d->bpl * (d->h + d->h / 2);
		d->ycbcr_enc = f->fmt.pix_mp.ycbcr_enc;
		d->quantization = f->fmt.pix_mp.quantization;
		f->fmt.pix_mp.plane_fmt[0].bytesperline = d->bpl;
		f->fmt.pix_mp.plane_fmt[0].sizeimage = d->size;
		return 0;
	}
	case VIDIOC_G_FMT: {
		struct v4l2_format *f = arg;

		CHECK(d->kind == KIND_MSR20);
		f->fmt.pix_mp = f->type == V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE ?
			d->source : d->capture;
		if (fault == STALE_SIZE)
			f->fmt.pix_mp.width += 2;
		if (fault == STALE_COLOR)
			f->fmt.pix_mp.quantization = V4L2_QUANTIZATION_DEFAULT;
		return 0;
	}
	case VIDIOC_G_SELECTION: {
		if (d->kind == KIND_MSR20 && fault == SELECT_IO_ERROR) {
			errno = EIO;
			return -1;
		}
		struct v4l2_selection *s = arg;

		if (d->kind != KIND_SCALER) {
			errno = ENOTTY;
			return -1;
		}
		if (s->type == V4L2_BUF_TYPE_VIDEO_OUTPUT &&
		    s->target == V4L2_SEL_TGT_CROP_BOUNDS) {
			s->r = (struct v4l2_rect){ 0, 0, d->w, d->h };
			return 0;
		}
		errno = EINVAL;
		return -1;
	}
	case VIDIOC_S_SELECTION: {
		struct v4l2_selection *s = arg;

		stat_s_selection++;
		if (d->kind != KIND_SCALER) {
			errno = ENOTTY;
			return -1;
		}
		if (refuse_selection) {
			errno = EINVAL;
			return -1;
		}
		if (reject_live_selection && (d->streaming_out || d->streaming_cap)) {
			errno = EBUSY;
			return -1;
		}
		if (s->r.width < 64 || s->r.height < 64 ||
		    d->w > 4 * s->r.width || d->h > 4 * s->r.height) {
			errno = EINVAL;
			return -1;
		}
		d->crop = s->r;
		return 0;
	}
	case VIDIOC_REQBUFS: {
		struct v4l2_requestbuffers *rb = arg;

		if (d->kind == KIND_MSR20) {
			bool *mapped = rb->type == V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE ?
				&d->mapped_out : &d->mapped_cap;

			if (!rb->count) {
				CHECK(!live_maps && !d->streaming_cap && !d->streaming_out);
				if (fault == RELEASE_FAIL) {
					errno = EBUSY;
					return -1;
				}
				*mapped = false;
				return 0;
			}
			if (fault == GROW_FAIL && rb->type == V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE) {
				errno = ENOMEM;
				return -1;
			}
			CHECK(!*mapped);
			*mapped = true;
			if (rb->type == V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE)
				stat_resize++;
		}
		if (fail_reqbufs) {
			errno = ENOMEM;
			return -1;
		}
		rb->count = 2;
		return 0;
	}
	case VIDIOC_QUERYBUF: {
		struct v4l2_buffer *b = arg;

		b->m.planes[0].length = fail_querybuf_short ? d->size - 1 : d->size;
		if (d->kind == KIND_MSR20 && b->type == V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE)
			b->m.planes[0].length = d->source.plane_fmt[0].sizeimage;
		b->m.planes[0].m.mem_offset =
			(b->type == V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE ? 0x10000000u : 0x20000000u) +
			b->index * 0x1000000u;
		return 0;
	}
	case VIDIOC_STREAMON: {
		int *t = arg;

		stat_streamon++;
		if (*t == V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE)
			d->streaming_out = true;
		else
			d->streaming_cap = true;
		return 0;
	}
	case VIDIOC_STREAMOFF: {
		int *t = arg;

		stat_streamoff++;
		if (*t == V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE)
			d->streaming_out = false;
		else
			d->streaming_cap = false;
		return 0;
	}
	case VIDIOC_QBUF: {
		struct v4l2_buffer *b = arg;

		stat_qbuf++;
		if (d->kind == KIND_MSR20) {
			CHECK(d->mapped_out && d->mapped_cap && d->streaming_out && d->streaming_cap);
			CHECK(b->m.planes[0].data_offset == 0);
			CHECK(b->m.planes[0].bytesused == (b->type == V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE ?
			      d->source.plane_fmt[0].sizeimage : 0));
		}
		if (b->type == V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE) {
			d->queued_cap = b->index;
		} else {
			d->queued_out = b->index;
			while (atomic_load(&hold_job))
				usleep(100);
			run_mock_job(d);
		}
		return 0;
	}
	case VIDIOC_DQBUF: {
		struct v4l2_buffer *b = arg;

		if (poll_timeout > 0) {
			errno = EAGAIN;
			return -1;
		}
		if (poll_eintr_once > 0) {
			poll_eintr_once--;
			errno = EAGAIN;
			return -1;
		}
		if (b->type == V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE) {
			b->index = d->queued_cap;
			d->cap_ready = false;
		} else {
			b->index = d->queued_out;
			d->out_ready = false;
		}
		if (d->kind == KIND_MSR20) {
			b->m.planes[0].bytesused = b->type == V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE ?
				d->source.plane_fmt[0].sizeimage : d->size;
			if (fault == SHORT_FRAME)
				b->m.planes[0].bytesused--;
			if (fault == WRONG_OFFSET)
				b->m.planes[0].data_offset = 2;
			if (fault == WRONG_INDEX)
				b->index ^= 1;
		}
		if (dqbuf_error_flag)
			b->flags = V4L2_BUF_FLAG_ERROR;
		return 0;
	}
	default:
		errno = ENOTTY;
		return -1;
	}
}

static void *mock_mmap(void *addr, size_t len, int prot, int flags, int fd, off_t off)
{
	struct mock_dev *d = fd_dev(fd);
	uint32_t idx = (uint32_t)((off & 0x0fffffff) / 0x1000000u);
	void *p;

	(void)addr;
	(void)prot;
	(void)flags;
	if (!d || idx >= 2)
		return MAP_FAILED;
	p = calloc(1, len);
	if (!p)
		return MAP_FAILED;
	if ((off & 0xf0000000u) == 0x10000000u)
		d->out_mem[idx] = p;
	else
		d->cap_mem[idx] = p;
	live_maps++;
	return p;
}

static int mock_munmap(void *addr, size_t len)
{
	(void)len;
	for (int i = 0; i < MOCK_MAX_FDS; i++) {
		for (int j = 0; j < 2; j++) {
			if (devs[i].out_mem[j] == addr)
				devs[i].out_mem[j] = NULL;
			if (devs[i].cap_mem[j] == addr)
				devs[i].cap_mem[j] = NULL;
		}
	}
	free(addr);
	live_maps--;
	return 0;
}

static int mock_poll(struct pollfd *fds, nfds_t nfds, int timeout)
{
	(void)fds;
	(void)nfds;
	(void)timeout;
	if (poll_timeout > 0)
		return 0;
	if (poll_eintr_once == 0) {
		errno = EINTR;
		poll_eintr_once = -1;
		return -1;
	}
	return 1;
}

#define glob mock_glob
#define globfree mock_globfree
#define open mock_open
#define close mock_close
#define ioctl mock_ioctl
#define mmap mock_mmap
#define munmap mock_munmap
#define poll mock_poll
#include "../src/framing/hw_scaler.c"
#include "../src/framing/framing.c"
#undef glob
#undef globfree
#undef open
#undef close
#undef ioctl
#undef mmap
#undef munmap
#undef poll

static void wait_woken(struct cdn_scaler *s)
{
	while (cdn_hw_scaler_active(s->hw) && s->hw->waking && !atomic_load(&s->hw->woke))
		usleep(100);
}

static void fill_pattern(uint8_t *buf, uint32_t w, uint32_t h)
{
	size_t luma = (size_t)w * h;

	for (uint32_t y = 0; y < h; y++)
		for (uint32_t x = 0; x < w; x++)
			buf[(size_t)y * w + x] = (uint8_t)((x + y * 3) & 0xff);
	for (uint32_t y = 0; y < h / 2; y++)
		for (uint32_t x = 0; x < w / 2; x++) {
			buf[luma + (size_t)y * w + 2 * x] = (uint8_t)(40 + (x & 0x7f));
			buf[luma + (size_t)y * w + 2 * x + 1] = (uint8_t)(180 - (y & 0x7f));
		}
}

static void test_live_crop_and_cache(void)
{
	mock_reset();
	unsetenv("CDN_FRAMING_NO_HW_SCALER");
	bpl_padding = 64; /* exercise stride pack/unpack */
	const uint32_t w = 640, h = 480;
	const size_t bytes = (size_t)w * h * 3 / 2;
	uint8_t *in = calloc(1, bytes), *out = calloc(1, bytes);

	fill_pattern(in, w, h);
	struct cdn_hw_scaler *hw = cdn_hw_scaler_open(w, h, 709, 1);

	CHECK(hw != NULL);
	CHECK(cdn_hw_scaler_active(hw));
	CHECK(live_fds == 1 && live_maps == 4);
	/* Identity window: fast memcpy, 0 QBUF ioctls. */
	int s_before = stat_s_selection, q_before = stat_qbuf;

	CHECK(cdn_hw_scaler_crop_scale(hw, in, out, &(struct cdn_window){ 0, 0, w, h }) == 0);
	CHECK(memcmp(in, out, bytes) == 0);
	CHECK(stat_s_selection == s_before && stat_qbuf == q_before);

	/* Live streaming crop update (no STREAMOFF/STREAMON). */
	int off_before = stat_streamoff;
	struct cdn_window win = { 160.4, 120.2, 320.1, 240.3 };

	CHECK(cdn_hw_scaler_crop_scale(hw, in, out, &win) == 0);
	CHECK(cdn_hw_scaler_live_crop(hw));
	CHECK(stat_streamoff == off_before);
	CHECK(stat_s_selection == s_before + 1);
	CHECK(stat_qbuf == q_before + 2);
	/* Top-left output sample came from crop (160, 120). */
	CHECK(out[0] == in[120 * w + 160]);

	/* Same crop on next frame: cached, no extra S_SELECTION. */
	CHECK(cdn_hw_scaler_crop_scale(hw, in, out, &win) == 0);
	CHECK(stat_s_selection == s_before + 1);

	/* Out-of-bounds crop (>4x zoom) returns -ERANGE and keeps hw active. */
	CHECK(cdn_hw_scaler_crop_scale(hw, in, out, &(struct cdn_window){ 0, 0, 100, 80 }) == -ERANGE);
	CHECK(cdn_hw_scaler_active(hw));

	/* Next valid crop still works on hardware. */
	CHECK(cdn_hw_scaler_crop_scale(hw, in, out, &(struct cdn_window){ 80, 60, 480, 360 }) == 0);
	CHECK(out[0] == in[60 * w + 80]);

	cdn_hw_scaler_close(hw);
	CHECK(live_fds == 0 && live_maps == 0);
	free(in);
	free(out);
}

static void test_ebusy_stream_toggle_fallback(void)
{
	mock_reset();
	reject_live_selection = true;
	const uint32_t w = 640, h = 480;
	const size_t bytes = (size_t)w * h * 3 / 2;
	uint8_t *in = calloc(1, bytes), *out = calloc(1, bytes);

	fill_pattern(in, w, h);
	struct cdn_hw_scaler *hw = cdn_hw_scaler_open(w, h, 601, 0);

	CHECK(hw != NULL);
	int off0 = stat_streamoff, on0 = stat_streamon;

	CHECK(cdn_hw_scaler_crop_scale(hw, in, out, &(struct cdn_window){ 80, 60, 320, 240 }) == 0);
	CHECK(!cdn_hw_scaler_live_crop(hw));
	CHECK(stat_streamoff == off0 + 2);
	CHECK(stat_streamon == on0 + 2);
	CHECK(out[0] == in[60 * w + 80]);

	/* Second crop change goes straight to stream-toggle without an extra EBUSY S_SELECTION. */
	int s1 = stat_s_selection;

	CHECK(cdn_hw_scaler_crop_scale(hw, in, out, &(struct cdn_window){ 40, 20, 320, 240 }) == 0);
	CHECK(stat_s_selection == s1 + 1);
	CHECK(out[0] == in[20 * w + 40]);

	cdn_hw_scaler_close(hw);
	CHECK(live_fds == 0 && live_maps == 0);
	free(in);
	free(out);
}

static void test_disable_and_error_cleanup(void)
{
	mock_reset();
	setenv("CDN_FRAMING_NO_HW_SCALER", "1", 1);
	CHECK(cdn_hw_scaler_open(640, 480, 709, 0) == NULL);
	CHECK(stat_open == 0);
	unsetenv("CDN_FRAMING_NO_HW_SCALER");

	/* Too small for hardware: skipped without opening devices. */
	CHECK(cdn_hw_scaler_open(64, 48, 709, 0) == NULL);
	CHECK(stat_open == 0);

	/* REQBUFS failure cleans up fd cleanly. */
	fail_reqbufs = true;
	CHECK(cdn_hw_scaler_open(640, 480, 709, 0) == NULL);
	CHECK(live_fds == 0 && live_maps == 0);
	fail_reqbufs = false;

	/* QUERYBUF short plane cleans up fd + prior mmaps cleanly. */
	fail_querybuf_short = true;
	CHECK(cdn_hw_scaler_open(640, 480, 709, 0) == NULL);
	CHECK(live_fds == 0 && live_maps == 0);
	fail_querybuf_short = false;

	/* Bad format response cleans up fd cleanly. */
	bad_fmt_resp = true;
	CHECK(cdn_hw_scaler_open(640, 480, 709, 0) == NULL);
	CHECK(live_fds == 0 && live_maps == 0);
	bad_fmt_resp = false;

	/* poll EINTR retries cleanly, then V4L2_BUF_FLAG_ERROR disables hw cleanly. */
	const uint32_t w = 640, h = 480;
	const size_t bytes = (size_t)w * h * 3 / 2;
	uint8_t *in = calloc(1, bytes), *out = calloc(1, bytes);
	struct cdn_hw_scaler *hw = cdn_hw_scaler_open(w, h, 709, 0);

	CHECK(hw != NULL);
	poll_eintr_once = 1;
	CHECK(cdn_hw_scaler_crop_scale(hw, in, out, &(struct cdn_window){ 80, 60, 320, 240 }) == 0);
	CHECK(cdn_hw_scaler_active(hw));

	dqbuf_error_flag = true;
	CHECK(cdn_hw_scaler_crop_scale(hw, in, out, &(struct cdn_window){ 80, 60, 320, 240 }) == -EIO);
	CHECK(!cdn_hw_scaler_active(hw));
	CHECK(live_fds == 0 && live_maps == 0);
	cdn_hw_scaler_close(hw);
	free(in);
	free(out);
}

/* Verify the reviewer's smoothness and drift constraints on a 1920x1080 30 fps
 * Center Stage sequence: pan a face from x=0.40 to 0.52, let it settle onto
 * hardware, then zoom by shrinking the face from w=0.10 to 0.075 and settle
 * again. Moving frames must stay on the sub-pixel CPU path, hardware must
 * engage once stationary, and the drift between rendered and requested window
 * must never step by more than 0.30 output pixels between consecutive frames.
 */
static void test_smooth_pan_zoom_and_drift_limit(void)
{
	const uint32_t w = 1920, h = 1080;
	const uint64_t dt_ns = 33333333ULL; /* 30 fps */
	struct cdn_framing_params p;
	struct cdn_framer f;
	struct cdn_scaler s;

	mock_reset();
	cdn_framing_params_default(&p);
	cdn_framer_init(&f, &p, w, h, 1.0f, 3.0f, 1.5f, 0.0f);
	CHECK(cdn_scaler_init_hw(&s, w, h, 709, 0) == 0);
	CHECK(cdn_scaler_using_hw(&s) == 1);

	/* Fixed scene point on the initial face centre (x=0.45, y=0.45). */
	const double pt_x = 0.45 * w, pt_y = 0.45 * h;
	double prev_err_l = 0, prev_err_r = 0, prev_err_t = 0, prev_err_b = 0;
	int have_err = 0;
	unsigned moving_hw = 0, settled_hw = 0;
	double max_step_err = 0.0, max_pan_zoom_pt_err = 0.0;
	struct cdn_window prev_req = { 0 };
	int have_req = 0;

	uint64_t pts = 0;
	for (int frame = 0; frame < 420; frame++, pts += dt_ns) {
		struct cdn_face face;

		if (frame < 90) {
			/* Initial face at x=0.40, w=0.10 until settled */
			face = (struct cdn_face){ 0.40f, 0.40f, 0.10f, 0.16f, 0.95f };
		} else if (frame < 210) {
			/* Pan face from 0.40 to 0.52 and let it settle */
			face = (struct cdn_face){ 0.52f, 0.40f, 0.10f, 0.16f, 0.95f };
		} else {
			/* Shrink face from 0.10 to 0.075 (zoom in) and settle */
			face = (struct cdn_face){ 0.5325f, 0.42f, 0.075f, 0.12f, 0.95f };
		}
		if (frame % 3 == 0)
			cdn_framer_faces(&f, &face, 1, pts);

		struct cdn_window req, eff;

		cdn_framer_step(&f, pts, &req);
		int use_hw = cdn_scaler_select_window(&s, &req, &eff);
		int moving = have_req && !win_close(&req, &prev_req, 1e-3);

		/* This loop is far faster than a camera: let the wake-up finish. */
		wait_woken(&s);

		if (moving && use_hw)
			moving_hw++;
		if (!moving && use_hw)
			settled_hw++;

		/* Output-pixel error of all 4 edges relative to requested window. */
		double sx = (double)w / req.w, sy = (double)h / req.h;
		double err_l = (eff.x - req.x) * sx;
		double err_r = ((eff.x + eff.w) - (req.x + req.w)) * sx;
		double err_t = (eff.y - req.y) * sy;
		double err_b = ((eff.y + eff.h) - (req.y + req.h)) * sy;

		if (have_err) {
			double d = fmax(fmax(fabs(err_l - prev_err_l), fabs(err_r - prev_err_r)),
					fmax(fabs(err_t - prev_err_t), fabs(err_b - prev_err_b)));
			if (d > max_step_err)
				max_step_err = d;
		}
		prev_err_l = err_l;
		prev_err_r = err_r;
		prev_err_t = err_t;
		prev_err_b = err_b;
		have_err = 1;

		/* Fixed-point drift during active pan tail and zoom (after initial settle). */
		if (moving && (frame >= 100 && frame < 190)) {
			double out_req = (pt_x - req.x) / req.w * w;
			double out_eff = (pt_x - eff.x) / eff.w * w;
			double pe = fabs(out_eff - out_req);
			if (pe > max_pan_zoom_pt_err)
				max_pan_zoom_pt_err = pe;
		}
		(void)pt_y;

		/* Total drift on every frame stays within 1 source pixel per edge. */
		CHECK(fabs(eff.x - req.x) <= 1.0 + 1e-6);
		CHECK(fabs((eff.x + eff.w) - (req.x + req.w)) <= 1.0 + 1e-6);
		CHECK(fabs(eff.y - req.y) <= 1.0 + 1e-6);
		CHECK(fabs((eff.y + eff.h) - (req.y + req.h)) <= 1.0 + 1e-6);

		prev_req = req;
		have_req = 1;
	}

	CHECK(moving_hw == 0);
	CHECK(settled_hw > 100);
	CHECK(max_step_err <= 0.30);
	CHECK(max_pan_zoom_pt_err <= 0.50);

	cdn_scaler_free(&s);
	CHECK(live_fds == 0 && live_maps == 0);
}

/* Waking the hardware takes about 100 ms. The frames of that time come from the
 * CPU, in the same window, and none of them waits: here the wake-up never ends
 * before the test says so, and waiting for it would hang. */
static void test_wake_in_background(void)
{
	const uint32_t w = 640, h = 480;
	const struct cdn_window win = { 100, 60, 320, 240 }, all = { 0, 0, 640, 480 };
	uint8_t *in = malloc(w * h * 3 / 2), *out = malloc(w * h * 3 / 2);
	struct cdn_window eff;
	struct cdn_scaler s;

	CHECK(in && out);
	fill_pattern(in, w, h);
	mock_reset();
	atomic_store(&hold_job, true);
	CHECK(cdn_scaler_init_hw(&s, w, h, 709, 0) == 0);
	/* A whole frame is copied: no reason to wake anything. */
	for (int i = 0; i < 5; i++)
		cdn_nv12_crop_scale(&s, in, out, &all);
	CHECK(!s.hw->waking);
	for (int i = 0; i < 20; i++) {
		cdn_nv12_crop_scale(&s, in, out, &win);
		CHECK(!s.hw_engaged && win_close(&s.cur_win, &win, 1.0));
	}
	CHECK(s.hw->waking && win_close(&s.cur_win, &win, 1e-6));
	atomic_store(&hold_job, false);
	wait_woken(&s);
	cdn_nv12_crop_scale(&s, in, out, &win);
	CHECK(s.hw_engaged && !s.hw->waking && win_close(&s.cur_win, &win, 1e-6));

	/* Idle for longer than it stays powered: the CPU again, then back. */
	s.hw->last_use -= 2 * HW_AWAKE_MS;
	CHECK(cdn_scaler_select_window(&s, &win, &eff) == 0 && win_close(&eff, &win, 1e-6));
	wait_woken(&s);
	CHECK(cdn_scaler_select_window(&s, &win, &eff) == 1);

	/* A crop the device refuses is no reason to wake it for every frame: the
	 * frame falls back to the CPU, the hardware stays in use. */
	s.hw->last_use -= 2 * HW_AWAKE_MS;
	refuse_selection = true;
	const struct cdn_window other = { 120, 60, 320, 240 };
	for (int i = 0; i < 20 && !s.hw->waking; i++)
		cdn_nv12_crop_scale(&s, in, out, &other);
	CHECK(s.hw->waking);
	wait_woken(&s);
	for (int i = 0; i < 5; i++) {
		cdn_nv12_crop_scale(&s, in, out, &other);
		CHECK(!s.hw->waking);
	}
	refuse_selection = false;
	cdn_nv12_crop_scale(&s, in, out, &win);
	CHECK(cdn_scaler_using_hw(&s) == 1);
	for (int i = 0; i < 20 && !s.hw_engaged; i++) {
		cdn_nv12_crop_scale(&s, in, out, &win);
		wait_woken(&s);
	}
	CHECK(s.hw_engaged);

	/* A device that fails while waking up stays off. */
	s.hw->last_use -= 2 * HW_AWAKE_MS;
	dqbuf_error_flag = true;
	CHECK(cdn_scaler_select_window(&s, &win, &eff) == 0);
	wait_woken(&s);
	CHECK(cdn_scaler_select_window(&s, &win, &eff) == 0);
	CHECK(cdn_scaler_using_hw(&s) == 0);
	cdn_scaler_free(&s);
	CHECK(live_fds == 0 && live_maps == 0);

	/* Closed in the middle of waking up. */
	mock_reset();
	atomic_store(&hold_job, true);
	CHECK(cdn_scaler_init_hw(&s, w, h, 709, 0) == 0);
	for (int i = 0; i < 10; i++)
		cdn_nv12_crop_scale(&s, in, out, &win);
	CHECK(s.hw->waking);
	atomic_store(&hold_job, false);
	cdn_scaler_free(&s);
	CHECK(live_fds == 0 && live_maps == 0);
	free(in);
	free(out);
}

/* T8132 uses full-frame NV12 input with 128-byte-aligned rows. The mock
 * resize uses nearest neighbor, so exercise every byte of both planes.
 * This verifies packing and queue order, not the silicon's filter response. */
static void check_msr20_pixels(const uint8_t *in, const uint8_t *out,
			       uint32_t x, uint32_t y, uint32_t w, uint32_t h)
{
	unsigned wrong = 0;

	for (unsigned j = 0; j < 208; j++) {
		for (unsigned i = 0; i < 336; i++) {
			unsigned from = (y + j * h / 208) * 336 + x + i * w / 336;
			wrong += out[j * 336 + i] != in[from];
		}
	}
	for (unsigned j = 0; j < 104; j++) {
		for (unsigned i = 0; i < 336; i += 2) {
			unsigned from = (208 + y / 2 + j * h / 208) * 336 + x + 2 * (i * w / 672);
			unsigned to = (208 + j) * 336 + i;
			wrong += out[to] != in[from];
			wrong += out[to + 1] != in[from + 1];
		}
	}
	CHECK(wrong == 0);
}

static void test_msr20(void)
{
	const unsigned w = 336, h = 208, n = w * h * 3 / 2;
	uint8_t *in = calloc(1, n), *out = calloc(1, n), *ref = calloc(1, n);
	struct cdn_window crop = { 54, 22, 168, 104 };
	struct cdn_window zoom = { 36, 18, 264, 176 };
	struct cdn_scaler s, cpu;

	CHECK(in && out && ref);
	fill_pattern(in, w, h);
	mock_reset();
	use_msr20 = true;
	unsetenv("CDN_FRAMING_MSR20_PACK");
	CHECK(!cdn_hw_scaler_open(w, h, 709, 1));
	CHECK(!live_fds && !live_maps && !stat_qbuf);
	setenv("CDN_FRAMING_MSR20_PACK", "1", 1);
	setenv("CDN_FRAMING_NO_HW_SCALER", "1", 1);
	CHECK(!cdn_hw_scaler_open(w, h, 709, 1));
	unsetenv("CDN_FRAMING_NO_HW_SCALER");
	for (fault = BAD_BUS; fault <= SELECT_IO_ERROR; fault++) {
		CHECK(!cdn_hw_scaler_open(w, h, 709, 1));
		CHECK(!live_fds && !live_maps && !stat_qbuf);
	}
	fault = NO_ERROR;
	CHECK(!cdn_scaler_init_hw(&s, w, h, 709, 1));
	CHECK(!cdn_scaler_init(&cpu, w, h));
	CHECK(cdn_scaler_using_hw(&s) && live_fds == 1 && !live_maps);
	if (!s.hw)
		exit(1);
	/* First settled frame wakes the scaler in the background; second uses it. */
	cdn_nv12_crop_scale(&s, in, out, &crop);
	wait_woken(&s);
	CHECK(stat_qbuf == 2 && stat_resize == 1 && !stat_s_selection);
	cdn_nv12_crop_scale(&s, in, out, &crop);
	CHECK(stat_qbuf == 4 && stat_resize == 1 && !stat_s_selection);
	CHECK(s.hw->out_bpl == 256 && s.hw->cap_bpl == 384);
	CHECK(!cdn_hw_scaler_live_crop(s.hw));
	check_msr20_pixels(in, out, 54, 22, 168, 104);

	/* Sub-pixel movement must stay bit-identical to the CPU. */
	for (unsigned step = 1; step <= 8; step++) {
		crop.x = 54 + step / 4.0;
		cdn_nv12_crop_scale(&cpu, in, ref, &crop);
		cdn_nv12_crop_scale(&s, in, out, &crop);
		CHECK(!memcmp(out, ref, n) && stat_qbuf == 4);
	}
	cdn_nv12_crop_scale(&s, in, out, &crop);
	CHECK(stat_qbuf == 4);
	cdn_nv12_crop_scale(&s, in, out, &crop);
	CHECK(stat_qbuf == 6 && stat_resize == 1 && !stat_streamoff);
	check_msr20_pixels(in, out, 56, 22, 168, 104);

	CHECK(!cdn_hw_scaler_crop_scale(s.hw, in, out, &zoom));
	CHECK(stat_qbuf == 8 && stat_resize == 2 && stat_streamoff == 2);
	CHECK(s.hw->out_bpl == 384 && s.hw->cap_bpl == 384);
	check_msr20_pixels(in, out, 36, 18, 264, 176);
	CHECK(cdn_hw_scaler_crop_scale(s.hw, in, out,
	      &(struct cdn_window){ 0, 0, 64, 64 }) == -ERANGE);
	CHECK(stat_qbuf == 8 && cdn_hw_scaler_active(s.hw));
	CHECK(!cdn_hw_scaler_crop_scale(s.hw, in, out,
	      &(struct cdn_window){ 0, 0, w, h }));
	CHECK(!memcmp(in, out, n) && stat_qbuf == 8);
	fault = RELEASE_FAIL;
	CHECK(cdn_hw_scaler_crop_scale(s.hw, in, out, &crop) == -EIO);
	CHECK(!live_fds && !live_maps && !cdn_scaler_using_hw(&s));
	cdn_scaler_free(&s);

	for (unsigned i = STALE_COLOR; i <= GROW_FAIL + 2; i++) {
		if (i == RELEASE_FAIL)
			continue;
		mock_reset();
		use_msr20 = true;
		if (i == GROW_FAIL + 1)
			poll_timeout = 1;
		else if (i == GROW_FAIL + 2)
			dqbuf_error_flag = true;
		else
			fault = (enum fault_case)i;
		CHECK(!cdn_scaler_init_hw(&s, w, h, 601, 0));
		CHECK(cdn_scaler_using_hw(&s));
		memset(out, 0, n);
		cdn_nv12_crop_scale(&s, in, out, &crop);
		wait_woken(&s);
		cdn_nv12_crop_scale(&s, in, out, &crop);
		cdn_nv12_crop_scale(&cpu, in, ref, &crop);
		CHECK(!memcmp(out, ref, n));
		CHECK(!live_fds && !live_maps && !cdn_scaler_using_hw(&s));
		int jobs = stat_qbuf;
		cdn_nv12_crop_scale(&s, in, out, &crop);
		CHECK(!memcmp(out, ref, n) && jobs == stat_qbuf && !stat_s_selection);
		cdn_scaler_free(&s);
	}
	fill_pattern(ref, w, h);
	CHECK(!memcmp(in, ref, n));
	cdn_scaler_free(&cpu);
	unsetenv("CDN_FRAMING_MSR20_PACK");
	free(in);
	free(out);
	free(ref);
}

int main(void)
{
	test_wake_in_background();
	test_live_crop_and_cache();
	test_ebusy_stream_toggle_fallback();
	test_disable_and_error_cleanup();
	test_smooth_pan_zoom_and_drift_limit();
	test_msr20();
	if (fails)
		fprintf(stderr, "%d failures\n", fails);
	return fails != 0;
}
