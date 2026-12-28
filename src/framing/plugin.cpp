/* SPDX-License-Identifier: MIT */
/* Center Stage framing as a camera_effects.h (ABI 1) plugin. YuNet
 * (cv::FaceDetectorYN, data/framing) finds faces on a small copy of the luma
 * a few times a second; the C core (framing.c) turns them into a smoothed crop
 * window and scales that window back to the full NV12 frame.
 *
 * Detection runs on its own thread by default: a frame that starts a
 * detection only pays for the downscale, and the result is applied on a
 * later frame. A detection still running when the next one is due is not
 * queued; that frame is simply not sampled.
 *
 * Without framing, a fixed zoom shows the middle of the picture and follows
 * nobody: no face model, no detection.
 *
 * Framing only: background blur/replacement requests are ignored (the frame
 * passes through, or is framed when framing is also on). C++ only because
 * OpenCV is; the exported entry point is C. */
extern "C" {
#include "../backend.h"
#include "../camera_effects.h"
#include "framing.h"
}
#include <opencv2/core.hpp>
#include <opencv2/imgproc.hpp>
#include <opencv2/objdetect/face.hpp>
#include <algorithm>
#include <cerrno>
#include <chrono>
#include <climits>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <new>
#include <string>
#include <thread>
#include <vector>
#include <sys/stat.h>

#ifndef CDN_DATADIR
#define CDN_DATADIR "/usr/share/aurora-camera-denoise"
#endif
#define CDN_FRAMING_MODEL CDN_DATADIR "/framing/face_detection_yunet_2023mar.onnx"

