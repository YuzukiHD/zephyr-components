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
#include <zephyr/kernel.h>
#include <zephyr/sys/printk.h>

static const struct device *const disp_dev = DEVICE_DT_GET(DT_CHOSEN(zephyr_display));

int bench_run_disp(void)
{
	struct display_capabilities caps;
	struct mtop_report rep;

	if (!device_is_ready(disp_dev)) {
		printk("[disp] Display device not ready\n");
		return -ENODEV;
	}

	display_get_capabilities(disp_dev, &caps);
	display_sunxi_hide_yuv(disp_dev);
	display_blanking_off(disp_dev);

	/* 1. Static RGB565 framebuffer scanout (CPU idle) */
	mtop_sampler_start(g_bench_cfg.warmup_ms, g_bench_cfg.window_ms, g_bench_cfg.num_windows,
			   g_bench_cfg.peak_mbps);
	while (!mtop_sampler_done()) {
		k_msleep(50);
	}
	mtop_sampler_stop(&rep);
	mtop_print_report("disp_rgb_static", "DE static RGB565 scanout (CPU idle)", "default",
			  &rep, 0, NULL);

	/* 2. Static 1280x720 NV12 video plane scanout (DE hardware scale, CPU idle) */
	const uint16_t yw = 1280, yh = 720;
	size_t y_sz = (size_t)yw * yh;
	size_t uv_sz = (size_t)yw * (yh / 2U);
	uint8_t *y_buf = aligned_alloc(64, ROUND_UP(y_sz, 64));
	uint8_t *uv_buf = aligned_alloc(64, ROUND_UP(uv_sz, 64));

	if (y_buf && uv_buf) {
		for (uint16_t r = 0; r < yh; r++) {
			memset(y_buf + (size_t)r * yw, (uint8_t)(16 + (r * 219) / yh), yw);
		}
		memset(uv_buf, 128, uv_sz);
		sys_cache_data_flush_range(y_buf, y_sz);
		sys_cache_data_flush_range(uv_buf, uv_sz);

		struct display_sunxi_yuv yuv = {
			.y = y_buf,
			.uv = uv_buf,
			.nv21 = false,
			.width = yw,
			.height = yh,
			.stride_y = yw,
			.stride_uv = yw,
			.full_range = false,
			.bt709 = true,
			.nonblock = false,
		};
		if (display_sunxi_show_yuv(disp_dev, &yuv) == 0) {
			mtop_sampler_start(g_bench_cfg.warmup_ms, g_bench_cfg.window_ms,
					   g_bench_cfg.num_windows, g_bench_cfg.peak_mbps);
			while (!mtop_sampler_done()) {
				k_msleep(50);
			}
			mtop_sampler_stop(&rep);
			mtop_print_report("disp_yuv_static",
					  "DE static 1280x720 NV12 video-plane scanout (CPU idle)",
					  "default", &rep, 0, NULL);
			display_sunxi_hide_yuv(disp_dev);
		}
	} else {
		printk("[disp] OOM for 1280x720 NV12 static test, skipping disp_yuv_static\n");
	}
	free(y_buf);
	free(uv_buf);

	/* 3. Active UI full-screen refresh via display_write() paced by VSync */
	uint16_t w = caps.x_resolution;
	uint16_t h = caps.y_resolution;
	uint16_t band_h = 32;
	size_t band_sz = (size_t)w * band_h * 2U;
	uint16_t *band = aligned_alloc(64, ROUND_UP(band_sz, 64));

	if (band) {
		struct display_buffer_descriptor desc = {
			.buf_size = band_sz,
			.width = w,
			.height = band_h,
			.pitch = w,
		};
		uint32_t frames = 0;

		mtop_sampler_start(g_bench_cfg.warmup_ms, g_bench_cfg.window_ms,
				   g_bench_cfg.num_windows, g_bench_cfg.peak_mbps);
		while (!mtop_sampler_done()) {
			uint16_t color = (uint16_t)((frames * 0x1082U) & 0xFFFFU);

			for (size_t i = 0; i < (size_t)w * band_h; i++) {
				band[i] = color;
			}
			display_sunxi_wait_vsync(disp_dev, 50);
			for (uint16_t y = 0; y < h; y += band_h) {
				uint16_t rows = MIN(band_h, (uint16_t)(h - y));

				desc.height = rows;
				desc.buf_size = (size_t)w * rows * 2U;
				display_write(disp_dev, 0, y, &desc, band);
			}
			if (mtop_sampler_in_window()) {
				frames++;
			}
		}
		mtop_sampler_stop(&rep);
		mtop_print_report("disp_ui_refresh", "DE + CPU full-screen display_write @ VSync",
				  "default", &rep, frames, "frames");
		free(band);
	}

	return 0;
}
