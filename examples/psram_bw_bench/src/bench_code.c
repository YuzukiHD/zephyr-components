/*
 * Copyright (c) 2026 Yuzuki Tsuru
 * SPDX-License-Identifier: Apache-2.0
 */

#include "bench.h"
#include "mtop_sampler.h"

#include <stdlib.h>
#include <string.h>
#include <zephyr/device.h>
#include <zephyr/drivers/display.h>
#include <zephyr/drivers/display/display_sunxi.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/printk.h>

static const struct device *const disp_dev = DEVICE_DT_GET(DT_CHOSEN(zephyr_display));

/*
 * Generate a ~128 KiB code footprint (> 32 KiB L1 I-Cache on C907)
 * using 256 distinct noinline functions of ~512 bytes each.
 * Calling them in sequence forces continuous instruction fetches from PSRAM.
 */
#define ICACHE_STEP(x) do { \
	x = (x * 1664525U) + 1013904223U; \
	x ^= (x >> 13); \
	x = (x * 2246822519U) + 3266489917U; \
	x ^= (x >> 15); \
} while (0)

#define ICACHE_BODY16(x) \
	ICACHE_STEP(x); ICACHE_STEP(x); ICACHE_STEP(x); ICACHE_STEP(x); \
	ICACHE_STEP(x); ICACHE_STEP(x); ICACHE_STEP(x); ICACHE_STEP(x); \
	ICACHE_STEP(x); ICACHE_STEP(x); ICACHE_STEP(x); ICACHE_STEP(x); \
	ICACHE_STEP(x); ICACHE_STEP(x); ICACHE_STEP(x); ICACHE_STEP(x)

#define DEFINE_CODE_BLK(n) \
	static __attribute__((noinline, optimize("O2"))) uint32_t code_blk_##n(uint32_t x) \
	{ \
		x ^= (uint32_t)(uintptr_t)&code_blk_##n; \
		ICACHE_BODY16(x); \
		ICACHE_BODY16(x); \
		return x; \
	}

