/* SPDX-License-Identifier: MIT */
#include "hw_scaler.h"
#include "framing.h"

#include <errno.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

#if defined(__linux__)
#include <fcntl.h>
#include <glob.h>
#include <poll.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>
#include <linux/videodev2.h>

#define HW_NBUF 2u
#define HW_TIMEOUT_MS 200
/* The M5's apple-scaler powers down after 1000 ms without a job. */
#define HW_AWAKE_MS 500
#define HW_MIN_CROP 64u
#define HW_MAX_RATIO 4u
#define HW_OUTQ V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE
#define HW_CAPQ V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE

struct cdn_hw_scaler {
	int fd;
	uint32_t w, h;
	uint32_t out_bpl, cap_bpl;
	uint32_t out_size, cap_size;
	void *out_buf[HW_NBUF];
	void *cap_buf[HW_NBUF];
	size_t out_len[HW_NBUF];
	size_t cap_len[HW_NBUF];
	struct v4l2_rect bounds;
	struct v4l2_rect last_crop;
	bool streaming;
	bool needs_stream_toggle;
	bool live_crop_seen;
	bool packed_crop;
	uint32_t matrix, full_range;
	bool failed;
	uint32_t next;
	int64_t last_use; /* monotonic_ms() of the last finished job, 0 = none */
	/* While waking, only the waker thread touches the device. */
	bool waking;
	pthread_t waker;
	_Atomic bool woke;
	int wake_err;
	struct v4l2_rect wake_crop;
};

static int xioctl(int fd, unsigned long req, void *arg)
{
	int r;

	do
		r = ioctl(fd, req, arg);
	while (r < 0 && errno == EINTR);
	return r;
}

static bool supports_fmt(int fd, uint32_t type, uint32_t fourcc)
{
	struct v4l2_fmtdesc d = { .type = type };

	for (d.index = 0; !xioctl(fd, VIDIOC_ENUM_FMT, &d); d.index++)
		if (d.pixelformat == fourcc)
			return true;
	return false;
}

static int set_nv12_fmt(int fd, uint32_t type, uint32_t w, uint32_t h,
			uint32_t matrix, uint32_t full_range,
			uint32_t *bpl_out, uint32_t *size_out)
{
	struct v4l2_format f = { .type = type };
	uint32_t enc = matrix == 601 ? V4L2_YCBCR_ENC_601 : V4L2_YCBCR_ENC_709;
	uint32_t quant = full_range ? V4L2_QUANTIZATION_FULL_RANGE
				    : V4L2_QUANTIZATION_LIM_RANGE;

	f.fmt.pix_mp.width = w;
	f.fmt.pix_mp.height = h;
	f.fmt.pix_mp.pixelformat = V4L2_PIX_FMT_NV12;
	f.fmt.pix_mp.num_planes = 1;
	f.fmt.pix_mp.field = V4L2_FIELD_NONE;
	f.fmt.pix_mp.colorspace = matrix == 601 ? V4L2_COLORSPACE_SMPTE170M
						: V4L2_COLORSPACE_REC709;
	f.fmt.pix_mp.ycbcr_enc = (uint8_t)enc;
	f.fmt.pix_mp.quantization = (uint8_t)quant;
	if (xioctl(fd, VIDIOC_S_FMT, &f))
		return -errno;
	if (f.fmt.pix_mp.pixelformat != V4L2_PIX_FMT_NV12 ||
	    f.fmt.pix_mp.num_planes != 1 ||
	    f.fmt.pix_mp.width != w || f.fmt.pix_mp.height != h)
		return -EINVAL;
	uint32_t bpl = f.fmt.pix_mp.plane_fmt[0].bytesperline;
	uint64_t need = (uint64_t)bpl * ((uint64_t)h + (uint64_t)h / 2);

	if (bpl < w || f.fmt.pix_mp.plane_fmt[0].sizeimage < need)
		return -EINVAL;
	*bpl_out = bpl;
	*size_out = f.fmt.pix_mp.plane_fmt[0].sizeimage;
	return 0;
}

