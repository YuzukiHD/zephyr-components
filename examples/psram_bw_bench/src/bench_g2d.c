/*
 * Copyright (c) 2026 Yuzuki Tsuru
 * SPDX-License-Identifier: Apache-2.0
 */

#include "bench.h"
#include "mtop_sampler.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <zephyr/cache.h>
#include <zephyr/device.h>
#include <zephyr/drivers/display.h>
#include <zephyr/drivers/display/display_sunxi.h>
#include <zephyr/drivers/g2d.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/printk.h>

static const struct device *const g2d_dev = DEVICE_DT_GET(DT_NODELABEL(g2d));
static const struct device *const disp_dev = DEVICE_DT_GET(DT_CHOSEN(zephyr_display));

static int alloc_surface(struct g2d_surface *s, enum g2d_format fmt, uint16_t w, uint16_t h,
			 size_t align)
{
	memset(s, 0, sizeof(*s));
	s->format = fmt;
	s->width = w;
	s->height = h;
	if (align < 64) {
		align = 64;
	}

	if (fmt == G2D_PIXFMT_NV12 || fmt == G2D_PIXFMT_NV21) {
		uint32_t pitch = ROUND_UP(w, align);
		size_t y_sz = (size_t)pitch * h;
		size_t uv_sz = (size_t)pitch * (h / 2U);

		s->pitch[0] = pitch;
		s->pitch[1] = pitch;
		s->plane[0] = aligned_alloc(align, ROUND_UP(y_sz, align));
		s->plane[1] = aligned_alloc(align, ROUND_UP(uv_sz, align));
		if (!s->plane[0] || !s->plane[1]) {
			free(s->plane[0]);
			free(s->plane[1]);
			memset(s, 0, sizeof(*s));
			return -ENOMEM;
		}
		memset(s->plane[0], 0x80, y_sz);
		memset(s->plane[1], 0x80, uv_sz);
		sys_cache_data_flush_range(s->plane[0], y_sz);
		sys_cache_data_flush_range(s->plane[1], uv_sz);
		return 0;
	}

	unsigned int bpp = g2d_format_bytes_per_pixel(fmt);
	uint32_t pitch = ROUND_UP((uint32_t)w * bpp, align);
	size_t sz = (size_t)pitch * h;

	s->pitch[0] = pitch;
	s->plane[0] = aligned_alloc(align, ROUND_UP(sz, align));
	if (!s->plane[0]) {
		memset(s, 0, sizeof(*s));
		return -ENOMEM;
	}
	memset(s->plane[0], 0x55, sz);
	sys_cache_data_flush_range(s->plane[0], sz);
	return 0;
}

static void free_surface(struct g2d_surface *s)
{
	free(s->plane[0]);
	free(s->plane[1]);
	free(s->plane[2]);
	memset(s, 0, sizeof(*s));
}

