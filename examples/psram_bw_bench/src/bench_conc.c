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
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/printk.h>

static const struct device *const vdec_dev = DEVICE_DT_GET(DT_NODELABEL(ve));
static const struct device *const g2d_dev = DEVICE_DT_GET(DT_NODELABEL(g2d));
static const struct device *const disp_dev = DEVICE_DT_GET(DT_CHOSEN(zephyr_display));

K_THREAD_STACK_DEFINE(conc_g2d_stack, 4096);
K_THREAD_STACK_DEFINE(conc_cpu_stack, 4096);
static struct k_thread conc_g2d_thread;
static struct k_thread conc_cpu_thread;

static atomic_t conc_stop_flag;
static atomic_t conc_g2d_ops;
static atomic_t conc_cpu_ops;
static volatile uint32_t conc_cpu_sink;

/* ---- Background G2D worker (640x480 RGB565 copy, 1.2 MiB total) ---- */

struct g2d_worker_ctx {
	struct g2d_surface s1;
	struct g2d_surface s2;
};

static void g2d_worker_entry(void *p1, void *p2, void *p3)
{
	struct g2d_worker_ctx *ctx = p1;

	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	struct g2d_rect r = { 0, 0, ctx->s1.width, ctx->s1.height };

	while (!atomic_get(&conc_stop_flag)) {
		if (g2d_blit(g2d_dev, &ctx->s1, &r, &ctx->s2, &r, G2D_ROTATE_0,
			     G2D_FLAG_NO_CACHE_OPS) != 0) {
			k_msleep(2);
			continue;
		}
		if (mtop_sampler_in_window()) {
			atomic_inc(&conc_g2d_ops);
		}
	}
}

static int start_g2d_worker(struct g2d_worker_ctx *ctx, uint16_t w, uint16_t h, k_tid_t *tid)
{
	size_t sz = (size_t)w * h * 2U;

	memset(ctx, 0, sizeof(*ctx));
	ctx->s1.format = G2D_PIXFMT_RGB565;
	ctx->s1.width = w;
	ctx->s1.height = h;
	ctx->s1.pitch[0] = (uint32_t)w * 2U;
	ctx->s1.plane[0] = aligned_alloc(64, ROUND_UP(sz, 64));

	ctx->s2 = ctx->s1;
	ctx->s2.plane[0] = aligned_alloc(64, ROUND_UP(sz, 64));

	if (!ctx->s1.plane[0] || !ctx->s2.plane[0]) {
		free(ctx->s1.plane[0]);
		free(ctx->s2.plane[0]);
		return -ENOMEM;
	}
	memset(ctx->s1.plane[0], 0x55, sz);
	memset(ctx->s2.plane[0], 0xAA, sz);
	sys_cache_data_flush_range(ctx->s1.plane[0], sz);
	sys_cache_data_flush_range(ctx->s2.plane[0], sz);

	atomic_set(&conc_g2d_ops, 0);
	*tid = k_thread_create(&conc_g2d_thread, conc_g2d_stack,
			       K_THREAD_STACK_SIZEOF(conc_g2d_stack), g2d_worker_entry,
			       ctx, NULL, NULL, K_PRIO_PREEMPT(6), 0, K_NO_WAIT);
	k_thread_name_set(*tid, "conc_g2d");
	return 0;
}

static void stop_g2d_worker(struct g2d_worker_ctx *ctx, k_tid_t tid)
{
	if (tid) {
		k_thread_join(tid, K_FOREVER);
	}
	free(ctx->s1.plane[0]);
	free(ctx->s2.plane[0]);
}

/* ---- Background CPU worker (mem copy OR icache_miss code execution) ---- */

struct cpu_worker_ctx {
	bool code_mode;
	uint8_t *a;
	uint8_t *b;
	size_t sz;
};

static void cpu_worker_entry(void *p1, void *p2, void *p3)
{
	struct cpu_worker_ctx *ctx = p1;

	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	uint32_t acc = 0xCAFEBABEU;

	while (!atomic_get(&conc_stop_flag)) {
		if (ctx->code_mode) {
			acc = bench_code_icache_miss_step(acc);
		} else {
			memcpy(ctx->b, ctx->a, ctx->sz);
		}
		if (mtop_sampler_in_window()) {
			atomic_inc(&conc_cpu_ops);
		}
	}
	conc_cpu_sink = acc;
}