static int setup_mmap_queue(struct cdn_hw_scaler *hw, uint32_t type)
{
	struct v4l2_requestbuffers rb = {
		.count = HW_NBUF,
		.type = type,
		.memory = V4L2_MEMORY_MMAP,
	};
	uint32_t need = type == HW_OUTQ ? hw->out_size : hw->cap_size;

	if (xioctl(hw->fd, VIDIOC_REQBUFS, &rb) || rb.count < HW_NBUF)
		return -ENOMEM;
	for (uint32_t i = 0; i < HW_NBUF; i++) {
		struct v4l2_plane pl = { 0 };
		struct v4l2_buffer b = {
			.type = type,
			.memory = V4L2_MEMORY_MMAP,
			.index = i,
			.m.planes = &pl,
			.length = 1,
		};
		void *p;

		if (xioctl(hw->fd, VIDIOC_QUERYBUF, &b))
			return -errno;
		if (pl.length == 0 || pl.length < need)
			return -EINVAL;
		p = mmap(NULL, pl.length, PROT_READ | PROT_WRITE, MAP_SHARED,
			 hw->fd, pl.m.mem_offset);
		if (p == MAP_FAILED)
			return -errno;
		if (type == HW_OUTQ) {
			hw->out_buf[i] = p;
			hw->out_len[i] = pl.length;
		} else {
			hw->cap_buf[i] = p;
			hw->cap_len[i] = pl.length;
		}
	}
	return 0;
}

static int stream_both(struct cdn_hw_scaler *hw, bool on)
{
	int t = HW_OUTQ;

	if (on == hw->streaming)
		return 0;
	if (on) {
		if (xioctl(hw->fd, VIDIOC_STREAMON, &t))
			return -errno;
		t = HW_CAPQ;
		if (xioctl(hw->fd, VIDIOC_STREAMON, &t)) {
			int err = -errno;

			t = HW_OUTQ;
			xioctl(hw->fd, VIDIOC_STREAMOFF, &t);
			return err;
		}
		hw->streaming = true;
		return 0;
	}
	xioctl(hw->fd, VIDIOC_STREAMOFF, &t);
	t = HW_CAPQ;
	xioctl(hw->fd, VIDIOC_STREAMOFF, &t);
	hw->streaming = false;
	return 0;
}

static void unmap_queues(struct cdn_hw_scaler *hw)
{
	if (hw->fd < 0)
		return;
	stream_both(hw, false);
	for (uint32_t i = 0; i < HW_NBUF; i++) {
		if (hw->out_buf[i]) {
			munmap(hw->out_buf[i], hw->out_len[i]);
			hw->out_buf[i] = NULL;
			hw->out_len[i] = 0;
		}
		if (hw->cap_buf[i]) {
			munmap(hw->cap_buf[i], hw->cap_len[i]);
			hw->cap_buf[i] = NULL;
			hw->cap_len[i] = 0;
		}
	}
}

static void release_device(struct cdn_hw_scaler *hw)
{
	if (hw->fd < 0)
		return;
	unmap_queues(hw);
	close(hw->fd);
	hw->fd = -1;
}

/* MSR20 can only scale full frames. Do not infer that ability from a
 * missing selection ioctl on a generic encoder or a different scaler. */
static bool allow_packed_crop(const struct v4l2_capability *cap)
{
	const char *enable = getenv("CDN_FRAMING_MSR20_PACK");

	return enable && !strcmp(enable, "1") &&
	       (cap->capabilities & V4L2_CAP_DEVICE_CAPS) &&
	       (cap->device_caps & V4L2_CAP_STREAMING) &&
	       !strncmp((const char *)cap->driver, "apple-scaler", sizeof(cap->driver)) &&
	       !strncmp((const char *)cap->card, "Apple scaler/CSC", sizeof(cap->card)) &&
	       !strncmp((const char *)cap->bus_info, "platform:505000000.scaler",
			sizeof(cap->bus_info));
}

