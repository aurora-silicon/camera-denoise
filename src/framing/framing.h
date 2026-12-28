/* SPDX-License-Identifier: MIT */
#ifndef CDN_FRAMING_H
#define CDN_FRAMING_H
/* Center Stage style auto-framing: a crop window that follows the faces in the
 * wide camera frame, scaled back up to the full output size. The kernel ISP
 * cannot crop or pan a live stream, so this works on the delivered frame.
 *
 * This header is the C core (window logic and NV12 scaler, no OpenCV). The
 * face detector and the camera_effects.h plugin live in plugin.cpp. */
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

/* Every tuning constant of the framing, in one place. Positions are fractions
 * of the frame (0..1), zoom is output size / window size, times are seconds.
 * Pan and zoom follow their goal with a critically damped spring (no
 * overshoot, smooth start and stop), speed limited. The goal only moves when
 * the faces' target leaves a dead zone around it, so detector noise and small
 * head movements do not shake the picture. */
struct cdn_framing_params {
	/* Detection */
	uint32_t detect_width;     /* luma is downscaled to this width (px) */
	uint32_t detect_async;     /* 1: detect on a separate thread, 0: inline */
	float detect_interval;     /* seconds between detections (<= 10 Hz) */
	float score_threshold;     /* YuNet confidence for a face */
	float nms_threshold;       /* YuNet non-maximum suppression IoU */
	uint32_t max_faces;        /* YuNet top-k */
	uint32_t confirm;          /* consecutive detections before faces count */
	float min_face;            /* faces narrower than this (frame width) are ignored */
	/* Head-and-shoulders box from a face box, in face widths/heights */
	float hs_width;            /* total width, centred on the face */
	float hs_above;            /* headroom above the face top */
	float hs_below;            /* body below the face bottom (shoulders) */
	float margin;              /* extra scale on the union of all people */
	/* Behaviour */
	float lost_timeout;        /* no faces this long: ease back to default */
	float deadzone_pan;        /* goal moves when target is off by more than
	                              this fraction of the window size */
	float deadzone_zoom;       /* ... or the zoom differs by more than this
	                              (natural log, 0.1 = ~10 %) */
	/* Follower */
	float pan_omega;           /* spring rate, rad/s (settles in ~5/omega) */
	float zoom_omega;
	float pan_speed;           /* max pan speed, frame widths/heights per s */
	float zoom_speed;          /* max zoom speed, natural log per s */
	float glide_time;          /* seconds after a change of the controls with */
	float glide_omega;         /* these quicker values, for zoom and pan */
	float glide_speed;
	float max_step;            /* longest time step integrated at once (s) */
};

void cdn_framing_params_default(struct cdn_framing_params *);

/* A detected face, fractions of the full frame. */
struct cdn_face { float x, y, w, h, score; };

/* Source rectangle in pixels of the full frame (fractional allowed). */
struct cdn_window { double x, y, w, h; };

struct cdn_axis { double pos, vel, goal; };

struct cdn_framer {
	struct cdn_framing_params p;
	uint32_t width, height;
	float zoom_min, zoom_max, zoom_default, zoom_manual;
	struct cdn_axis cx, cy, lz;   /* centre x/y (fraction), ln(zoom) */
	uint64_t last_pts, last_face;
	uint32_t hits;
	int started, have_faces;
	int fixed;                    /* no framing: zoom_manual on the middle, or whole */
	double glide;                 /* seconds left on the way to a view the controls asked for */
};

/* zoom_manual 0 = automatic. Zoom limits are clamped to >= 1. */
void cdn_framer_init(struct cdn_framer *, const struct cdn_framing_params *,
		     uint32_t width, uint32_t height, float zoom_min, float zoom_max,
		     float zoom_default, float zoom_manual);
/* New controls: glide to the view they ask for. Without framing that is the
 * fixed zoom on the middle of the picture, or the whole picture. */
void cdn_framer_set(struct cdn_framer *, int framing, float zoom_manual);
/* 1 when the whole picture shows and stays, without framing. */
int cdn_framer_whole(const struct cdn_framer *);
/* Back to the default view at once (stream restart, timestamp jump). */
void cdn_framer_reset(struct cdn_framer *);
/* Feed one detection result (n may be 0) taken at pts. */
void cdn_framer_faces(struct cdn_framer *, const struct cdn_face *, unsigned n, uint64_t pts_ns);
/* Advance the follower to pts and return the window to show. */
void cdn_framer_step(struct cdn_framer *, uint64_t pts_ns, struct cdn_window *);
/* Current goal as a window (for tests and logs). */
void cdn_framer_goal(const struct cdn_framer *, struct cdn_window *);

struct cdn_hw_scaler;

/* Crop + scale of a tightly packed NV12 frame: the window of `in` becomes the
 * whole of `out` (same width x height). The CPU scratch buffers come from
 * cdn_scaler_init / cdn_scaler_init_hw; cdn_scaler_init_hw also opens a V4L2
 * M2M hardware crop+scale device when available and falls back to CPU when
 * unavailable or out of hardware bounds. */
struct cdn_scaler {
	uint32_t width, height;
	int32_t *xi;    /* per output column: left source index */
	uint16_t *xf;   /* per output column: weight of the right sample, /256 */
	uint16_t *row;  /* vertically blended source row */
	uint8_t *at;    /* the taps again, as the vector code reads them */
	uint16_t *weight;
	struct cdn_hw_scaler *hw;
	struct cdn_window last_req;
	struct cdn_window cur_win;
	uint32_t settled_frames;
	int have_prev;
	int hw_engaged;
};
int cdn_scaler_init(struct cdn_scaler *, uint32_t width, uint32_t height);
int cdn_scaler_init_hw(struct cdn_scaler *, uint32_t width, uint32_t height,
		       uint32_t matrix, uint32_t full_range);
int cdn_scaler_using_hw(const struct cdn_scaler *);
int cdn_scaler_select_window(struct cdn_scaler *, const struct cdn_window *req,
			     struct cdn_window *eff_out);
void cdn_scaler_free(struct cdn_scaler *);
void cdn_nv12_crop_scale(struct cdn_scaler *, const uint8_t *in, uint8_t *out,
			 const struct cdn_window *);

/* Plugin internals for the host tests (plugin.cpp). */
struct ce_config;
void *cdn_framing_create(const struct ce_config *, const char *model,
			 const struct cdn_framing_params *);
void cdn_framing_idle(void *);
void cdn_framing_stats(void *, unsigned *detections, unsigned *faces, double *detect_ms);
int cdn_framing_using_hw(void *);
#ifdef __cplusplus
}
#endif
#endif
