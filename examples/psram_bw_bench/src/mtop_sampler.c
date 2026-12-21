/*
 * Copyright (c) 2026 Yuzuki Tsuru
 * SPDX-License-Identifier: Apache-2.0
 */

#include "mtop_sampler.h"

#include <string.h>
#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/dt-bindings/misc/sun252i-f101-mbus.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/printk.h>

#define MBUS_DEV DEVICE_DT_GET(DT_COMPAT_GET_ANY_STATUS_OKAY(allwinner_sunxi_mbus))

K_THREAD_STACK_DEFINE(sampler_stack, 2048);
static struct k_thread sampler_thread;
static k_tid_t sampler_tid;

static atomic_t sampler_in_window_flag;
static atomic_t sampler_done_flag;
static atomic_t sampler_abort_flag;
static struct mtop_report sampler_result;
static uint32_t cfg_warmup_ms;
static uint32_t cfg_window_ms;
static uint32_t cfg_num_windows;
static uint32_t cfg_peak_mbps;

int mtop_init(uint32_t *default_cpu_limit_mbps)
{
	if (!device_is_ready(MBUS_DEV)) {
		printk("[mtop] MBUS device not ready\n");
		return -ENODEV;
	}
	if (default_cpu_limit_mbps) {
		sunxi_mbus_get_limit(MBUS_DEV, SUN252I_F101_MBUS_MASTER_RISCV,
				     default_cpu_limit_mbps);
	}
	return 0;
}

int mtop_set_cpu_limit(uint32_t mbps)
{
	return sunxi_mbus_set_limit(MBUS_DEV, SUN252I_F101_MBUS_MASTER_RISCV, mbps);
}

int mtop_get_cpu_limit(uint32_t *mbps)
{
	return sunxi_mbus_get_limit(MBUS_DEV, SUN252I_F101_MBUS_MASTER_RISCV, mbps);
}

static void sampler_entry(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	uint32_t before[SUNXI_MBUS_PMU_COUNT];
	uint32_t after[SUNXI_MBUS_PMU_COUNT];

	memset(&sampler_result, 0, sizeof(sampler_result));
	sampler_result.peak_mbps = cfg_peak_mbps;
	mtop_get_cpu_limit(&sampler_result.cpu_limit_mbps);

	for (int i = 0; i < SUNXI_MBUS_PMU_COUNT; i++) {
		sampler_result.stat[i].min_kbps = UINT32_MAX;
	}

	/* Warmup phase */
	uint32_t waited = 0;

	while (waited < cfg_warmup_ms && !atomic_get(&sampler_abort_flag)) {
		uint32_t step = MIN(50U, cfg_warmup_ms - waited);

		k_msleep(step);
		waited += step;
	}

	int64_t total_t0 = k_uptime_get();

	atomic_set(&sampler_in_window_flag, 1);

	for (uint32_t w = 0; w < cfg_num_windows && !atomic_get(&sampler_abort_flag); w++) {
		int64_t t0 = k_uptime_get();

		for (enum sunxi_mbus_pmu i = 0; i < SUNXI_MBUS_PMU_COUNT; i++) {
			sunxi_mbus_get_traffic(MBUS_DEV, i, &before[i]);
		}

		uint32_t win_waited = 0;

		while (win_waited < cfg_window_ms && !atomic_get(&sampler_abort_flag)) {
			uint32_t step = MIN(50U, cfg_window_ms - win_waited);

			k_msleep(step);
			win_waited += step;
		}

		int64_t t1 = k_uptime_get();

		for (enum sunxi_mbus_pmu i = 0; i < SUNXI_MBUS_PMU_COUNT; i++) {
			sunxi_mbus_get_traffic(MBUS_DEV, i, &after[i]);
		}

		int64_t dt = t1 - t0;

		if (dt <= 0) {
			dt = 1;
		}

		uint32_t hw_total = after[SUNXI_MBUS_PMU_TOTAL] - before[SUNXI_MBUS_PMU_TOTAL];
		uint64_t sum_bytes = 0;

		for (enum sunxi_mbus_pmu i = 0; i < SUNXI_MBUS_PMU_COUNT; i++) {
			uint32_t delta = after[i] - before[i];

			if (i < SUNXI_MBUS_PMU_TOTAL) {
				sum_bytes += delta;
			} else if (hw_total < sum_bytes) {
				/* F101 hardware PMU_TOTAL reads 0: aggregate active masters */
				delta = (uint32_t)MIN(sum_bytes, (uint64_t)UINT32_MAX);
			}

			/* bytes / ms == kB/s (decimal, 1000 B/s) */
			uint32_t kbps = (uint32_t)((uint64_t)delta / (uint64_t)dt);
			struct mtop_master_stat *st = &sampler_result.stat[i];

			st->total_bytes += delta;
			st->total_ms += (uint64_t)dt;
			if (kbps < st->min_kbps) {
				st->min_kbps = kbps;
			}
			if (kbps > st->max_kbps) {
				st->max_kbps = kbps;
			}
			st->samples++;
		}
	}

	atomic_set(&sampler_in_window_flag, 0);
	sampler_result.elapsed_ms = (uint64_t)(k_uptime_get() - total_t0);
	for (int i = 0; i < SUNXI_MBUS_PMU_COUNT; i++) {
		struct mtop_master_stat *st = &sampler_result.stat[i];

		if (st->samples == 0) {
			st->min_kbps = 0;
			st->avg_kbps = 0;
		} else {
			st->avg_kbps = st->total_ms > 0 ? (uint32_t)(st->total_bytes / st->total_ms)
							: 0;
		}
	}

	atomic_set(&sampler_done_flag, 1);
}