static int try_open_path(struct cdn_hw_scaler *hw, const char *path,
			 uint32_t matrix, uint32_t full_range)
{
	struct v4l2_capability cap = { 0 };
	struct v4l2_selection sel = { 0 };
	int fd = open(path, O_RDWR | O_NONBLOCK | O_CLOEXEC);

	if (fd < 0)
		return -errno;
	if (xioctl(fd, VIDIOC_QUERYCAP, &cap) ||
	    !(cap.device_caps & V4L2_CAP_VIDEO_M2M_MPLANE) ||
	    !supports_fmt(fd, HW_OUTQ, V4L2_PIX_FMT_NV12) ||
	    !supports_fmt(fd, HW_CAPQ, V4L2_PIX_FMT_NV12)) {
		close(fd);
		return -ENODEV;
	}
	if (set_nv12_fmt(fd, HW_OUTQ, hw->w, hw->h, matrix, full_range,
			 &hw->out_bpl, &hw->out_size) ||
	    set_nv12_fmt(fd, HW_CAPQ, hw->w, hw->h, matrix, full_range,
			 &hw->cap_bpl, &hw->cap_size)) {
		close(fd);
		return -EINVAL;
	}
	/* Probe crop capability on OUTPUT (filters out M2M devices without crop). */
	sel.type = V4L2_BUF_TYPE_VIDEO_OUTPUT;
	sel.target = V4L2_SEL_TGT_CROP_BOUNDS;
	int selected = xioctl(fd, VIDIOC_G_SELECTION, &sel);
	if (selected < 0 && errno == ENOTTY && allow_packed_crop(&cap)) {
		hw->packed_crop = true;
		hw->matrix = matrix;
		hw->full_range = full_range;
		hw->fd = fd;
		/* Defer allocation until we know the settled crop dimensions. */
		return 0;
	}
	if (selected || sel.r.left > 0 || sel.r.top > 0 ||
	    sel.r.width < hw->w || sel.r.height < hw->h) {
		close(fd);
		return -ENOTTY;
	}
	hw->bounds = sel.r;
	sel.target = V4L2_SEL_TGT_CROP;
	sel.r = (struct v4l2_rect){ 0, 0, hw->w, hw->h };
	if (xioctl(fd, VIDIOC_S_SELECTION, &sel) ||
	    sel.r.left != 0 || sel.r.top != 0 ||
	    sel.r.width != hw->w || sel.r.height != hw->h) {
		close(fd);
		return -EINVAL;
	}
	hw->last_crop = sel.r;
	hw->fd = fd;
	if (setup_mmap_queue(hw, HW_OUTQ) ||
	    setup_mmap_queue(hw, HW_CAPQ) ||
	    stream_both(hw, true)) {
		release_device(hw);
		return -ENOMEM;
	}
	return 0;
}

struct cdn_hw_scaler *cdn_hw_scaler_open(uint32_t width, uint32_t height,
					 uint32_t matrix, uint32_t full_range)
{
	const char *disable = getenv("CDN_FRAMING_NO_HW_SCALER");
	glob_t g;
	struct cdn_hw_scaler *hw;

	if (disable && *disable && strcmp(disable, "0") != 0)
		return NULL;
	if (width < HW_MIN_CROP || height < HW_MIN_CROP ||
	    ((width | height) & 1))
		return NULL;
	hw = calloc(1, sizeof(*hw));
	if (!hw)
		return NULL;
	hw->fd = -1;
	hw->w = width;
	hw->h = height;

	if (glob("/dev/video*", 0, NULL, &g)) {
		free(hw);
		return NULL;
	}
	for (size_t i = 0; i < g.gl_pathc && hw->fd < 0; i++)
		try_open_path(hw, g.gl_pathv[i], matrix, full_range);
	globfree(&g);
	if (hw->fd < 0) {
		free(hw);
		return NULL;
	}
	return hw;
}

void cdn_hw_scaler_close(struct cdn_hw_scaler *hw)
{
	if (!hw)
		return;
	if (hw->waking)
		pthread_join(hw->waker, NULL);
	release_device(hw);
	free(hw);
}

bool cdn_hw_scaler_active(const struct cdn_hw_scaler *hw)
{
	return hw && hw->fd >= 0 && !hw->failed;
}