int bench_run_g2d(void)
{
	struct g2d_capabilities caps = {0};
	struct mtop_report rep;
	int ret;

	if (!device_is_ready(g2d_dev)) {
		printk("[g2d] G2D device not ready\n");
		return -ENODEV;
	}

	g2d_get_capabilities(g2d_dev, &caps);
	size_t align = MAX(64U, (size_t)MAX(caps.rotate_addr_align, caps.rotate_pitch_align));

	/* Blank display so DE does not mix into pure G2D measurements */
	if (device_is_ready(disp_dev)) {
		display_sunxi_hide_yuv(disp_dev);
		display_blanking_on(disp_dev);
	}

	const uint16_t w = 1024, h = 600;
	struct g2d_surface s1 = {0}, s2 = {0}, s3 = {0};

	/* 1. g2d_fill: ARGB8888 1024x600 (write-only) */
	if (alloc_surface(&s1, G2D_PIXFMT_ARGB8888, w, h, align) == 0) {
		struct g2d_rect r = { 0, 0, w, h };
		struct g2d_op op = {
			.type = G2D_OP_FILL,
			.flags = G2D_FLAG_NO_CACHE_OPS,
			.color = 0xFF3366CC,
			.dst = s1,
			.dst_rect = r,
		};
		uint32_t ops = 0;

		mtop_sampler_start(g_bench_cfg.warmup_ms, g_bench_cfg.window_ms,
				   g_bench_cfg.num_windows, g_bench_cfg.peak_mbps);
		while (!mtop_sampler_done()) {
			ret = g2d_run(g2d_dev, &op, K_MSEC(500));
			if (ret != 0) {
				printk("[g2d_fill] error %d\n", ret);
				break;
			}
			if (mtop_sampler_in_window()) {
				ops++;
			}
		}
		mtop_sampler_stop(&rep);
		mtop_print_report("g2d_fill", "G2D fill ARGB8888 1024x600 (write-only)", "default",
				  &rep, ops, "ops");
		free_surface(&s1);
	}

	/* 2. g2d_copy: ARGB8888 1024x600 1:1 blit (read + write) */
	if (alloc_surface(&s1, G2D_PIXFMT_ARGB8888, w, h, align) == 0 &&
	    alloc_surface(&s2, G2D_PIXFMT_ARGB8888, w, h, align) == 0) {
		struct g2d_rect r = { 0, 0, w, h };
		uint32_t ops = 0;

		mtop_sampler_start(g_bench_cfg.warmup_ms, g_bench_cfg.window_ms,
				   g_bench_cfg.num_windows, g_bench_cfg.peak_mbps);
		while (!mtop_sampler_done()) {
			ret = g2d_blit(g2d_dev, &s1, &r, &s2, &r, G2D_ROTATE_0,
				       G2D_FLAG_NO_CACHE_OPS);
			if (ret != 0) {
				printk("[g2d_copy] error %d\n", ret);
				break;
			}
			if (mtop_sampler_in_window()) {
				ops++;
			}
		}
		mtop_sampler_stop(&rep);
		mtop_print_report("g2d_copy", "G2D blit copy ARGB8888 1024x600 (R+W)", "default",
				  &rep, ops, "ops");
	}
	free_surface(&s1);
	free_surface(&s2);

	/* 3. g2d_yuv2rgb: 1280x720 NV12 -> 1024x600 RGB565 scale + CSC */
	if (alloc_surface(&s1, G2D_PIXFMT_NV12, 1280, 720, align) == 0 &&
	    alloc_surface(&s2, G2D_PIXFMT_RGB565, w, h, align) == 0) {
		struct g2d_rect sr = { 0, 0, 1280, 720 };
		struct g2d_rect dr = { 0, 0, w, h };
		uint32_t ops = 0;

		mtop_sampler_start(g_bench_cfg.warmup_ms, g_bench_cfg.window_ms,
				   g_bench_cfg.num_windows, g_bench_cfg.peak_mbps);
		while (!mtop_sampler_done()) {
			ret = g2d_blit(g2d_dev, &s1, &sr, &s2, &dr, G2D_ROTATE_0,
				       G2D_FLAG_NO_CACHE_OPS | G2D_FLAG_YUV_BT709);
			if (ret != 0) {
				printk("[g2d_yuv2rgb] error %d\n", ret);
				break;
			}
			if (mtop_sampler_in_window()) {
				ops++;
			}
		}
		mtop_sampler_stop(&rep);
		mtop_print_report("g2d_yuv2rgb", "G2D NV12 1280x720 -> RGB565 1024x600 scale+CSC",
				  "default", &rep, ops, "ops");
	}
	free_surface(&s1);
	free_surface(&s2);

	/* 4. g2d_rot90: RGB565 1024x600 -> 600x1024 90-deg rotation */
	if (alloc_surface(&s1, G2D_PIXFMT_RGB565, w, h, align) == 0 &&
	    alloc_surface(&s2, G2D_PIXFMT_RGB565, h, w, align) == 0) {
		struct g2d_rect sr = { 0, 0, w, h };
		struct g2d_rect dr = { 0, 0, h, w };
		uint32_t ops = 0;

		mtop_sampler_start(g_bench_cfg.warmup_ms, g_bench_cfg.window_ms,
				   g_bench_cfg.num_windows, g_bench_cfg.peak_mbps);
		while (!mtop_sampler_done()) {
			ret = g2d_blit(g2d_dev, &s1, &sr, &s2, &dr, G2D_ROTATE_90,
				       G2D_FLAG_NO_CACHE_OPS);
			if (ret != 0) {
				printk("[g2d_rot90] error %d\n", ret);
				break;
			}
			if (mtop_sampler_in_window()) {
				ops++;
			}
		}
		mtop_sampler_stop(&rep);
		mtop_print_report("g2d_rot90", "G2D RGB565 1024x600 rotate 90 deg", "default",
				  &rep, ops, "ops");
	}
	free_surface(&s1);
	free_surface(&s2);

	/* 5. g2d_blend: 2x ARGB8888 800x480 SRC_OVER -> ARGB8888 (2R + 1W, fits 16 MiB comfortably) */
	const uint16_t bw = 800, bh = 480;

	if (alloc_surface(&s1, G2D_PIXFMT_ARGB8888, bw, bh, align) == 0 &&
	    alloc_surface(&s2, G2D_PIXFMT_ARGB8888, bw, bh, align) == 0 &&
	    alloc_surface(&s3, G2D_PIXFMT_ARGB8888, bw, bh, align) == 0) {
		struct g2d_rect r = { 0, 0, bw, bh };
		struct g2d_blend bl = {
			.mode = G2D_BLEND_SRC_OVER,
			.fg_alpha_mode = G2D_ALPHA_GLOBAL,
			.fg_alpha = 128,
			.bg_alpha_mode = G2D_ALPHA_GLOBAL,
			.bg_alpha = 255,
		};
		uint32_t ops = 0;

		mtop_sampler_start(g_bench_cfg.warmup_ms, g_bench_cfg.window_ms,
				   g_bench_cfg.num_windows, g_bench_cfg.peak_mbps);
		while (!mtop_sampler_done()) {
			ret = g2d_blend(g2d_dev, &s1, &r, &s2, &r, &s3, &r, &bl,
					G2D_FLAG_NO_CACHE_OPS);
			if (ret != 0) {
				printk("[g2d_blend] error %d\n", ret);
				break;
			}
			if (mtop_sampler_in_window()) {
				ops++;
			}
		}
		mtop_sampler_stop(&rep);
		mtop_print_report("g2d_blend", "G2D blend ARGB8888 800x480 SRC_OVER (2R+1W)",
				  "default", &rep, ops, "ops");
	}
	free_surface(&s1);
	free_surface(&s2);
	free_surface(&s3);

	if (device_is_ready(disp_dev)) {
		display_blanking_off(disp_dev);
	}
	return 0;
}
