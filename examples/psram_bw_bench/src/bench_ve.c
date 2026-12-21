/*
 * Copyright (c) 2026 Yuzuki Tsuru
 * SPDX-License-Identifier: Apache-2.0
 */

#include "bench.h"
#include "mtop_sampler.h"
#include "video_source.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <zephyr/cache.h>
#include <zephyr/device.h>
#include <zephyr/drivers/display.h>
#include <zephyr/drivers/display/display_sunxi.h>
#include <zephyr/drivers/g2d.h>
#include <zephyr/drivers/vdec.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/printk.h>

static const struct device *const vdec_dev = DEVICE_DT_GET(DT_NODELABEL(ve));
static const struct device *const g2d_dev = DEVICE_DT_GET(DT_NODELABEL(g2d));
static const struct device *const disp_dev = DEVICE_DT_GET(DT_CHOSEN(zephyr_display));

static int run_ve_once(bool with_disp, bool with_g2d, const char *limit_label)
{
	struct video_source vs;
	struct vdec_stream *stream = NULL;
	struct vdec_frame cur_frame = {0}, held_frame = {0};
	bool has_held = false;
	struct display_capabilities disp_caps = {0};
	struct g2d_surface fb_surf = {0};
	int ret;

	if (!device_is_ready(vdec_dev)) {
		printk("[ve] VDEC device not ready\n");
		return -ENODEV;
	}
	if (with_disp && !device_is_ready(disp_dev)) {
		printk("[ve] Display device not ready\n");
		return -ENODEV;
	}
	if (with_g2d && !device_is_ready(g2d_dev)) {
		printk("[ve] G2D device not ready\n");
		return -ENODEV;
	}
	if (!g_bench_cfg.sd_mounted) {
		ret = bench_mount_sd();
		if (ret != 0) {
			printk("[ve] SD card not mounted (%d)\n", ret);
			return ret;
		}
	}

	ret = video_source_open(&vs, g_bench_cfg.video_path, g_bench_cfg.preload_video);
	if (ret != 0) {
		return ret;
	}

	if (with_disp) {
		display_get_capabilities(disp_dev, &disp_caps);
		display_sunxi_hide_yuv(disp_dev);
		display_blanking_off(disp_dev);
	} else if (device_is_ready(disp_dev)) {
		display_sunxi_hide_yuv(disp_dev);
		display_blanking_on(disp_dev);
	}

	if (with_g2d) {
		uint32_t fb_stride = 0;
		void *fb = display_sunxi_framebuffer(disp_dev, &fb_stride);

		if (!fb) {
			printk("[ve_g2d_disp] display_sunxi_framebuffer returned NULL\n");
			ret = -ENOTSUP;
			goto out;
		}
		fb_surf.format = G2D_PIXFMT_RGB565;
		fb_surf.width = disp_caps.x_resolution;
		fb_surf.height = disp_caps.y_resolution;
		fb_surf.plane[0] = fb;
		fb_surf.pitch[0] = fb_stride;
	}

	const struct vdec_stream_config scfg = {
		.codec = VDEC_CODEC_H264,
		.format = VDEC_FORMAT_NV12,
		.no_cache_ops = true,
		.holding_frames = (with_disp && !with_g2d) ? 2 : VDEC_HOLD_NONE,
	};

	ret = vdec_stream_open(vdec_dev, &scfg, &stream);
	if (ret != 0) {
		printk("[ve] vdec_stream_open failed: %d\n", ret);
		goto out;
	}

	const char *tag = with_g2d ? "ve_g2d_disp" : (with_disp ? "ve_disp" : "ve");
	const char *desc = with_g2d ? "VE H.264 -> G2D NV12->RGB565 -> DE" :
			   (with_disp ? "VE H.264 -> DE YUV direct" : "VE H.264 decode only (DE off)");

	printk("\n[%s] starting (%s, %s)...\n", tag, g_bench_cfg.video_path,
	       vs.preload_buf ? "RAM preload" : "SD stream");

	mtop_sampler_start(g_bench_cfg.warmup_ms, g_bench_cfg.window_ms, g_bench_cfg.num_windows,
			   g_bench_cfg.peak_mbps);

	const uint8_t *nal_ptr = NULL;
	size_t nal_len = 0, nal_used = 0;
	int64_t nal_pts = -1;
	uint32_t frames = 0;

	while (!mtop_sampler_done()) {
		ret = vdec_stream_get_frame(vdec_dev, stream, &cur_frame);
		if (ret == 0) {
			if (mtop_sampler_in_window()) {
				frames++;
			}
			if (with_g2d) {
				struct g2d_surface src = {
					.format = (cur_frame.format == VDEC_FORMAT_NV21)
							  ? G2D_PIXFMT_NV21
							  : G2D_PIXFMT_NV12,
					.width = cur_frame.width,
					.height = cur_frame.height,
					.plane = { cur_frame.plane[0], cur_frame.plane[1], NULL },
					.pitch = { cur_frame.stride[0], cur_frame.stride[1], 0 },
				};
				struct g2d_rect sr = { 0, 0, cur_frame.width, cur_frame.height };
				struct g2d_rect dr = { 0, 0, fb_surf.width, fb_surf.height };

				if (with_disp) {
					display_sunxi_wait_vsync(disp_dev, 50);
				}
				g2d_blit(g2d_dev, &src, &sr, &fb_surf, &dr, G2D_ROTATE_0,
					 G2D_FLAG_NO_CACHE_OPS | G2D_FLAG_YUV_BT709);
				vdec_frame_release(vdec_dev, &cur_frame);
			} else if (with_disp) {
				struct display_sunxi_yuv img = {
					.y = cur_frame.plane[0],
					.uv = cur_frame.plane[1],
					.nv21 = (cur_frame.format == VDEC_FORMAT_NV21),
					.width = cur_frame.width,
					.height = cur_frame.height,
					.stride_y = cur_frame.stride[0],
					.stride_uv = cur_frame.stride[1],
					.full_range = false,
					.bt709 = true,
					.nonblock = false,
				};
				display_sunxi_show_yuv(disp_dev, &img);
				if (has_held) {
					vdec_frame_release(vdec_dev, &held_frame);
				}
				held_frame = cur_frame;
				has_held = true;
			} else {
				vdec_frame_release(vdec_dev, &cur_frame);
			}
			continue;
		}
		if (ret == -EBUSY) {
			k_msleep(1);
			continue;
		}
		if (ret != -EAGAIN) {
			printk("[%s] vdec_stream_get_frame error %d\n", tag, ret);
			break;
		}

		/* Need more bitstream data */
		if (nal_used >= nal_len) {
			ret = video_source_next(&vs, &nal_ptr, &nal_len, &nal_pts, true);
			if (ret != 0) {
				printk("[%s] video_source_next error %d\n", tag, ret);
				break;
			}
			nal_used = 0;
		}
		if (nal_used < nal_len) {
			size_t consumed = 0;

			ret = vdec_stream_feed(vdec_dev, stream, nal_ptr + nal_used,
					       nal_len - nal_used, nal_pts, &consumed);
			if (ret == 0 || ret == -EAGAIN) {
				nal_used += consumed;
			} else {
				/* Skip malformed packet */
				nal_used = nal_len;
			}
		}
	}

	struct mtop_report rep;

	mtop_sampler_stop(&rep);
	mtop_print_report(tag, desc, limit_label, &rep, frames, "frames");
	ret = 0;

out:
	if (with_disp) {
		display_sunxi_hide_yuv(disp_dev);
	} else if (device_is_ready(disp_dev)) {
		display_blanking_off(disp_dev);
	}
	if (has_held) {
		vdec_frame_release(vdec_dev, &held_frame);
	}
	if (stream) {
		vdec_stream_close(vdec_dev, stream);
	}
	video_source_close(&vs);
	return ret;
}

int bench_run_ve(bool with_disp, bool with_g2d)
{
	uint32_t orig_cap = 0;
	int ret = 0;

	mtop_get_cpu_limit(&orig_cap);

	if (g_bench_cfg.limit_mode == BENCH_LIMIT_DEFAULT) {
		return run_ve_once(with_disp, with_g2d, "default");
	}
	if (g_bench_cfg.limit_mode == BENCH_LIMIT_UNCAPPED) {
		mtop_set_cpu_limit(0);
		ret = run_ve_once(with_disp, with_g2d, "uncapped");
		mtop_set_cpu_limit(orig_cap);
		return ret;
	}
	/* BENCH_LIMIT_BOTH */
	ret = run_ve_once(with_disp, with_g2d, "default");
	if (ret == 0) {
		mtop_set_cpu_limit(0);
		ret = run_ve_once(with_disp, with_g2d, "uncapped");
		mtop_set_cpu_limit(orig_cap);
	}
	return ret;
}