bool cdn_hw_scaler_live_crop(const struct cdn_hw_scaler *hw)
{
	return hw && hw->live_crop_seen && !hw->needs_stream_toggle;
}

static bool rect_eq(const struct v4l2_rect *a, const struct v4l2_rect *b)
{
	return a->left == b->left && a->top == b->top &&
	       a->width == b->width && a->height == b->height;
}

/* Round a floating-point window into an even-aligned V4L2 crop rect inside
 * [0..w, 0..h]. Returns false if outside hardware min-size or 4x ratio bounds.
 */
static bool compute_crop_rect(uint32_t w, uint32_t h,
			      const struct cdn_window *win,
			      struct v4l2_rect *out)
{
	double ww = isfinite(win->w) ? win->w : (double)w;
	double wh = isfinite(win->h) ? win->h : (double)h;

	if (ww < 1.0)
		ww = 1.0;
	else if (ww > (double)w)
		ww = (double)w;
	if (wh < 1.0)
		wh = 1.0;
	else if (wh > (double)h)
		wh = (double)h;

	double x0 = isfinite(win->x) ? win->x : 0.0;
	double y0 = isfinite(win->y) ? win->y : 0.0;

	if (x0 < 0.0)
		x0 = 0.0;
	else if (x0 > (double)w - ww)
		x0 = (double)w - ww;
	if (y0 < 0.0)
		y0 = 0.0;
	else if (y0 > (double)h - wh)
		y0 = (double)h - wh;

	long long cw = llround(ww * 0.5) * 2;
	long long ch = llround(wh * 0.5) * 2;

	if (cw < (long long)HW_MIN_CROP || ch < (long long)HW_MIN_CROP)
		return false;
	if (cw > (long long)w)
		cw = w;
	if (ch > (long long)h)
		ch = h;
	if ((uint64_t)w > (uint64_t)HW_MAX_RATIO * (uint64_t)cw ||
	    (uint64_t)h > (uint64_t)HW_MAX_RATIO * (uint64_t)ch)
		return false;

	long long left = llround(x0 * 0.5) * 2;
	long long top = llround(y0 * 0.5) * 2;

	if (left < 0)
		left = 0;
	else if (left > (long long)w - cw)
		left = (long long)w - cw;
	if (top < 0)
		top = 0;
	else if (top > (long long)h - ch)
		top = (long long)h - ch;

	out->left = (int32_t)left;
	out->top = (int32_t)top;
	out->width = (uint32_t)cw;
	out->height = (uint32_t)ch;
	return true;
}

bool cdn_hw_scaler_snap(const struct cdn_hw_scaler *hw,
			const struct cdn_window *win,
			struct cdn_window *snapped)
{
	struct v4l2_rect r;

	if (!cdn_hw_scaler_active(hw) || !win || !snapped)
		return false;
	if (!compute_crop_rect(hw->w, hw->h, win, &r))
		return false;
	snapped->x = (double)r.left;
	snapped->y = (double)r.top;
	snapped->w = (double)r.width;
	snapped->h = (double)r.height;
	return true;
}

static int apply_crop(struct cdn_hw_scaler *hw, const struct v4l2_rect *want)
{
	struct v4l2_selection sel = {
		.type = V4L2_BUF_TYPE_VIDEO_OUTPUT,
		.target = V4L2_SEL_TGT_CROP,
		.r = *want,
	};

	if (rect_eq(&hw->last_crop, want))
		return 0;
	if (!hw->needs_stream_toggle) {
		if (!xioctl(hw->fd, VIDIOC_S_SELECTION, &sel)) {
			hw->last_crop = sel.r;
			hw->live_crop_seen = true;
			return 0;
		}
		if (errno != EBUSY)
			return -errno;
		hw->needs_stream_toggle = true;
	}
	stream_both(hw, false);
	sel.r = *want;
	int err = xioctl(hw->fd, VIDIOC_S_SELECTION, &sel) ? -errno : 0;
	if (!err)
		hw->last_crop = sel.r;
	int on_err = stream_both(hw, true);
	if (on_err)
		return on_err;
	return err;
}

