/*
 * Copyright (c) 2026 Yuzuki Tsuru
 * SPDX-License-Identifier: Apache-2.0
 */

#include "bench.h"
#include "mtop_sampler.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <zephyr/device.h>
#include <zephyr/drivers/display.h>
#include <zephyr/drivers/display/display_sunxi.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/printk.h>

#define CPU_BUF_SIZE (2U * 1024U * 1024U) /* 2 MiB >> L1 D-cache */

static const struct device *const disp_dev = DEVICE_DT_GET(DT_CHOSEN(zephyr_display));

enum cpu_pattern {
	CPU_PAT_READ,
	CPU_PAT_WRITE,
	CPU_PAT_COPY,
	CPU_PAT_STRIDE64,
};

static volatile uint32_t cpu_sink;

static void run_cpu_pattern(enum cpu_pattern pat, uint32_t *a, uint32_t *b, size_t words,
			    const char *limit_label)
{
	const char *tag = NULL;
	const char *desc = NULL;

	switch (pat) {
	case CPU_PAT_READ:
		tag = "cpu_read";
		desc = "CPU sequential 32-bit read (2 MiB)";
		break;
	case CPU_PAT_WRITE:
		tag = "cpu_write";
		desc = "CPU sequential 32-bit write (2 MiB)";
		break;
	case CPU_PAT_COPY:
		tag = "cpu_copy";
		desc = "CPU sequential memcpy (2 MiB -> 2 MiB)";
		break;
	case CPU_PAT_STRIDE64:
		tag = "cpu_stride64";
		desc = "CPU 64-byte stride read+write (cache-line miss)";
		break;
	}

	mtop_sampler_start(g_bench_cfg.warmup_ms, g_bench_cfg.window_ms, g_bench_cfg.num_windows,
			   g_bench_cfg.peak_mbps);

	uint32_t passes = 0;
	uint32_t acc = 0;

	while (!mtop_sampler_done()) {
		switch (pat) {
		case CPU_PAT_READ: {
			const uint32_t *p = a;
			uint32_t s0 = 0, s1 = 0, s2 = 0, s3 = 0;

			for (size_t i = 0; i < words; i += 4) {
				s0 += p[i];
				s1 += p[i + 1];
				s2 += p[i + 2];
				s3 += p[i + 3];
			}
			acc ^= s0 ^ s1 ^ s2 ^ s3;
			break;
		}
		case CPU_PAT_WRITE: {
			uint32_t *p = a;
			uint32_t v = passes ^ 0x5a5a5a5aU;

			for (size_t i = 0; i < words; i += 4) {
				p[i] = v;
				p[i + 1] = v;
				p[i + 2] = v;
				p[i + 3] = v;
			}
			break;
		}
		case CPU_PAT_COPY:
			memcpy(b, a, words * sizeof(uint32_t));
			break;
		case CPU_PAT_STRIDE64: {
			/* 16 words = 64 bytes = 1 C907 cache line */
			uint32_t *p = a;
			uint32_t v = passes + 1U;

			for (size_t i = 0; i < words; i += 16) {
				acc += p[i];
				p[i] = v;
			}
			break;
		}
		}
		if (mtop_sampler_in_window()) {
			passes++;
		}
	}

	cpu_sink = acc;

	struct mtop_report rep;

	mtop_sampler_stop(&rep);
	mtop_print_report(tag, desc, limit_label, &rep, passes, "passes");
}

static int run_cpu_suite(const char *limit_label)
{
	uint32_t *a = aligned_alloc(64, CPU_BUF_SIZE);
	uint32_t *b = aligned_alloc(64, CPU_BUF_SIZE);

	if (!a || !b) {
		printk("[cpu] OOM allocating 2x2 MiB buffers\n");
		free(a);
		free(b);
		return -ENOMEM;
	}
	memset(a, 0xA5, CPU_BUF_SIZE);
	memset(b, 0x5A, CPU_BUF_SIZE);

	/* Blank display so DE scanout does not mix into pure CPU measurement */
	if (device_is_ready(disp_dev)) {
		display_sunxi_hide_yuv(disp_dev);
		display_blanking_on(disp_dev);
	}

	size_t words = CPU_BUF_SIZE / sizeof(uint32_t);

	run_cpu_pattern(CPU_PAT_READ, a, b, words, limit_label);
	run_cpu_pattern(CPU_PAT_WRITE, a, b, words, limit_label);
	run_cpu_pattern(CPU_PAT_COPY, a, b, words, limit_label);
	run_cpu_pattern(CPU_PAT_STRIDE64, a, b, words, limit_label);

	if (device_is_ready(disp_dev)) {
		display_blanking_off(disp_dev);
	}

	free(a);
	free(b);
	return 0;
}

int bench_run_cpu(void)
{
	uint32_t orig_cap = 0;
	int ret = 0;

	mtop_get_cpu_limit(&orig_cap);

	if (g_bench_cfg.limit_mode == BENCH_LIMIT_DEFAULT) {
		return run_cpu_suite("default");
	}
	if (g_bench_cfg.limit_mode == BENCH_LIMIT_UNCAPPED) {
		mtop_set_cpu_limit(0);
		ret = run_cpu_suite("uncapped");
		mtop_set_cpu_limit(orig_cap);
		return ret;
	}
	/* BENCH_LIMIT_BOTH */
	ret = run_cpu_suite("default");
	if (ret == 0) {
		mtop_set_cpu_limit(0);
		ret = run_cpu_suite("uncapped");
		mtop_set_cpu_limit(orig_cap);
	}
	return ret;
}