static int start_cpu_worker(struct cpu_worker_ctx *ctx, bool code_mode, size_t sz, k_tid_t *tid)
{
	memset(ctx, 0, sizeof(*ctx));
	ctx->code_mode = code_mode;
	ctx->sz = sz;
	if (!code_mode) {
		ctx->a = aligned_alloc(64, sz);
		ctx->b = aligned_alloc(64, sz);
		if (!ctx->a || !ctx->b) {
			free(ctx->a);
			free(ctx->b);
			return -ENOMEM;
		}
		memset(ctx->a, 0xA5, sz);
		memset(ctx->b, 0x5A, sz);
	}

	atomic_set(&conc_cpu_ops, 0);
	/* Lower priority than VE/G2D/controller so CPU fills all remaining bus/CPU cycles */
	*tid = k_thread_create(&conc_cpu_thread, conc_cpu_stack,
			       K_THREAD_STACK_SIZEOF(conc_cpu_stack), cpu_worker_entry,
			       ctx, NULL, NULL, K_PRIO_PREEMPT(10), 0, K_NO_WAIT);
	k_thread_name_set(*tid, "conc_cpu");
	return 0;
}

static void stop_cpu_worker(struct cpu_worker_ctx *ctx, k_tid_t tid)
{
	if (tid) {
		k_thread_join(tid, K_FOREVER);
	}
	free(ctx->a);
	free(ctx->b);
}

/* ---- 1. DE + G2D + CPU (3 masters) ---- */

static int run_conc_g2d_cpu_de(const char *limit_label)
{
	struct g2d_worker_ctx gctx;
	struct cpu_worker_ctx cctx;
	k_tid_t gtid = NULL, ctid = NULL;
	struct mtop_report rep;
	int ret;

	display_sunxi_hide_yuv(disp_dev);
	display_blanking_off(disp_dev);

	atomic_set(&conc_stop_flag, 0);
	ret = start_g2d_worker(&gctx, 800, 480, &gtid);
	if (ret != 0) {
		return ret;
	}
	ret = start_cpu_worker(&cctx, false, 1024U * 1024U, &ctid);
	if (ret != 0) {
		atomic_set(&conc_stop_flag, 1);
		stop_g2d_worker(&gctx, gtid);
		return ret;
	}

	mtop_sampler_start(g_bench_cfg.warmup_ms, g_bench_cfg.window_ms, g_bench_cfg.num_windows,
			   g_bench_cfg.peak_mbps);
	while (!mtop_sampler_done()) {
		k_msleep(50);
	}
	atomic_set(&conc_stop_flag, 1);
	mtop_sampler_stop(&rep);

	stop_cpu_worker(&cctx, ctid);
	stop_g2d_worker(&gctx, gtid);

	uint32_t g_ops = (uint32_t)atomic_get(&conc_g2d_ops);
	uint32_t c_ops = (uint32_t)atomic_get(&conc_cpu_ops);

	printk("\n[conc_g2d_cpu_de] G2D=%u ops, CPU=%u passes (1 MiB memcpy)\n", g_ops, c_ops);
	mtop_print_report("conc_g2d_cpu_de", "3-Master: DE + G2D(800x480) + CPU(memcpy)",
			  limit_label, &rep, g_ops, "g2d_ops");
	return 0;
}

/* ---- 2. VE + G2D + DE (+ optional CPU mem or CPU code) ---- */

