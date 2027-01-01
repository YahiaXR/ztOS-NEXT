// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * X662 libcamera backend for ztCamera.
 * Drives both internal cameras via libcamera SoftISP/GPUISP:
 *   - Rear:  s5k3l6xx (10-0010, Rotation=90) + dw9714 VCM (/dev/v4l-subdev5)
 *   - Front: gc08a3   (9-0012,  Rotation=270, mirrored preview)
 * Rear flash uses AW36515 LED0 only (/sys/class/leds/white:flash/brightness);
 * LED1 is never touched and LED0 is always restored to 0 on exit/switch/error.
 */
#include "x662-libcam.h"

#include <libcamera/libcamera.h>
#include <jpeglib.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/videodev2.h>
#include <memory>
#include <mutex>
#include <signal.h>
#include <string>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <thread>
#include <time.h>
#include <unistd.h>
#include <vector>

using namespace libcamera;

namespace {

constexpr const char *kFlashPath = "/sys/class/leds/white:flash/brightness";
constexpr int kFlashTorchLevel = 18;
constexpr int kFlashCaptureLevel = 55;
constexpr int kAfMin = 0;
constexpr int kAfMax = 1023;

struct MappedBuf {
	void *ptr = nullptr;
	size_t len = 0;
};

struct State {
	std::unique_ptr<CameraManager> cm;
	std::shared_ptr<Camera> cam;
	std::unique_ptr<CameraConfiguration> cfg;
	std::unique_ptr<FrameBufferAllocator> alloc;
	std::vector<std::unique_ptr<Request>> reqs;
	std::vector<MappedBuf> maps;
	Stream *stream = nullptr;

	int width = 0;
	int height = 0;
	int stride = 0;
	int rotation = 90;
	bool is_front = false;
	std::string model;
	std::string error;
	std::atomic<bool> running{false};

	std::mutex frame_mu;
	std::vector<uint8_t> latest;	/* tightly packed RGBA (w*h*4) */
	std::atomic<uint32_t> seq{0};

	/* Controls */
	std::mutex ctl_mu;
	int wb_idx = 0;
	int focus_idx = 0;
	int iso_idx = 0;
	int shutter_idx = 0;
	int ev_idx = 6;		/* 0.0 EV */
	float gamma_val = 2.2f;
	float contrast_val = 1.0f;

	/* dw9714 VCM lens */
	int lens_fd = -1;
	std::atomic<int> af_state{0};	/* 0=idle, 1=sweeping, 2=locked */
	std::atomic<int> af_pos{350};
	int af_wait = 0;
	int af_best_pos = 350;
	double af_best_score = -1.0;
	int af_stage = 0;		/* 0=coarse, 1=fine */
	int af_cur = 100;
	int af_end = 900;
	int af_step = 80;

	/* AW36515 flash LED0 */
	std::atomic<int> flash_mode{X662_FLASH_OFF};