int mtop_sampler_start(uint32_t warmup_ms, uint32_t window_ms, uint32_t num_windows,
		       uint32_t peak_mbps)
{
	cfg_warmup_ms = warmup_ms;
	cfg_window_ms = window_ms ? window_ms : 1000;
	cfg_num_windows = num_windows ? num_windows : 5;
	cfg_peak_mbps = peak_mbps ? peak_mbps : 1008;

	atomic_set(&sampler_in_window_flag, 0);
	atomic_set(&sampler_done_flag, 0);
	atomic_set(&sampler_abort_flag, 0);

	/* Run at high preemptible priority so sampling wakes up accurately even under CPU load */
	sampler_tid = k_thread_create(&sampler_thread, sampler_stack,
				      K_THREAD_STACK_SIZEOF(sampler_stack), sampler_entry,
				      NULL, NULL, NULL, K_PRIO_PREEMPT(1), 0, K_NO_WAIT);
	k_thread_name_set(sampler_tid, "mtop_sampler");
	return 0;
}

bool mtop_sampler_in_window(void)
{
	return atomic_get(&sampler_in_window_flag) != 0;
}

bool mtop_sampler_done(void)
{
	return atomic_get(&sampler_done_flag) != 0;
}

void mtop_sampler_stop(struct mtop_report *out)
{
	atomic_set(&sampler_abort_flag, 1);
	if (sampler_tid) {
		k_thread_join(sampler_tid, K_FOREVER);
		sampler_tid = NULL;
	}
	if (out) {
		*out = sampler_result;
	}
}

static void fmt_mbps(uint32_t kbps, uint32_t *whole, uint32_t *frac)
{
	*whole = kbps / 1000U;
	*frac = (kbps % 1000U) / 10U;
}

static void fmt_pct(uint32_t kbps, uint32_t peak_mbps, uint32_t *whole, uint32_t *frac)
{
	if (peak_mbps == 0) {
		*whole = 0;
		*frac = 0;
		return;
	}
	/* pct * 100 = kbps * 100 / (peak_mbps * 1000) * 100 = kbps * 10 / peak_mbps */
	uint32_t centipct = (uint32_t)(((uint64_t)kbps * 10ULL) / (uint64_t)peak_mbps);

	*whole = centipct / 100U;
	*frac = centipct % 100U;
}