#define DEFINE_CODE_BLK8(b) \
	DEFINE_CODE_BLK(b##0) DEFINE_CODE_BLK(b##1) DEFINE_CODE_BLK(b##2) DEFINE_CODE_BLK(b##3) \
	DEFINE_CODE_BLK(b##4) DEFINE_CODE_BLK(b##5) DEFINE_CODE_BLK(b##6) DEFINE_CODE_BLK(b##7)

#define DEFINE_CODE_BLK64(p) \
	DEFINE_CODE_BLK8(p##0) DEFINE_CODE_BLK8(p##1) DEFINE_CODE_BLK8(p##2) DEFINE_CODE_BLK8(p##3) \
	DEFINE_CODE_BLK8(p##4) DEFINE_CODE_BLK8(p##5) DEFINE_CODE_BLK8(p##6) DEFINE_CODE_BLK8(p##7)

DEFINE_CODE_BLK64(a)
DEFINE_CODE_BLK64(b)
DEFINE_CODE_BLK64(c)
DEFINE_CODE_BLK64(d)

typedef uint32_t (*code_blk_fn)(uint32_t);

#define REF_CODE_BLK8(b) \
	code_blk_##b##0, code_blk_##b##1, code_blk_##b##2, code_blk_##b##3, \
	code_blk_##b##4, code_blk_##b##5, code_blk_##b##6, code_blk_##b##7

#define REF_CODE_BLK64(p) \
	REF_CODE_BLK8(p##0), REF_CODE_BLK8(p##1), REF_CODE_BLK8(p##2), REF_CODE_BLK8(p##3), \
	REF_CODE_BLK8(p##4), REF_CODE_BLK8(p##5), REF_CODE_BLK8(p##6), REF_CODE_BLK8(p##7)

static const code_blk_fn code_blks[256] = {
	REF_CODE_BLK64(a),
	REF_CODE_BLK64(b),
	REF_CODE_BLK64(c),
	REF_CODE_BLK64(d),
};

static volatile uint32_t code_sink;

/* One sweep across all 256 blocks (~128 KiB code footprint) -> forces I-Cache misses */
uint32_t bench_code_icache_miss_step(uint32_t seed)
{
	uint32_t x = seed;

	for (int i = 0; i < 256; i++) {
		x = code_blks[i](x);
	}
	return x;
}

/* Equivalent ALU work inside a single small function (~512 B) -> 100% I-Cache hit */
static __attribute__((noinline)) uint32_t code_icache_hit_step(uint32_t seed)
{
	uint32_t x = seed;

	for (int i = 0; i < 256; i++) {
		x = code_blks[0](x);
	}
	return x;
}

static void run_code_suite(const char *limit_label)
{
	struct mtop_report rep;
	uint32_t acc = 0x12345678U;
	uint32_t sweeps = 0;

	if (device_is_ready(disp_dev)) {
		display_sunxi_hide_yuv(disp_dev);
		display_blanking_on(disp_dev);
	}

	/* 1. I-Cache hit baseline (same ALU work, single hot function) */
	mtop_sampler_start(g_bench_cfg.warmup_ms, g_bench_cfg.window_ms, g_bench_cfg.num_windows,
			   g_bench_cfg.peak_mbps);
	sweeps = 0;
	while (!mtop_sampler_done()) {
		acc = code_icache_hit_step(acc);
		if (mtop_sampler_in_window()) {
			sweeps++;
		}
	}
	mtop_sampler_stop(&rep);
	mtop_print_report("code_icache_hit", "CPU code exec: L1 I-Cache hit (256x hot fn)",
			  limit_label, &rep, sweeps, "sweeps");

	/* 2. I-Cache miss (256 distinct functions, >128 KiB code streaming from PSRAM) */
	mtop_sampler_start(g_bench_cfg.warmup_ms, g_bench_cfg.window_ms, g_bench_cfg.num_windows,
			   g_bench_cfg.peak_mbps);
	sweeps = 0;
	while (!mtop_sampler_done()) {
		acc = bench_code_icache_miss_step(acc);
		if (mtop_sampler_in_window()) {
			sweeps++;
		}
	}
	mtop_sampler_stop(&rep);
	mtop_print_report("code_icache_miss", "CPU code exec: PSRAM I-fetch (>128 KiB footprint)",
			  limit_label, &rep, sweeps, "sweeps");

	/* 3. Mixed code + data (software CRC-like scan over 1 MiB PSRAM buffer) */
	const size_t mix_sz = 1024U * 1024U;
	uint32_t *buf = aligned_alloc(64, mix_sz);

	if (buf) {
		memset(buf, 0x3C, mix_sz);
		size_t words = mix_sz / sizeof(uint32_t);
		uint32_t passes = 0;

		mtop_sampler_start(g_bench_cfg.warmup_ms, g_bench_cfg.window_ms,
				   g_bench_cfg.num_windows, g_bench_cfg.peak_mbps);
		while (!mtop_sampler_done()) {
			uint32_t h = acc;

			for (size_t i = 0; i < words; i++) {
				h = (h ^ buf[i]) * 16777619U;
				buf[i] = h;
			}
			acc = h;
			if (mtop_sampler_in_window()) {
				passes++;
			}
		}
		mtop_sampler_stop(&rep);
		mtop_print_report("code_mem_mix", "CPU mixed compute + R/W (1 MiB FNV-1a in-place)",
				  limit_label, &rep, passes, "passes");
		free(buf);
	}

	code_sink = acc;

	if (device_is_ready(disp_dev)) {
		display_blanking_off(disp_dev);
	}
}

int bench_run_code(void)
{
	uint32_t orig_cap = 0;

	mtop_get_cpu_limit(&orig_cap);

	if (g_bench_cfg.limit_mode == BENCH_LIMIT_DEFAULT) {
		run_code_suite("default");
		return 0;
	}
	if (g_bench_cfg.limit_mode == BENCH_LIMIT_UNCAPPED) {
		mtop_set_cpu_limit(0);
		run_code_suite("uncapped");
		mtop_set_cpu_limit(orig_cap);
		return 0;
	}
	/* BENCH_LIMIT_BOTH */
	run_code_suite("default");
	mtop_set_cpu_limit(0);
	run_code_suite("uncapped");
	mtop_set_cpu_limit(orig_cap);
	return 0;
}