	/* Async 60 FPS video recorder (libx264 + 48 kHz AAC via ffmpeg pipe) */
	static constexpr size_t kRecSlots = 8;
	std::atomic<bool> rec_active{false};
	std::atomic<uint32_t> rec_frames{0};
	std::atomic<uint32_t> rec_dropped{0};
	std::mutex rec_mu;
	std::condition_variable rec_cv;
	std::vector<uint8_t> rec_buf[kRecSlots];
	size_t rec_frame_bytes = 0;
	int rec_w = 0;
	int rec_h = 0;
	int rec_rot = 90;
	bool rec_mirror = false;
	size_t rec_head = 0;
	size_t rec_tail = 0;
	size_t rec_count = 0;
	int rec_pipe_fd = -1;
	pid_t rec_pid = -1;
	std::thread rec_thread;
	std::string rec_path;
	uint64_t rec_start_ns = 0;
	uint64_t rec_end_ns = 0;
} g;

uint64_t mono_ns()
{
	struct timespec ts{};
	::clock_gettime(CLOCK_MONOTONIC, &ts);
	return static_cast<uint64_t>(ts.tv_sec) * 1000000000ULL + static_cast<uint64_t>(ts.tv_nsec);
}

/* Fast BT.601 limited-range RGBA -> I420 (yuv420p) with zero transpose.
 * Rotation is stored losslessly in MP4 tkhd display_matrix (-display_rotation),
 * and front-camera mirroring is done in-line with zero extra pass.
 * Measured: 5.34 ms (187 fps) on A75, 6.45 ms (155 fps) on A55. */
void rgba_to_i420_fast(const uint8_t *src, int w, int h, bool flip_x,
		       uint8_t *y_dst, uint8_t *u_dst, uint8_t *v_dst)
{
	const int cw = w >> 1;
	const int step = flip_x ? -4 : 4;
	for (int dy = 0; dy < h; dy++) {
		const uint8_t *row = src + static_cast<size_t>(dy) * w * 4;
		const uint8_t *p = flip_x ? (row + static_cast<size_t>(w - 1) * 4) : row;
		uint8_t *yr = y_dst + static_cast<size_t>(dy) * w;
		if ((dy & 1) == 0) {
			uint8_t *ur = u_dst + static_cast<size_t>(dy >> 1) * cw;
			uint8_t *vr = v_dst + static_cast<size_t>(dy >> 1) * cw;
			for (int dx = 0; dx < w; dx++, p += step) {
				const int r = p[0], gr = p[1], b = p[2];
				yr[dx] = static_cast<uint8_t>(((66 * r + 129 * gr + 25 * b + 128) >> 8) + 16);
				if ((dx & 1) == 0) {
					const int cx = dx >> 1;
					ur[cx] = static_cast<uint8_t>(((-38 * r - 74 * gr + 112 * b + 128) >> 8) + 128);
					vr[cx] = static_cast<uint8_t>(((112 * r - 94 * gr - 18 * b + 128) >> 8) + 128);
				}
			}
		} else {
			for (int dx = 0; dx < w; dx++, p += step) {
				yr[dx] = static_cast<uint8_t>(((66 * p[0] + 129 * p[1] + 25 * p[2] + 128) >> 8) + 16);
			}
		}
	}
}

void rec_push_frame(const uint8_t *rgba, size_t nbytes)
{
	if (!g.rec_active.load(std::memory_order_acquire))
		return;
	std::lock_guard<std::mutex> lk(g.rec_mu);
	if (!g.rec_active.load(std::memory_order_relaxed) || nbytes != g.rec_frame_bytes)
		return;
	if (g.rec_count >= State::kRecSlots) {
		g.rec_dropped.fetch_add(1, std::memory_order_relaxed);
		return;
	}
	std::memcpy(g.rec_buf[g.rec_head].data(), rgba, nbytes);
	g.rec_head = (g.rec_head + 1) % State::kRecSlots;
	g.rec_count++;
	g.rec_cv.notify_one();
}

void rec_writer_loop()
{
	const int w = g.rec_w;
	const int h = g.rec_h;
	const int rot = g.rec_rot;
	const bool mirror = g.rec_mirror;
	/* With MP4 display_matrix rotation:
	 *   Rear  (rot=90,  !mirror): display_rotation=-90 (90 CW), flip_x=false
	 *   Front (rot=270,  mirror): display_rotation=-90 (90 CW), flip_x=true */
	const bool flip_x = (rot == 270 && mirror) || (rot == 90 && mirror) || (rot == 0 && mirror);
	const size_t y_size = static_cast<size_t>(w) * static_cast<size_t>(h);
	const size_t uv_size = y_size / 4;
	const size_t i420_size = y_size + uv_size * 2;
	std::vector<uint8_t> i420(i420_size);
	uint8_t *y_dst = i420.data();
	uint8_t *u_dst = y_dst + y_size;
	uint8_t *v_dst = u_dst + uv_size;

	for (;;) {
		size_t slot = 0;
		int fd = -1;
		{
			std::unique_lock<std::mutex> lk(g.rec_mu);
			g.rec_cv.wait(lk, [] {
				return g.rec_count > 0 || !g.rec_active.load(std::memory_order_relaxed);
			});
			if (g.rec_count == 0)
				break;
			slot = g.rec_tail;
			fd = g.rec_pipe_fd;
		}
		if (fd < 0)
			break;
		rgba_to_i420_fast(g.rec_buf[slot].data(), w, h, flip_x, y_dst, u_dst, v_dst);
		{
			std::lock_guard<std::mutex> lk(g.rec_mu);
			g.rec_tail = (g.rec_tail + 1) % State::kRecSlots;
			g.rec_count--;
		}
		const uint8_t *p = i420.data();
		size_t left = i420_size;
		bool ok = true;
		while (left > 0) {
			ssize_t wret = ::write(fd, p, left);
			if (wret < 0 && errno == EINTR)
				continue;
			if (wret <= 0) {
				ok = false;
				break;
			}
			p += wret;
			left -= static_cast<size_t>(wret);
		}
		if (!ok) {
			g.rec_active.store(false, std::memory_order_release);
			break;
		}
		g.rec_frames.fetch_add(1, std::memory_order_relaxed);
	}
}

void flash_write(int val)
{
	if (val < 0)
		val = 0;
	if (val > 107)
		val = 107;
	int fd = ::open(kFlashPath, O_WRONLY | O_CLOEXEC);
	if (fd < 0)
		return;
	char buf[16];
	int n = std::snprintf(buf, sizeof(buf), "%d\n", val);
	if (n > 0)
		(void)::write(fd, buf, static_cast<size_t>(n));
	::close(fd);
}

int find_dw9714_fd()
{
	DIR *d = ::opendir("/sys/class/video4linux");
	if (!d)
		return -1;
	int found = -1;
	while (struct dirent *e = ::readdir(d)) {
		if (std::strncmp(e->d_name, "v4l-subdev", 10) != 0)
			continue;
		char name_path[128], name[64] = {};
		std::snprintf(name_path, sizeof(name_path), "/sys/class/video4linux/%s/name", e->d_name);
		int nf = ::open(name_path, O_RDONLY | O_CLOEXEC);
		if (nf < 0)
			continue;
		ssize_t nr = ::read(nf, name, sizeof(name) - 1);
		::close(nf);
		if (nr > 0 && std::strstr(name, "dw9714") != nullptr) {
			char dev_path[64];
			std::snprintf(dev_path, sizeof(dev_path), "/dev/%s", e->d_name);
			found = ::open(dev_path, O_RDWR | O_CLOEXEC);
			break;
		}
	}
	::closedir(d);
	return found;
}

void lens_set(int pos)
{
	pos = std::clamp(pos, kAfMin, kAfMax);
	g.af_pos.store(pos);
	if (g.lens_fd < 0)
		return;
	struct v4l2_control c{};
	c.id = V4L2_CID_FOCUS_ABSOLUTE;
	c.value = pos;
	(void)::ioctl(g.lens_fd, VIDIOC_S_CTRL, &c);
}

double compute_focus_score(const uint8_t *rgba, int w, int h)
{
	if (!rgba || w < 16 || h < 16)
		return 0.0;
	const int x0 = w / 4, x1 = (w * 3) / 4;
	const int y0 = h / 4, y1 = (h * 3) / 4;
	double sum = 0.0;
	int count = 0;
	for (int y = y0; y < y1 - 2; y += 4) {
		const uint8_t *r0 = rgba + static_cast<size_t>(y) * w * 4;
		const uint8_t *r1 = rgba + static_cast<size_t>(y + 2) * w * 4;
		for (int x = x0; x < x1 - 2; x += 4) {
			int g00 = r0[x * 4 + 1];
			int g01 = r0[(x + 2) * 4 + 1];
			int g10 = r1[x * 4 + 1];
			int dx = g01 - g00;
			int dy = g10 - g00;
			sum += static_cast<double>(dx * dx + dy * dy);
			count++;
		}
	}
	return count > 0 ? sum / count : 0.0;
}

void step_af(const uint8_t *rgba, int w, int h)
{
	if (g.is_front || g.lens_fd < 0 || g.af_state.load() != 1)
		return;
	if (g.af_wait > 0) {
		g.af_wait--;
		return;
	}
	double score = compute_focus_score(rgba, w, h);
	if (score > g.af_best_score) {
		g.af_best_score = score;
		g.af_best_pos = g.af_cur;
	}
	g.af_cur += g.af_step;
	if (g.af_cur > g.af_end) {
		if (g.af_stage == 0) {
			g.af_stage = 1;
			g.af_cur = std::max(kAfMin, g.af_best_pos - 90);
			g.af_end = std::min(kAfMax, g.af_best_pos + 90);
			g.af_step = 30;
			lens_set(g.af_cur);
			g.af_wait = 2;
		} else {
			lens_set(g.af_best_pos);
			g.af_state.store(2);	/* locked */
		}
	} else {
		lens_set(g.af_cur);
		g.af_wait = 2;
	}
}

void apply_request_controls(Request *req)
{
	float gamma_v, contrast_v;
	{
		std::lock_guard<std::mutex> lk(g.ctl_mu);
		gamma_v = g.gamma_val;
		contrast_v = g.contrast_val;
	}
	ControlList &cl = req->controls();
	cl.set(controls::Gamma, gamma_v);
	cl.set(controls::Contrast, contrast_v);
}

void request_complete(Request *req)
{
	if (!g.running.load() || req->status() == Request::RequestCancelled)
		return;

	const auto &bufs = req->buffers();
	auto it = bufs.find(g.stream);
	if (it != bufs.end()) {
		FrameBuffer *fb = it->second;
		const auto &planes = fb->planes();
		if (!planes.empty()) {
			size_t idx = 0;
			for (size_t i = 0; i < g.reqs.size(); i++) {
				if (g.reqs[i].get() == req) {
					idx = i;
					break;
				}
			}
			if (idx < g.maps.size() && g.maps[idx].ptr) {
				const uint8_t *src = static_cast<const uint8_t *>(g.maps[idx].ptr);
				const size_t row_bytes = static_cast<size_t>(g.width) * 4;
				const size_t src_stride = g.stride > 0 ? static_cast<size_t>(g.stride) : row_bytes;
				const size_t need = row_bytes * static_cast<size_t>(g.height);
				if (planes[0].length >= src_stride * static_cast<size_t>(g.height - 1) + row_bytes) {
					std::lock_guard<std::mutex> lk(g.frame_mu);
					if (g.latest.size() != need)
						g.latest.resize(need);
					if (src_stride == row_bytes) {
						std::memcpy(g.latest.data(), src, need);
					} else {
						for (int y = 0; y < g.height; y++) {
							std::memcpy(g.latest.data() + static_cast<size_t>(y) * row_bytes,
								    src + static_cast<size_t>(y) * src_stride,
								    row_bytes);
						}
					}
					step_af(g.latest.data(), g.width, g.height);
					if (g.rec_active.load(std::memory_order_relaxed))
						rec_push_frame(g.latest.data(), need);
					g.seq.fetch_add(1, std::memory_order_release);
				}
			}
		}
	}

	req->reuse(Request::ReuseBuffers);
	apply_request_controls(req);
	if (g.running.load() && g.cam)
		g.cam->queueRequest(req);
}

bool ensure_manager()
{
	if (g.cm)
		return true;
	auto cm = std::make_unique<CameraManager>();
	if (cm->start() != 0) {
		g.error = "libcamera CameraManager start failed";
		return false;
	}
	g.cm = std::move(cm);
	return true;
}

std::shared_ptr<Camera> find_camera(bool want_front)
{
	const int target = want_front ? properties::CameraLocationFront : properties::CameraLocationBack;
	for (const auto &c : g.cm->cameras()) {
		auto loc = c->properties().get(properties::Location);
		if (loc && *loc == target)
			return c;
	}
	if (!g.cm->cameras().empty())
		return g.cm->cameras().front();
	return nullptr;
}

void rotate_rgba_upright(const uint8_t *src, int sw, int sh, int rot_deg, bool mirror_x,
			 std::vector<uint8_t> &dst, int &dw, int &dh)
{
	if (rot_deg == 90 || rot_deg == 270) {
		dw = sh;
		dh = sw;
	} else {
		dw = sw;
		dh = sh;
	}
	dst.resize(static_cast<size_t>(dw) * dh * 4);
	for (int sy = 0; sy < sh; sy++) {
		for (int sx = 0; sx < sw; sx++) {
			int dx, dy;
			if (rot_deg == 90) {
				dx = sh - 1 - sy;
				dy = sx;
			} else if (rot_deg == 270) {
				dx = sy;
				dy = sw - 1 - sx;
			} else if (rot_deg == 180) {
				dx = sw - 1 - sx;
				dy = sh - 1 - sy;
			} else {
				dx = sx;
				dy = sy;
			}
			if (mirror_x)
				dx = dw - 1 - dx;
			const uint8_t *p = src + (static_cast<size_t>(sy) * sw + sx) * 4;
			uint8_t *q = dst.data() + (static_cast<size_t>(dy) * dw + dx) * 4;
			q[0] = p[0];
			q[1] = p[1];
			q[2] = p[2];
			q[3] = 255;
		}
	}
}

void write_exif_app1(j_compress_ptr cinfo, const char *make, const char *model)
{
	/* Minimal valid TIFF/EXIF header (little-endian):
	 * IFD0: Make (0x010f), Model (0x0110), Orientation=1 (0x0112), Software (0x0131). */
	const char *sw = "ztCamera X662";
	uint8_t buf[256];
	std::memset(buf, 0, sizeof(buf));
	std::memcpy(buf, "Exif\0\0", 6);
	uint8_t *t = buf + 6;
	/* TIFF header: II, 0x002A, IFD0 offset = 8 */
	t[0] = 'I'; t[1] = 'I'; t[2] = 0x2A; t[3] = 0x00;
	t[4] = 8;
	auto put16 = [](uint8_t *p, uint16_t v) { p[0] = v & 0xff; p[1] = (v >> 8) & 0xff; };
	auto put32 = [](uint8_t *p, uint32_t v) {
		p[0] = v & 0xff; p[1] = (v >> 8) & 0xff;
		p[2] = (v >> 16) & 0xff; p[3] = (v >> 24) & 0xff;
	};
	const uint16_t nent = 4;
	put16(t + 8, nent);
	uint32_t data_off = 8 + 2 + nent * 12 + 4;
	auto add_ascii = [&](int i, uint16_t tag, const char *s) {
		uint32_t len = static_cast<uint32_t>(std::strlen(s) + 1);
		uint8_t *e = t + 10 + i * 12;
		put16(e, tag);
		put16(e + 2, 2); /* ASCII */
		put32(e + 4, len);
		if (len <= 4) {
			std::memcpy(e + 8, s, len);
		} else {
			put32(e + 8, data_off);
			std::memcpy(t + data_off, s, len);
			data_off += len;
		}
	};
	add_ascii(0, 0x010F, make);
	add_ascii(1, 0x0110, model);
	{
		uint8_t *e = t + 10 + 2 * 12;
		put16(e, 0x0112); /* Orientation */
		put16(e + 2, 3);  /* SHORT */
		put32(e + 4, 1);
		put16(e + 8, 1);  /* top-left (already rotated upright) */
	}
	add_ascii(3, 0x0131, sw);
	put32(t + 10 + nent * 12, 0);
	jpeg_write_marker(cinfo, JPEG_APP0 + 1, buf, static_cast<unsigned int>(6 + data_off));
}

} /* namespace */

