/* SPDX-License-Identifier: MIT */
#ifndef CDN_HW_SCALER_H
#define CDN_HW_SCALER_H
/* V4L2 mem2mem hardware NV12 crop + polyphase scaler for Center Stage framing.
 * Discovers any V4L2 M2M multiplanar device that supports NV12 on both queues
 * and V4L2_SEL_TGT_CROP on OUTPUT (such as apple-scaler MSR23/24/26), keeping
 * persistent MMAP buffers across frames and updating the crop rectangle live
 * while streaming (with automatic STREAMOFF/STREAMON fallback on kernels that
 * return -EBUSY). Falls back cleanly to CPU when unavailable or out of bounds.
 */
#include <stdbool.h>
#include <stdint.h>

struct cdn_hw_scaler;
struct cdn_window;

/* Open and configure a hardware crop+scale M2M device for NV12 @width x @height
 * with colorimetry @matrix (601 or 709) and @full_range (0 limited, 1 full).
 * Returns NULL if no suitable device exists or CDN_FRAMING_NO_HW_SCALER is set.
 */
struct cdn_hw_scaler *cdn_hw_scaler_open(uint32_t width, uint32_t height,
					 uint32_t matrix, uint32_t full_range);
void cdn_hw_scaler_close(struct cdn_hw_scaler *hw);

/* Compute the even-aligned hardware crop rectangle for @win inside [0..w, 0..h].
 * Returns true if the window fits hardware bounds (min size and 4x ratio).
 */
bool cdn_hw_scaler_snap(const struct cdn_hw_scaler *hw,
			const struct cdn_window *win,
			struct cdn_window *snapped);

/* Crop @win from tightly packed NV12 @in and scale to @width x @height in @out.
 * Returns 0 on success, -ERANGE when @win is outside hardware bounds (caller
 * should fall back to CPU for this frame), or a negative errno on device error
 * (which also disables the hardware path for subsequent frames).
 */
int cdn_hw_scaler_crop_scale(struct cdn_hw_scaler *hw, const uint8_t *in,
			     uint8_t *out, const struct cdn_window *win);

/* True when the hardware scaler is open and healthy. */
bool cdn_hw_scaler_active(const struct cdn_hw_scaler *hw);

/* True when the hardware can take @win without a long wait. It powers down when
 * idle, and the first frame after that takes about 100 ms (T8142): then this
 * wakes it in the background and returns false until it is up, so the caller
 * keeps using the CPU. After false, only call this function or close. */
bool cdn_hw_scaler_ready(struct cdn_hw_scaler *hw, const struct cdn_window *win);

/* True when live streaming VIDIOC_S_SELECTION succeeded without toggling streams. */
bool cdn_hw_scaler_live_crop(const struct cdn_hw_scaler *hw);

#endif
