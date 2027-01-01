// SPDX-License-Identifier: GPL-2.0-or-later
#ifndef X662_LIBCAM_H
#define X662_LIBCAM_H

#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

enum x662_cam_id {
	X662_CAM_REAR = 0,
	X662_CAM_FRONT = 1,
};

enum x662_flash_mode {
	X662_FLASH_OFF = 0,
	X662_FLASH_ON = 1,
	X662_FLASH_TORCH = 2,
};

/* Check whether libcamera detects at least one internal camera. */
bool x662_cam_available(void);

/* Open/switch to rear or front camera and start viewfinder stream. */
bool x662_cam_open(enum x662_cam_id cam);

/* Stop current stream and release camera (always turns flash LED0 off). */
void x662_cam_close(void);

/* Shut down CameraManager at process exit. */
void x662_cam_shutdown(void);

/* Metadata for current stream. */
int x662_cam_width(void);
int x662_cam_height(void);
int x662_cam_rotation(void);	/* degrees: 90 rear, 270 front */
bool x662_cam_is_front(void);
uint32_t x662_cam_seq(void);
const char *x662_cam_model(void);
const char *x662_cam_error(void);

/* Copy newest RGBA8888 (libcamera ABGR8888 little-endian) frame if newer than *seq.
 * Caller provides buffer sized >= w * h * 4 bytes (tightly packed).
 * Returns true when a newer frame was copied. */
bool x662_cam_copy_frame(uint8_t *dst_rgba, size_t dst_cap, int *out_w, int *out_h, uint32_t *in_out_seq);

/* Apply Lumia UI controls: exposure index (0..12, 6=0.0 EV), wb (0=auto..4),
 * focus (0=auto, 1=macro, 2=normal, 3=infinity), iso (0=auto..6), shutter (0=auto..9). */
void x662_cam_set_controls(int wb_idx, int focus_idx, int iso_idx, int shutter_idx, int ev_idx);

/* Trigger CDAF autofocus sweep on rear dw9714 VCM lens (/dev/v4l-subdev5). */
void x662_cam_trigger_af(void);
/* Returns: 0=idle, 1=sweeping, 2=locked. */
int x662_cam_af_state(void);
int x662_cam_af_pos(void);

/* Rear AW36515 flash LED0 only (/sys/class/leds/white:flash/brightness). */
void x662_cam_set_flash(enum x662_flash_mode mode);
enum x662_flash_mode x662_cam_get_flash(void);

/* Save upright JPEG (quality 92) with standard EXIF header (Orientation=1, Make, Model).
 * If flash mode is ON and camera is rear, pulses LED0 briefly during capture and always restores 0.
 * Returns true on success and fills out_w/out_h with saved upright dimensions. */
bool x662_cam_save_jpeg(const char *path, int *out_w, int *out_h);

/* Copy newest frame rotated upright into tightly packed BGRA (Cairo ARGB32 little-endian). */
uint8_t *x662_cam_dup_upright_bgra(int *out_w, int *out_h);

/* Record live 60 FPS upright H.264 MP4 + 48 kHz stereo AAC mic audio via ffmpeg/libx264.
 * Runs off a bounded ring buffer fed directly from libcamera's requestCompleted callback
 * so the viewfinder stays live and zero camera-busy conflict occurs. */
bool x662_cam_rec_start(const char *path);
void x662_cam_rec_stop(size_t *out_bytes, double *out_fps, uint32_t *out_frames, uint32_t *out_dropped);
bool x662_cam_rec_active(void);
uint32_t x662_cam_rec_frames(void);
uint32_t x662_cam_rec_elapsed_ms(void);

#ifdef __cplusplus
}
#endif

#endif