extern "C" {

bool x662_cam_available(void)
{
	if (!ensure_manager())
		return false;
	return !g.cm->cameras().empty();
}

bool x662_cam_open(enum x662_cam_id cam)
{
	x662_cam_close();
	if (!ensure_manager())
		return false;

	bool want_front = (cam == X662_CAM_FRONT);
	std::shared_ptr<Camera> c = find_camera(want_front);
	if (!c) {
		g.error = "camera not found";
		return false;
	}
	if (c->acquire() != 0) {
		g.error = "camera busy";
		return false;
	}

	auto cfg = c->generateConfiguration({ StreamRole::Viewfinder });
	if (!cfg || cfg->empty()) {
		c->release();
		g.error = "generateConfiguration failed";
		return false;
	}
	StreamConfiguration &sc = cfg->at(0);
	sc.pixelFormat = formats::ABGR8888;
	/* True 60 FPS 720p HD on both cameras:
	 *   - Rear  s5k3l6xx (2104x1560 60.00 fps mode -> 1280x720 SoftISP)
	 *   - Front gc08a3   (1920x1080 60.28 fps mode -> 1280x720 SoftISP) */
	sc.size = { 1280, 720 };
	if (cfg->validate() == CameraConfiguration::Invalid) {
		c->release();
		g.error = "camera configuration invalid";
		return false;
	}
	if (c->configure(cfg.get()) != 0) {
		c->release();
		g.error = "camera configure failed";
		return false;
	}

	auto alloc = std::make_unique<FrameBufferAllocator>(c);
	Stream *stream = sc.stream();
	if (alloc->allocate(stream) < 0) {
		c->release();
		g.error = "buffer allocation failed";
		return false;
	}

	const auto &buffers = alloc->buffers(stream);
	std::vector<MappedBuf> maps;
	std::vector<std::unique_ptr<Request>> reqs;
	maps.reserve(buffers.size());
	reqs.reserve(buffers.size());

	for (const auto &fb : buffers) {
		const auto &planes = fb->planes();
		if (planes.empty()) {
			g.error = "empty plane";
			break;
		}
		void *p = ::mmap(nullptr, planes[0].length, PROT_READ, MAP_SHARED,
				 planes[0].fd.get(), planes[0].offset);
		if (p == MAP_FAILED) {
			g.error = "mmap failed";
			break;
		}
		maps.push_back({ p, planes[0].length });
		auto req = c->createRequest();
		if (!req || req->addBuffer(stream, fb.get()) < 0) {
			g.error = "createRequest failed";
			break;
		}
		reqs.push_back(std::move(req));
	}

	if (reqs.size() != buffers.size() || reqs.empty()) {
		for (auto &m : maps) {
			if (m.ptr)
				::munmap(m.ptr, m.len);
		}
		c->release();
		return false;
	}

	g.cam = std::move(c);
	g.cfg = std::move(cfg);
	g.alloc = std::move(alloc);
	g.stream = stream;
	g.maps = std::move(maps);
	g.reqs = std::move(reqs);
	g.width = static_cast<int>(sc.size.width);
	g.height = static_cast<int>(sc.size.height);
	g.stride = static_cast<int>(sc.stride);
	g.is_front = want_front;
	g.rotation = g.cam->properties().get(properties::Rotation).value_or(want_front ? 270 : 90);
	g.model = g.cam->properties().get(properties::Model).value_or(want_front ? "gc08a3" : "s5k3l6xx");
	g.seq.store(0);
	g.error.clear();

	if (!want_front) {
		g.lens_fd = find_dw9714_fd();
		lens_set(350);
	}

	g.cam->requestCompleted.connect(request_complete);
	g.running.store(true);
	if (g.cam->start() != 0) {
		g.error = "camera start failed";
		x662_cam_close();
		return false;
	}
	for (auto &req : g.reqs) {
		apply_request_controls(req.get());
		if (g.cam->queueRequest(req.get()) < 0) {
			g.error = "queueRequest failed";
			x662_cam_close();
			return false;
		}
	}

	/* Restore torch if user switched back to rear while torch enabled? No: keep safe off. */
	g.flash_mode.store(X662_FLASH_OFF);
	flash_write(0);
	return true;
}

void x662_cam_close(void)
{
	x662_cam_rec_stop(nullptr, nullptr, nullptr, nullptr);
	flash_write(0);
	g.flash_mode.store(X662_FLASH_OFF);
	g.running.store(false);
	g.af_state.store(0);
	if (g.cam) {
		g.cam->stop();
		g.cam->requestCompleted.disconnect(request_complete);
	}
	g.reqs.clear();
	for (auto &m : g.maps) {
		if (m.ptr)
			::munmap(m.ptr, m.len);
	}
	g.maps.clear();
	g.alloc.reset();
	g.cfg.reset();
	g.stream = nullptr;
	if (g.cam) {
		g.cam->release();
		g.cam.reset();
	}
	if (g.lens_fd >= 0) {
		::close(g.lens_fd);
		g.lens_fd = -1;
	}
	g.width = g.height = g.stride = 0;
}

void x662_cam_shutdown(void)
{
	x662_cam_close();
	if (g.cm) {
		g.cm->stop();
		g.cm.reset();
	}
}

int x662_cam_width(void) { return g.width; }
int x662_cam_height(void) { return g.height; }
int x662_cam_rotation(void) { return g.rotation; }
bool x662_cam_is_front(void) { return g.is_front; }
uint32_t x662_cam_seq(void) { return g.seq.load(std::memory_order_acquire); }
const char *x662_cam_model(void) { return g.model.c_str(); }
const char *x662_cam_error(void) { return g.error.c_str(); }

bool x662_cam_copy_frame(uint8_t *dst_rgba, size_t dst_cap, int *out_w, int *out_h, uint32_t *in_out_seq)
{
	uint32_t s = g.seq.load(std::memory_order_acquire);
	if (s == 0 || (in_out_seq && s == *in_out_seq))
		return false;
	std::lock_guard<std::mutex> lk(g.frame_mu);
	if (g.latest.empty() || dst_cap < g.latest.size())
		return false;
	std::memcpy(dst_rgba, g.latest.data(), g.latest.size());
	if (out_w) *out_w = g.width;
	if (out_h) *out_h = g.height;
	if (in_out_seq) *in_out_seq = s;
	return true;
}

void x662_cam_set_controls(int wb_idx, int focus_idx, int iso_idx, int shutter_idx, int ev_idx)
{
	{
		std::lock_guard<std::mutex> lk(g.ctl_mu);
		g.wb_idx = wb_idx;
		g.focus_idx = focus_idx;
		g.iso_idx = iso_idx;
		g.shutter_idx = shutter_idx;
		g.ev_idx = ev_idx;
		/* EV index 0..12 maps -3.0..+3.0 stops -> Gamma curve around 2.2 */
		float stops = (ev_idx - 6) * 0.5f;
		g.gamma_val = std::clamp(2.2f * std::pow(1.22f, stops), 0.5f, 4.5f);
		/* Subtle contrast boost at higher ISO or neutral 1.05 */
		g.contrast_val = iso_idx > 0 ? 1.12f : 1.05f;
	}
	/* Focus presets on rear dw9714 VCM */
	if (!g.is_front && g.lens_fd >= 0 && focus_idx > 0) {
		g.af_state.store(0);
		if (focus_idx == 1)
			lens_set(720);	/* macro */
		else if (focus_idx == 2)
			lens_set(350);	/* normal */
		else if (focus_idx == 3)
			lens_set(120);	/* infinity */
	}
}

void x662_cam_trigger_af(void)
{
	if (g.is_front || g.lens_fd < 0)
		return;
	g.af_stage = 0;
	g.af_cur = 100;
	g.af_end = 900;
	g.af_step = 100;
	g.af_best_score = -1.0;
	g.af_best_pos = 350;
	g.af_wait = 2;
	lens_set(g.af_cur);
	g.af_state.store(1);
}

int x662_cam_af_state(void) { return g.af_state.load(); }
int x662_cam_af_pos(void) { return g.af_pos.load(); }

void x662_cam_set_flash(enum x662_flash_mode mode)
{
	if (g.is_front) {
		g.flash_mode.store(X662_FLASH_OFF);
		flash_write(0);
		return;
	}
	g.flash_mode.store(mode);
	flash_write(mode == X662_FLASH_TORCH ? kFlashTorchLevel : 0);
}

enum x662_flash_mode x662_cam_get_flash(void)
{
	return static_cast<enum x662_flash_mode>(g.flash_mode.load());
}

bool x662_cam_save_jpeg(const char *path, int *out_w, int *out_h)
{
	if (!path || g.seq.load() == 0)
		return false;

	bool pulsed_flash = false;
	if (!g.is_front && g.flash_mode.load() == X662_FLASH_ON) {
		uint32_t target = g.seq.load() + 3;
		flash_write(kFlashCaptureLevel);
		pulsed_flash = true;
		for (int i = 0; i < 40 && g.seq.load() < target; i++)
			::usleep(10000);
	}

	std::vector<uint8_t> raw;
	int sw = 0, sh = 0;
	{
		std::lock_guard<std::mutex> lk(g.frame_mu);
		raw = g.latest;
		sw = g.width;
		sh = g.height;
	}
	if (pulsed_flash)
		flash_write(0);

	if (raw.empty() || sw <= 0 || sh <= 0)
		return false;

	std::vector<uint8_t> up;
	int dw = 0, dh = 0;
	rotate_rgba_upright(raw.data(), sw, sh, g.rotation, g.is_front, up, dw, dh);

	FILE *fp = std::fopen(path, "wb");
	if (!fp)
		return false;

	struct jpeg_compress_struct cinfo{};
	struct jpeg_error_mgr jerr{};
	cinfo.err = jpeg_std_error(&jerr);
	jpeg_create_compress(&cinfo);
	jpeg_stdio_dest(&cinfo, fp);
	cinfo.image_width = static_cast<JDIMENSION>(dw);
	cinfo.image_height = static_cast<JDIMENSION>(dh);
	cinfo.input_components = 4;
	cinfo.in_color_space = JCS_EXT_RGBA;
	jpeg_set_defaults(&cinfo);
	jpeg_set_quality(&cinfo, 92, TRUE);
	jpeg_start_compress(&cinfo, TRUE);
	write_exif_app1(&cinfo, "Infinix", g.is_front ? "Hot 11 (X662) Front" : "Hot 11 (X662) Rear");

	while (cinfo.next_scanline < cinfo.image_height) {
		JSAMPROW row = up.data() + static_cast<size_t>(cinfo.next_scanline) * dw * 4;
		jpeg_write_scanlines(&cinfo, &row, 1);
	}
	jpeg_finish_compress(&cinfo);
	jpeg_destroy_compress(&cinfo);
	int rc = std::fclose(fp);
	if (rc != 0)
		return false;
	if (out_w) *out_w = dw;
	if (out_h) *out_h = dh;
	return true;
}

uint8_t *x662_cam_dup_upright_bgra(int *out_w, int *out_h)
{
	std::vector<uint8_t> raw;
	int sw = 0, sh = 0;
	{
		std::lock_guard<std::mutex> lk(g.frame_mu);
		raw = g.latest;
		sw = g.width;
		sh = g.height;
	}
	if (raw.empty() || sw <= 0 || sh <= 0)
		return nullptr;

	std::vector<uint8_t> up;
	int dw = 0, dh = 0;
	rotate_rgba_upright(raw.data(), sw, sh, g.rotation, g.is_front, up, dw, dh);
	/* Swap R <-> B for Cairo ARGB32 little-endian (B, G, R, A) */
	uint8_t *out = static_cast<uint8_t *>(std::malloc(up.size()));
	if (!out)
		return nullptr;
	for (size_t i = 0; i < up.size(); i += 4) {
		out[i]     = up[i + 2];
		out[i + 1] = up[i + 1];
		out[i + 2] = up[i];
		out[i + 3] = 255;
	}
	if (out_w) *out_w = dw;
	if (out_h) *out_h = dh;
	return out;
}

bool x662_cam_rec_start(const char *path)
{
	if (!path || !g.running.load() || g.width <= 0 || g.height <= 0) {
		g.error = "camera not running";
		return false;
	}
	if (g.rec_active.load())
		return true;

	::signal(SIGPIPE, SIG_IGN);

	int pfd[2];
	if (::pipe2(pfd, O_CLOEXEC) != 0) {
		g.error = "pipe2 failed";
		return false;
	}
	/* Enlarge pipe buffer so brief scheduler jitter never drops frames. */
#ifdef F_SETPIPE_SZ
	(void)::fcntl(pfd[1], F_SETPIPE_SZ, 8 * 1024 * 1024);
#endif

	char size_arg[32];
	std::snprintf(size_arg, sizeof(size_arg), "%dx%d", g.width, g.height);
	/* Zero-CPU MP4 tkhd display_matrix rotation tag (both rear 90 CW and front 270 CW+mirror
	 * reduce to -90 CW playback rotation; front mirror is handled inline in rgba_to_i420_fast). */
	const char *rot_deg = (g.rotation == 90 || g.rotation == 270) ? "-90" :
			      (g.rotation == 180) ? "180" : "0";

	std::string out_path(path);
	pid_t pid = ::fork();
	if (pid < 0) {
		::close(pfd[0]);
		::close(pfd[1]);
		g.error = "fork failed";
		return false;
	}
	if (pid == 0) {
		::dup2(pfd[0], STDIN_FILENO);
		::close(pfd[0]);
		::close(pfd[1]);
		int devnull = ::open("/dev/null", O_WRONLY);
		if (devnull >= 0) {
			::dup2(devnull, STDOUT_FILENO);
			::close(devnull);
		}
		/* Match PipeWire/Pulse user runtime dir if invoked cleanly. */
		if (!::getenv("XDG_RUNTIME_DIR"))
			::setenv("XDG_RUNTIME_DIR", "/run/user/1000", 1);

		const char *argv[] = {
			"ffmpeg",
			"-hide_banner", "-loglevel", "error", "-y",
			"-noautorotate", "-display_rotation", rot_deg,
			"-f", "rawvideo", "-pix_fmt", "yuv420p",
			"-s", size_arg,
			"-use_wallclock_as_timestamps", "1",
			"-i", "pipe:0",
			"-f", "pulse",
			"-i", "alsa_input.platform-sound.HiFi__Mic__source",
			"-c:v", "libx264", "-preset", "ultrafast", "-tune", "zerolatency",
			"-crf", "25", "-maxrate", "5M", "-bufsize", "5M", "-threads", "6",
			"-fps_mode", "passthrough",
			"-c:a", "aac", "-b:a", "128k", "-ar", "48000", "-ac", "2",
			"-shortest",
			"-movflags", "+faststart",
			out_path.c_str(),
			nullptr
		};
		::execvp("ffmpeg", const_cast<char *const *>(argv));
		::_exit(127);
	}

	::close(pfd[0]);
	size_t fbytes = static_cast<size_t>(g.width) * static_cast<size_t>(g.height) * 4;
	{
		std::lock_guard<std::mutex> lk(g.rec_mu);
		g.rec_frame_bytes = fbytes;
		g.rec_w = g.width;
		g.rec_h = g.height;
		g.rec_rot = g.rotation;
		g.rec_mirror = g.is_front;
		for (size_t i = 0; i < State::kRecSlots; i++)
			g.rec_buf[i].resize(fbytes);
		g.rec_head = 0;
		g.rec_tail = 0;
		g.rec_count = 0;
		g.rec_pipe_fd = pfd[1];
		g.rec_pid = pid;
		g.rec_path = out_path;
		g.rec_frames.store(0);
		g.rec_dropped.store(0);
		g.rec_start_ns = mono_ns();
		g.rec_end_ns = 0;
		g.rec_active.store(true, std::memory_order_release);
	}
	g.rec_thread = std::thread(rec_writer_loop);
	return true;
}

void x662_cam_rec_stop(size_t *out_bytes, double *out_fps, uint32_t *out_frames, uint32_t *out_dropped)
{
	pid_t pid = -1;
	int fd = -1;
	std::string path;
	uint64_t t0 = 0;
	{
		std::lock_guard<std::mutex> lk(g.rec_mu);
		if (g.rec_pid < 0 && !g.rec_thread.joinable())
			return;
		g.rec_active.store(false, std::memory_order_release);
		g.rec_end_ns = mono_ns();
		t0 = g.rec_start_ns;
		path = g.rec_path;
	}
	g.rec_cv.notify_all();
	if (g.rec_thread.joinable())
		g.rec_thread.join();

	{
		std::lock_guard<std::mutex> lk(g.rec_mu);
		fd = g.rec_pipe_fd;
		g.rec_pipe_fd = -1;
		pid = g.rec_pid;
		g.rec_pid = -1;
	}
	if (fd >= 0)
		::close(fd);	/* EOF -> ffmpeg stops pulse (-shortest), flushes moov + faststart */

	if (pid > 0) {
		bool reaped = false;
		for (int i = 0; i < 60; i++) {
			int st = 0;
			pid_t r = ::waitpid(pid, &st, WNOHANG);
			if (r == pid || r < 0) {
				reaped = true;
				break;
			}
			::usleep(100000);
		}
		if (!reaped) {
			::kill(pid, SIGTERM);
			for (int i = 0; i < 20; i++) {
				int st = 0;
				if (::waitpid(pid, &st, WNOHANG) != 0) {
					reaped = true;
					break;
				}
				::usleep(50000);
			}
		}
		if (!reaped) {
			::kill(pid, SIGKILL);
			int st = 0;
			(void)::waitpid(pid, &st, 0);
		}
	}

	uint32_t frames = g.rec_frames.load();
	uint32_t dropped = g.rec_dropped.load();
	double dur_s = (g.rec_end_ns > t0) ? static_cast<double>(g.rec_end_ns - t0) / 1e9 : 0.0;
	double fps = dur_s > 0.05 ? static_cast<double>(frames) / dur_s : 0.0;
	std::fprintf(stderr, "ztcamera-rec: %s %u frames, %u dropped, %.2f fps (%.2f s)\n",
		     g.is_front ? "front" : "rear", frames, dropped, fps, dur_s);
	size_t bytes = 0;
	if (!path.empty()) {
		struct stat st{};
		if (::stat(path.c_str(), &st) == 0 && st.st_size > 0)
			bytes = static_cast<size_t>(st.st_size);
	}
	for (size_t i = 0; i < State::kRecSlots; i++) {
		std::vector<uint8_t>().swap(g.rec_buf[i]);
	}
	g.rec_frame_bytes = 0;

	if (out_bytes) *out_bytes = bytes;
	if (out_fps) *out_fps = fps;
	if (out_frames) *out_frames = frames;
	if (out_dropped) *out_dropped = dropped;
}

bool x662_cam_rec_active(void) { return g.rec_active.load(std::memory_order_acquire); }
uint32_t x662_cam_rec_frames(void) { return g.rec_frames.load(std::memory_order_relaxed); }
uint32_t x662_cam_rec_elapsed_ms(void)
{
	if (!g.rec_active.load(std::memory_order_acquire))
		return 0;
	uint64_t now = mono_ns();
	uint64_t t0 = g.rec_start_ns;
	return now > t0 ? static_cast<uint32_t>((now - t0) / 1000000ULL) : 0;
}

} /* extern "C" */