namespace {

struct state {
	ce_config cfg;
	cdn_framer framer;
	cdn_scaler scaler;
	std::string model;
	cv::Ptr<cv::FaceDetectorYN> detector;   /* only once framing was on */
	int dw = 0, dh = 0;
	bool async = true;
	cv::Mat small;             /* detect-size luma, of the side that detects */
	/* Frame side */
	cv::Mat luma;
	uint64_t last_detect = 0;
	bool detected = false;
	std::vector<cdn_face> faces;
	/* Shared with the detector thread under mu */
	std::mutex mu;
	std::condition_variable wake;
	std::thread thread;
	cv::Mat job;
	uint64_t job_pts = 0, result_pts = 0;
	unsigned generation = 0, job_generation = 0;
	bool pending = false, busy = false, ready = false, stop = false, failed = false;
	std::vector<cdn_face> result;
	unsigned detections = 0, found = 0;
	double detect_ms = 0;
	/* Frame timeline (see timeline()) */
	bool t_started = false;
	uint64_t t_last = 0, in_last = 0, wall_last = 0;
};

uint64_t mono_ns()
{
	return (uint64_t)std::chrono::duration_cast<std::chrono::nanoseconds>(
		std::chrono::steady_clock::now().time_since_epoch()).count();
}

/* The framing follows time, so it needs one that always moves forward. A
 * frame with a usable timestamp advances by its distance to the previous
 * one; a frame without (0, repeated or going back) by the monotonic time
 * since the previous frame, at least 1 ms. */
uint64_t timeline(state *s, uint64_t pts)
{
	const uint64_t now = mono_ns();
	uint64_t t;
	if (!s->t_started)
		t = pts ? pts : now;
	else if (pts && s->in_last && pts > s->in_last)
		t = s->t_last + (pts - s->in_last);
	else
		t = s->t_last + std::max<uint64_t>(now - s->wall_last, 1000000);
	s->t_started = true;
	s->t_last = t;
	s->wall_last = now;
	if (pts)
		s->in_last = pts;
	return t;
}

/* OpenCV's thread setting is process-wide: set it once, not per worker. */
std::once_flag cv_threads_once;

/* Run the network on a frame's luma, downscaled to the detector size. The
 * downscale is no small part of the work: 20 ms for 1080x1080 on T8142. */
void run_detector(state *s, const cv::Mat &luma, std::vector<cdn_face> &out)
{
	cv::Mat bgr, faces;
	cv::resize(luma, s->small, cv::Size(s->dw, s->dh), 0, 0, cv::INTER_AREA);
	/* YuNet was trained on full-range pictures. */
	if (!s->cfg.full_range)
		s->small.convertTo(s->small, CV_8U, 255.0 / 219.0, -16.0 * 255.0 / 219.0);
	cv::cvtColor(s->small, bgr, cv::COLOR_GRAY2BGR);
	s->detector->detect(bgr, faces);
	out.clear();
	if (faces.empty() || faces.type() != CV_32F || faces.cols < 15 || s->dw <= 0 || s->dh <= 0)
		return;
	for (int i = 0; i < faces.rows && i < 64; i++) {
		const float *r = faces.ptr<float>(i);
		out.push_back(cdn_face { r[0] / s->dw, r[1] / s->dh, r[2] / s->dw, r[3] / s->dh, r[14] });
	}
}

void detector_thread(state *s)
{
	std::vector<cdn_face> faces;
	cv::Mat luma;
	std::unique_lock<std::mutex> lock(s->mu);
	for (;;) {
		s->wake.wait(lock, [s] { return s->stop || s->pending; });
		if (s->stop)
			return;
		std::swap(luma, s->job);
		uint64_t pts = s->job_pts;
		unsigned gen = s->job_generation;
		s->pending = false;
		lock.unlock();
		auto t0 = std::chrono::steady_clock::now();
		bool ok = true;
		try {
			run_detector(s, luma, faces);
		} catch (const std::exception &e) {
			fprintf(stderr, "camera-framing: %s\n", e.what());
			ok = false;
		}
		double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
		lock.lock();
		s->busy = false;
		s->detect_ms += ms;
		s->detections++;
		if (!ok) {
			s->failed = true;
		} else if (gen == s->generation) {
			s->result = faces;
			s->result_pts = pts;
			s->ready = true;
		}
		s->wake.notify_all();
	}
}

void destroy(void *opaque)
{
	state *s = static_cast<state *>(opaque);
	if (!s)
		return;
	if (s->thread.joinable()) {
		{
			std::lock_guard<std::mutex> lock(s->mu);
			s->stop = true;
		}
		s->wake.notify_all();
		s->thread.join();
	}
	cdn_scaler_free(&s->scaler);
	delete s;
}

/* Load the face model and start the detector thread. */
bool start_detector(state *s)
{
	const cdn_framing_params &p = s->framer.p;
	struct stat st;
	if (stat(s->model.c_str(), &st)) {
		fprintf(stderr, "camera-framing: no face model at %s\n", s->model.c_str());
		return false;
	}
	s->async = p.detect_async;
	s->dw = (int)std::min(std::max(p.detect_width, 32u), s->cfg.width);
	s->dh = std::max(1, (int)std::lround((double)s->cfg.height * s->dw / s->cfg.width));
	try {
		/* One thread: detection should not fan out over every core next
		 * to the camera pipeline. */
		std::call_once(cv_threads_once, [] { cv::setNumThreads(1); });
		s->detector = cv::FaceDetectorYN::create(s->model, "", cv::Size(s->dw, s->dh),
							 p.score_threshold, p.nms_threshold, (int)p.max_faces);
		if (s->async && s->detector)
			s->thread = std::thread(detector_thread, s);
	} catch (const std::exception &e) {
		fprintf(stderr, "camera-framing: %s\n", e.what());
		s->detector.release();
	}
	return !s->detector.empty();
}

void *create_with(const ce_config *c, const char *model, const cdn_framing_params *params)
{
	if (!c || c->abi != CE_ABI || c->width < 2 || c->height < 2 ||
	    c->width > CDN_MAX_FRAME_DIM || c->height > CDN_MAX_FRAME_DIM ||
	    ((c->width | c->height) & 1) || !model || !*model)
		return nullptr;
	cdn_framing_params validated;
	if (params)
		validated = *params;
	else
		cdn_framing_params_default(&validated);
	if (!std::isfinite(validated.detect_interval) || validated.detect_interval < 0.0f ||
	    !std::isfinite(validated.score_threshold) || validated.score_threshold < 0.0f ||
	    validated.score_threshold > 1.0f ||
	    !std::isfinite(validated.nms_threshold) || validated.nms_threshold < 0.0f ||
	    validated.nms_threshold > 1.0f ||
	    validated.max_faces == 0 || validated.max_faces > (uint32_t)INT_MAX)
		return nullptr;
	state *s = new (std::nothrow) state();
	if (!s)
		return nullptr;
	s->cfg = *c;
	s->model = model;
	cdn_framer_init(&s->framer, &validated, c->width, c->height, c->zoom_min, c->zoom_max,
			c->zoom_default, c->zoom);
	cdn_framer_set(&s->framer, c->framing != 0, c->zoom);
	cdn_framer_reset(&s->framer); /* start there, no glide */
	if (cdn_scaler_init_hw(&s->scaler, c->width, c->height, c->matrix, c->full_range)) {
		delete s;
		return nullptr;
	}
	if (cdn_scaler_using_hw(&s->scaler))
		fprintf(stderr, "camera-framing: using V4L2 M2M hardware scaler (%ux%u)\n",
			c->width, c->height);
	if (c->background)
		fprintf(stderr, "camera-framing: background effects need the camera-effects backend; framing only\n");
	if (c->framing && !start_detector(s)) {
		destroy(s);
		return nullptr;
	}
	return s;
}

void *create(const ce_config *c)
{
	return create_with(c, CDN_FRAMING_MODEL, nullptr);
}

int process(void *opaque, const uint8_t *in, uint8_t *out, uint64_t pts)
{
	state *s = static_cast<state *>(opaque);
	if (!s || !in || !out)
		return -EINVAL;
	pts = timeline(s, pts);
	cdn_window w;
	if (!s->cfg.framing) {
		/* No faces: the window glides to the fixed zoom, or to the whole
		 * picture, which is only copied. */
		cdn_framer_step(&s->framer, pts, &w);
		cdn_nv12_crop_scale(&s->scaler, in, out, &w);
		return 0;
	}
	/* 10 % slack so 10 Hz is every third frame at 30 fps, not every fourth. */
	const double interval = s->framer.p.detect_interval * 0.9e9;
	const bool due = !s->detected || pts < s->last_detect || (double)(pts - s->last_detect) >= interval;
	const cv::Mat y((int)s->cfg.height, (int)s->cfg.width, CV_8UC1, const_cast<uint8_t *>(in));
	try {
		if (s->async) {
			std::unique_lock<std::mutex> lock(s->mu);
			if (s->failed)
				return -EIO;
			if (s->ready) {
				s->ready = false;
				s->faces.swap(s->result);
				uint64_t at = s->result_pts;
				lock.unlock();
				cdn_framer_faces(&s->framer, s->faces.data(), (unsigned)s->faces.size(), at);
				lock.lock();
			}
			if (due && !s->busy) {
				/* @in is only valid during this call. */
				lock.unlock();
				y.copyTo(s->luma);
				lock.lock();
				std::swap(s->job, s->luma);
				s->job_pts = pts;
				s->job_generation = s->generation;
				s->pending = s->busy = true;
				s->last_detect = pts;
				s->detected = true;
				s->wake.notify_all();
			}
		} else if (due) {
			auto t0 = std::chrono::steady_clock::now();
			run_detector(s, y, s->faces);
			double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
			{
				std::lock_guard<std::mutex> lock(s->mu);
				s->detect_ms += ms;
				s->detections++;
			}
			s->last_detect = pts;
			s->detected = true;
			cdn_framer_faces(&s->framer, s->faces.data(), (unsigned)s->faces.size(), pts);
		}
	} catch (const std::exception &e) {
		fprintf(stderr, "camera-framing: %s\n", e.what());
		return -EIO;
	}
	{
		std::lock_guard<std::mutex> lock(s->mu);
		s->found = (unsigned)s->faces.size();
	}
	cdn_framer_step(&s->framer, pts, &w);
	cdn_nv12_crop_scale(&s->scaler, in, out, &w);
	return 0;
}

void reset(void *opaque)
{
	state *s = static_cast<state *>(opaque);
	if (!s)
		return;
	std::lock_guard<std::mutex> lock(s->mu);
	cdn_framer_reset(&s->framer);
	s->generation++; /* drop a detection of the old timeline */
	if (s->pending) {
		s->pending = false;
		s->busy = false;
		s->wake.notify_all();
	}
	s->t_started = false;
	s->t_last = 0;
	s->in_last = 0;
	s->wall_last = 0;
	s->last_detect = 0;
	s->ready = false;
	s->failed = false;
	s->detected = false;
	s->found = 0;
	s->faces.clear();
}

int set_view(void *opaque, const ce_config *c)
{
	state *s = static_cast<state *>(opaque);
	if (!s || !c)
		return -EINVAL;
	if (c->framing && !s->detector && !start_detector(s))
		return -ENODEV;
	if (c->framing != s->cfg.framing) {
		std::lock_guard<std::mutex> lock(s->mu);
		s->generation++; /* faces from before the change do not count */
		s->ready = false;
		s->detected = false;
		s->found = 0;
		s->faces.clear();
	}
	s->cfg.framing = c->framing;
	s->cfg.zoom = c->zoom;
	cdn_framer_set(&s->framer, c->framing != 0, c->zoom);
	return 0;
}

int whole(void *opaque)
{
	const state *s = static_cast<const state *>(opaque);
	return s && cdn_framer_whole(&s->framer);
}

const ce_ops ops = { CE_ABI, create, process, reset, destroy };
const ce_view_ops view_ops = { CE_ABI, set_view, whole };

} // namespace