static bool packed_format_ok(struct cdn_hw_scaler *hw, uint32_t type,
			     uint32_t w, uint32_t h, uint32_t bpl, uint32_t size)
{
	struct v4l2_format f = { .type = type };
	const struct v4l2_pix_format_mplane *p = &f.fmt.pix_mp;

	return !xioctl(hw->fd, VIDIOC_G_FMT, &f) &&
	       p->pixelformat == V4L2_PIX_FMT_NV12 && p->num_planes == 1 &&
	       p->field == V4L2_FIELD_NONE && p->width == w && p->height == h &&
	       p->plane_fmt[0].bytesperline == bpl && p->plane_fmt[0].sizeimage == size &&
	       p->ycbcr_enc == (hw->matrix == 601 ? V4L2_YCBCR_ENC_601 : V4L2_YCBCR_ENC_709) &&
	       p->quantization == (hw->full_range ? V4L2_QUANTIZATION_FULL_RANGE :
						   V4L2_QUANTIZATION_LIM_RANGE);
}

static int prepare_packed_crop(struct cdn_hw_scaler *hw, const struct v4l2_rect *r)
{
	if (hw->streaming) {
		if (hw->last_crop.width == r->width && hw->last_crop.height == r->height)
			return 0;
		/* All work is synchronous. Both buffers have already been dequeued.
		 * S_FMT is prohibited until both MMAP queues have been released. */
		unmap_queues(hw);
		struct v4l2_requestbuffers release = {
			.type = HW_OUTQ,
			.memory = V4L2_MEMORY_MMAP,
		};
		if (xioctl(hw->fd, VIDIOC_REQBUFS, &release))
			return -EIO;
		release.type = HW_CAPQ;
		release.count = 0;
		if (xioctl(hw->fd, VIDIOC_REQBUFS, &release))
			return -EIO;
	}

	/* OUTPUT negotiation may change CAPTURE. Read both final formats back. */
	if (set_nv12_fmt(hw->fd, HW_OUTQ, r->width, r->height, hw->matrix, hw->full_range,
			 &hw->out_bpl, &hw->out_size) ||
	    set_nv12_fmt(hw->fd, HW_CAPQ, hw->w, hw->h, hw->matrix, hw->full_range,
			 &hw->cap_bpl, &hw->cap_size) ||
	    !packed_format_ok(hw, HW_OUTQ, r->width, r->height, hw->out_bpl, hw->out_size) ||
	    !packed_format_ok(hw, HW_CAPQ, hw->w, hw->h, hw->cap_bpl, hw->cap_size) ||
	    setup_mmap_queue(hw, HW_OUTQ) || setup_mmap_queue(hw, HW_CAPQ) ||
	    stream_both(hw, true))
		return -EIO;
	hw->last_crop = *r;
	hw->next = 0;
	return 0;
}

/* Input is a tightly packed NV12 frame. Chroma positions are measured in
 * byte pairs horizontally and half as many rows vertically. */
static void pack_nv12_rect(uint8_t *dst, uint32_t bpl, uint32_t w, uint32_t h,
			   const uint8_t *src, const struct v4l2_rect *r)
{
	const uint8_t *y0 = src + (size_t)r->top * w + r->left;
	const uint8_t *uv0 = src + ((size_t)h + r->top / 2) * w + r->left;

	for (uint32_t y = 0; y < r->height; y++)
		memcpy(dst + (size_t)y * bpl, y0 + (size_t)y * w, r->width);
	dst += (size_t)bpl * r->height;
	for (uint32_t y = 0; y < r->height / 2; y++)
		memcpy(dst + (size_t)y * bpl, uv0 + (size_t)y * w, r->width);
}

static void pack_nv12(uint8_t *dst, uint32_t bpl, uint32_t w, uint32_t h,
		      const uint8_t *src)
{
	const size_t luma = (size_t)w * h;

	if (bpl == w) {
		memcpy(dst, src, luma + luma / 2);
		return;
	}
	uint8_t *duv = dst + (size_t)bpl * h;
	const uint8_t *suv = src + luma;

	for (uint32_t y = 0; y < h; y++)
		memcpy(dst + (size_t)y * bpl, src + (size_t)y * w, w);
	for (uint32_t y = 0; y < h / 2; y++)
		memcpy(duv + (size_t)y * bpl, suv + (size_t)y * w, w);
}