static int run_conc_ve_multi(bool with_cpu, bool cpu_code_mode, const char *limit_label)
{
	struct video_source vs;
	struct vdec_stream *stream = NULL;
	struct vdec_frame cur_frame = {0}, held_frame = {0};
	bool has_held = false;
	struct g2d_worker_ctx gctx;
	struct cpu_worker_ctx cctx;
	k_tid_t gtid = NULL, ctid = NULL;
	int ret;

	if (!g_bench_cfg.sd_mounted) {
		ret = bench_mount_sd();
		if (ret != 0) {
			return ret;
		}
	}

	ret = video_source_open(&vs, g_bench_cfg.video_path, g_bench_cfg.preload_video);
	if (ret != 0) {
		return ret;
	}

	display_sunxi_hide_yuv(disp_dev);
	display_blanking_off(disp_dev);

	const struct vdec_stream_config scfg = {
		.codec = VDEC_CODEC_H264,
		.format = VDEC_FORMAT_NV12,
		.no_cache_ops = true,
		.holding_frames = 2,
	};

	ret = vdec_stream_open(vdec_dev, &scfg, &stream);
	if (ret != 0) {
		printk("[conc] vdec_stream_open failed: %d\n", ret);
		video_source_close(&vs);
		return ret;
	}

	atomic_set(&conc_stop_flag, 0);
	/* 640x480 RGB565 (1.2 MiB) fits comfortably alongside 720p VE DPB in 16 MiB */
	ret = start_g2d_worker(&gctx, 640, 480, &gtid);
	if (ret != 0) {
		printk("[conc] OOM for G2D worker\n");
		goto out;
	}
	if (with_cpu) {
		ret = start_cpu_worker(&cctx, cpu_code_mode, 512U * 1024U, &ctid);
		if (ret != 0) {
			printk("[conc] OOM for CPU worker\n");
			atomic_set(&conc_stop_flag, 1);
			stop_g2d_worker(&gctx, gtid);
			goto out;
		}
	}

	const char *tag = !with_cpu ? "conc_ve_g2d_de" :
			  (cpu_code_mode ? "conc_all_code" : "conc_all_mem");
	const char *desc = !with_cpu ? "3-Master: VE + G2D(640x480) + DE(YUV)" :
			   (cpu_code_mode ? "4-Master: VE + G2D + DE + CPU(I-Cache miss code)"
					  : "4-Master: VE + G2D + DE + CPU(512 KiB memcpy)");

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
				.nonblock = true,
			};
			display_sunxi_show_yuv(disp_dev, &img);
			if (has_held) {
				vdec_frame_release(vdec_dev, &held_frame);
			}
			held_frame = cur_frame;
			has_held = true;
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

		if (nal_used >= nal_len) {
			ret = video_source_next(&vs, &nal_ptr, &nal_len, &nal_pts, true);
			if (ret != 0) {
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
				nal_used = nal_len;
			}
		}
	}

	atomic_set(&conc_stop_flag, 1);

	struct mtop_report rep;

	mtop_sampler_stop(&rep);
	if (with_cpu) {
		stop_cpu_worker(&cctx, ctid);
	}
	stop_g2d_worker(&gctx, gtid);

	uint32_t g_ops = (uint32_t)atomic_get(&conc_g2d_ops);
	uint32_t c_ops = (uint32_t)atomic_get(&conc_cpu_ops);

	if (with_cpu) {
		printk("\n[%s] VE=%u frames, G2D=%u ops, CPU=%u %s\n", tag, frames, g_ops, c_ops,
		       cpu_code_mode ? "sweeps" : "passes");
	} else {
		printk("\n[%s] VE=%u frames, G2D=%u ops\n", tag, frames, g_ops);
	}
	mtop_print_report(tag, desc, limit_label, &rep, frames, "frames");
	ret = 0;

out:
	display_sunxi_hide_yuv(disp_dev);
	if (has_held) {
		vdec_frame_release(vdec_dev, &held_frame);
	}
	if (stream) {
		vdec_stream_close(vdec_dev, stream);
	}
	video_source_close(&vs);
	return ret;
}

static int run_conc_suite(const char *limit_label)
{
	run_conc_g2d_cpu_de(limit_label);
	run_conc_ve_multi(false, false, limit_label);
	run_conc_ve_multi(true, false, limit_label);
	run_conc_ve_multi(true, true, limit_label);
	return 0;
}

int bench_run_conc(void)
{
	uint32_t orig_cap = 0;
	int orig_prio = k_thread_priority_get(k_current_get());

	/* Ensure controller/VE thread (prio 5) always preempts background G2D (6) & CPU (10) */
	k_thread_priority_set(k_current_get(), K_PRIO_PREEMPT(5));
	mtop_get_cpu_limit(&orig_cap);

	if (g_bench_cfg.limit_mode == BENCH_LIMIT_DEFAULT) {
		run_conc_suite("default");
	} else if (g_bench_cfg.limit_mode == BENCH_LIMIT_UNCAPPED) {
		mtop_set_cpu_limit(0);
		run_conc_suite("uncapped");
		mtop_set_cpu_limit(orig_cap);
	} else {
		/* BENCH_LIMIT_BOTH */
		run_conc_suite("default");
		mtop_set_cpu_limit(0);
		run_conc_suite("uncapped");
		mtop_set_cpu_limit(orig_cap);
	}
	k_thread_priority_set(k_current_get(), orig_prio);
	return 0;
}