extern "C" {

void *cdn_framing_create(const struct ce_config *c, const char *model, const struct cdn_framing_params *p)
{
	return create_with(c, model ? model : CDN_FRAMING_MODEL, p);
}

/* Wait for a running detection (tests). */
void cdn_framing_idle(void *opaque)
{
	state *s = static_cast<state *>(opaque);
	if (!s)
		return;
	std::unique_lock<std::mutex> lock(s->mu);
	s->wake.wait(lock, [s] { return !s->busy; });
}

void cdn_framing_stats(void *opaque, unsigned *detections, unsigned *faces, double *detect_ms)
{
	state *s = static_cast<state *>(opaque);
	if (!s)
		return;
	std::lock_guard<std::mutex> lock(s->mu);
	if (detections)
		*detections = s->detections;
	if (faces)
		*faces = s->found;
	if (detect_ms)
		*detect_ms = s->detect_ms;
}

int cdn_framing_using_hw(void *opaque)
{
	state *s = static_cast<state *>(opaque);
	return s ? cdn_scaler_using_hw(&s->scaler) : 0;
}

__attribute__((visibility("default"))) const struct ce_ops *camera_effects_entry(void)
{
	return &ops;
}

__attribute__((visibility("default"))) const struct ce_view_ops *camera_effects_view_entry(void)
{
	return &view_ops;
}

}