static void unpack_nv12(uint8_t *dst, uint32_t w, uint32_t h,
			const uint8_t *src, uint32_t bpl)
{
	const size_t luma = (size_t)w * h;

	if (bpl == w) {
		memcpy(dst, src, luma + luma / 2);
		return;
	}
	const uint8_t *suv = src + (size_t)bpl * h;
	uint8_t *duv = dst + luma;

	for (uint32_t y = 0; y < h; y++)
		memcpy(dst + (size_t)y * w, src + (size_t)y * bpl, w);
	for (uint32_t y = 0; y < h / 2; y++)
		memcpy(duv + (size_t)y * w, suv + (size_t)y * bpl, w);
}

static int64_t monotonic_ms(void)
{
	struct timespec ts;

	if (clock_gettime(CLOCK_MONOTONIC, &ts))
		return 0;
	return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static int qbuf_mmap(struct cdn_hw_scaler *hw, uint32_t type, uint32_t idx,
		     uint32_t used)
{
	struct v4l2_plane pl = { .bytesused = used };
	struct v4l2_buffer b = {
		.type = type,
		.memory = V4L2_MEMORY_MMAP,
		.index = idx,
		.m.planes = &pl,
		.length = 1,
	};

	return xioctl(hw->fd, VIDIOC_QBUF, &b) ? -errno : 0;
}

static int dqbuf_mmap(struct cdn_hw_scaler *hw, uint32_t type, uint32_t *idx)
{
	struct pollfd p = {
		.fd = hw->fd,
		.events = type == HW_CAPQ ? POLLIN : POLLOUT,
	};
	int64_t deadline = monotonic_ms() + HW_TIMEOUT_MS;

	for (;;) {
		struct v4l2_plane pl = { 0 };
		struct v4l2_buffer b = {
			.type = type,
			.memory = V4L2_MEMORY_MMAP,
			.m.planes = &pl,
			.length = 1,
		};
		int r;

		if (!xioctl(hw->fd, VIDIOC_DQBUF, &b)) {
			if (b.index >= HW_NBUF)
				return -EIO;
			if (hw->packed_crop && (b.length != 1 || pl.data_offset ||
			    pl.bytesused != (type == HW_OUTQ ? hw->out_size : hw->cap_size)))
				return -EIO;
			*idx = b.index;
			return (b.flags & V4L2_BUF_FLAG_ERROR) ? -EIO : 0;
		}
		if (errno != EAGAIN)
			return -errno;
		int64_t rem = deadline - monotonic_ms();

		if (rem <= 0)
			return -ETIMEDOUT;
		r = poll(&p, 1, (int)rem);
		if (r == 0)
			return -ETIMEDOUT;
		if (r < 0) {
			if (errno == EINTR)
				continue;
			return -errno;
		}
	}
}

/* One job. Without @in and @out it only gets the hardware going. */
static int run_job(struct cdn_hw_scaler *hw, const struct v4l2_rect *crop,
		   const uint8_t *in, uint8_t *out)
{
	uint32_t idx, out_idx = 0, cap_idx = 0;
	int err = hw->packed_crop ? prepare_packed_crop(hw, crop)
				  : apply_crop(hw, crop);

	if (err)
		return err == -EINVAL ? -ERANGE : err;
	idx = hw->next++ % HW_NBUF;
	if (in) {
		if (hw->packed_crop)
			pack_nv12_rect(hw->out_buf[idx], hw->out_bpl, hw->w, hw->h, in, crop);
		else
			pack_nv12(hw->out_buf[idx], hw->out_bpl, hw->w, hw->h, in);
	}
	err = qbuf_mmap(hw, HW_CAPQ, idx, 0);
	if (!err)
		err = qbuf_mmap(hw, HW_OUTQ, idx, hw->out_size);
	if (!err)
		err = dqbuf_mmap(hw, HW_CAPQ, &cap_idx);
	if (!err)
		err = dqbuf_mmap(hw, HW_OUTQ, &out_idx);
	if (!err && hw->packed_crop && (out_idx != idx || cap_idx != idx))
		err = -EIO;
	if (err)
		return err == -ERANGE ? -EIO : err;
	if (out)
		unpack_nv12(out, hw->w, hw->h, hw->cap_buf[cap_idx], hw->cap_bpl);
	hw->last_use = monotonic_ms();
	return 0;
}

int cdn_hw_scaler_crop_scale(struct cdn_hw_scaler *hw, const uint8_t *in,
			     uint8_t *out, const struct cdn_window *win)
{
	struct v4l2_rect crop;

	if (!cdn_hw_scaler_active(hw) || hw->waking || !in || !out || !win)
		return -ENODEV;
	if (!compute_crop_rect(hw->w, hw->h, win, &crop))
		return -ERANGE;
	if (crop.left == 0 && crop.top == 0 &&
	    crop.width == hw->w && crop.height == hw->h) {
		memcpy(out, in, (size_t)hw->w * hw->h * 3 / 2);
		return 0;
	}
	int err = run_job(hw, &crop, in, out);
	if (err && err != -ERANGE) {
		hw->failed = true;
		release_device(hw);
	}
	return err;
}

static void *wake(void *data)
{
	struct cdn_hw_scaler *hw = data;

	hw->wake_err = run_job(hw, &hw->wake_crop, NULL, NULL);
	atomic_store_explicit(&hw->woke, true, memory_order_release);
	return NULL;
}

bool cdn_hw_scaler_ready(struct cdn_hw_scaler *hw, const struct cdn_window *win)
{
	if (!hw)
		return false;
	if (hw->waking) {
		if (!atomic_load_explicit(&hw->woke, memory_order_acquire))
			return false;
		pthread_join(hw->waker, NULL);
		hw->waking = false;
		if (hw->wake_err && hw->wake_err != -ERANGE) {
			hw->failed = true;
			release_device(hw);
		}
		/* A refused crop is for the caller: no thread for every frame. */
		hw->last_use = monotonic_ms();
	}
	if (!cdn_hw_scaler_active(hw) || !win ||
	    !compute_crop_rect(hw->w, hw->h, win, &hw->wake_crop))
		return false;
	if (hw->last_use && monotonic_ms() - hw->last_use < HW_AWAKE_MS)
		return true;
	atomic_store_explicit(&hw->woke, false, memory_order_relaxed);
	/* Without a thread the caller waits for the hardware itself. */
	if (pthread_create(&hw->waker, NULL, wake, hw))
		return true;
	hw->waking = true;
	return false;
}

#else

struct cdn_hw_scaler *cdn_hw_scaler_open(uint32_t width, uint32_t height,
					 uint32_t matrix, uint32_t full_range)
{
	(void)width;
	(void)height;
	(void)matrix;
	(void)full_range;
	return NULL;
}

void cdn_hw_scaler_close(struct cdn_hw_scaler *hw)
{
	(void)hw;
}

int cdn_hw_scaler_crop_scale(struct cdn_hw_scaler *hw, const uint8_t *in,
			     uint8_t *out, const struct cdn_window *win)
{
	(void)hw;
	(void)in;
	(void)out;
	(void)win;
	return -ENODEV;
}

bool cdn_hw_scaler_active(const struct cdn_hw_scaler *hw)
{
	(void)hw;
	return false;
}

bool cdn_hw_scaler_ready(struct cdn_hw_scaler *hw, const struct cdn_window *win)
{
	(void)hw;
	(void)win;
	return false;
}

bool cdn_hw_scaler_live_crop(const struct cdn_hw_scaler *hw)
{
	(void)hw;
	return false;
}

bool cdn_hw_scaler_snap(const struct cdn_hw_scaler *hw,
			const struct cdn_window *win,
			struct cdn_window *snapped)
{
	(void)hw;
	(void)win;
	(void)snapped;
	return false;
}

#endif
