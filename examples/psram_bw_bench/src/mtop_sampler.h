/*
 * Copyright (c) 2026 Yuzuki Tsuru
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef MTOP_SAMPLER_H_
#define MTOP_SAMPLER_H_

#include <stdbool.h>
#include <stdint.h>
#include <zephyr/drivers/misc/mbus_sunxi/mbus_sunxi.h>

struct mtop_master_stat {
	uint64_t total_bytes;
	uint64_t total_ms;
	uint32_t min_kbps;
	uint32_t max_kbps;
	uint32_t avg_kbps;
	uint32_t samples;
};

struct mtop_report {
	struct mtop_master_stat stat[SUNXI_MBUS_PMU_COUNT];
	uint64_t elapsed_ms;
	uint32_t cpu_limit_mbps;
	uint32_t peak_mbps;
};

/**
 * Check MBUS device readiness and return default CPU bandwidth limit.
 */
int mtop_init(uint32_t *default_cpu_limit_mbps);

/**
 * Set/get CPU (RISC-V master 39) MBUS bandwidth limit in MB/s (0 = unlimited).
 */
int mtop_set_cpu_limit(uint32_t mbps);
int mtop_get_cpu_limit(uint32_t *mbps);

/**
 * Start background mtop sampling thread.
 * Waits warmup_ms, then takes num_windows consecutive samples of window_ms each.
 * Call mtop_is_done() in the workload loop to know when sampling has finished.
 */
int mtop_sampler_start(uint32_t warmup_ms, uint32_t window_ms, uint32_t num_windows,
		       uint32_t peak_mbps);

/** Returns true while inside the active sampling windows (after warmup). */
bool mtop_sampler_in_window(void);

/** Returns true once all sampling windows have completed. */
bool mtop_sampler_done(void);

/** Signal early stop (e.g. workload error) and wait for sampler thread to finish. */
void mtop_sampler_stop(struct mtop_report *out);

/** Print formatted table and CSV line for a completed mtop_report. */
void mtop_print_report(const char *tag, const char *desc, const char *limit_label,
		       const struct mtop_report *r, uint32_t ops_or_frames, const char *ops_unit);

#endif /* MTOP_SAMPLER_H_ */