void mtop_print_report(const char *tag, const char *desc, const char *limit_label,
		       const struct mtop_report *r, uint32_t ops_or_frames, const char *ops_unit)
{
	printk("\n=== [%s] %s (MBUS: %s, CPU cap=%u MB/s) ===\n", tag, desc, limit_label,
	       r->cpu_limit_mbps);
	if (ops_unit && r->elapsed_ms > 0) {
		uint32_t rate_x100 = (uint32_t)(((uint64_t)ops_or_frames * 100000ULL) /
						r->elapsed_ms);
		printk("Elapsed: %u.%02u s | Throughput: %u %s (%u.%02u %s/s) | Peak Ref: %u MB/s\n",
		       (uint32_t)(r->elapsed_ms / 1000U), (uint32_t)((r->elapsed_ms % 1000U) / 10U),
		       ops_or_frames, ops_unit, rate_x100 / 100U, rate_x100 % 100U, ops_unit,
		       r->peak_mbps);
	} else {
		printk("Elapsed: %u.%02u s | Peak Ref: %u MB/s\n",
		       (uint32_t)(r->elapsed_ms / 1000U), (uint32_t)((r->elapsed_ms % 1000U) / 10U),
		       r->peak_mbps);
	}

	printk("%-10s %10s %10s %10s %10s\n", "Master", "Avg(MB/s)", "Min(MB/s)", "Max(MB/s)",
	       "Util(%)");
	printk("%-10s %10s %10s %10s %10s\n", "----------", "----------", "----------", "----------",
	       "----------");

	for (enum sunxi_mbus_pmu i = 0; i < SUNXI_MBUS_PMU_COUNT; i++) {
		const struct mtop_master_stat *st = &r->stat[i];

		if (st->total_bytes == 0 && i != SUNXI_MBUS_PMU_TOTAL) {
			continue;
		}
		uint32_t aw, af, nw, nf, xw, xf, pw, pf;

		fmt_mbps(st->avg_kbps, &aw, &af);
		fmt_mbps(st->min_kbps, &nw, &nf);
		fmt_mbps(st->max_kbps, &xw, &xf);
		fmt_pct(st->avg_kbps, r->peak_mbps, &pw, &pf);

		printk("%-10s %7u.%02u %7u.%02u %7u.%02u %6u.%02u%%\n",
		       sunxi_mbus_pmu_name(i), aw, af, nw, nf, xw, xf, pw, pf);
	}

	/* Compact CSV summary line:
	 * CSV,tag,limit,ve,g2d,de,rv_sys,cpu,dma,mahb,total,util_pct
	 */
	uint32_t ve_w, ve_f, g2d_w, g2d_f, de_w, de_f, rv_w, rv_f, cpu_w, cpu_f;
	uint32_t dma_w, dma_f, mahb_w, mahb_f, tot_w, tot_f, util_w, util_f;

	fmt_mbps(r->stat[SUNXI_MBUS_PMU_VE].avg_kbps, &ve_w, &ve_f);
	fmt_mbps(r->stat[SUNXI_MBUS_PMU_G2D].avg_kbps, &g2d_w, &g2d_f);
	fmt_mbps(r->stat[SUNXI_MBUS_PMU_DE].avg_kbps, &de_w, &de_f);
	fmt_mbps(r->stat[SUNXI_MBUS_PMU_RV_SYS].avg_kbps, &rv_w, &rv_f);
	fmt_mbps(r->stat[SUNXI_MBUS_PMU_CPU].avg_kbps, &cpu_w, &cpu_f);
	fmt_mbps(r->stat[SUNXI_MBUS_PMU_DMA].avg_kbps, &dma_w, &dma_f);
	fmt_mbps(r->stat[SUNXI_MBUS_PMU_MAHB].avg_kbps, &mahb_w, &mahb_f);
	fmt_mbps(r->stat[SUNXI_MBUS_PMU_TOTAL].avg_kbps, &tot_w, &tot_f);
	fmt_pct(r->stat[SUNXI_MBUS_PMU_TOTAL].avg_kbps, r->peak_mbps, &util_w, &util_f);

	printk("CSV,%s,%s,%u.%02u,%u.%02u,%u.%02u,%u.%02u,%u.%02u,%u.%02u,%u.%02u,%u.%02u,%u.%02u\n",
	       tag, limit_label, ve_w, ve_f, g2d_w, g2d_f, de_w, de_f, rv_w, rv_f,
	       cpu_w, cpu_f, dma_w, dma_f, mahb_w, mahb_f, tot_w, tot_f, util_w, util_f);
}
