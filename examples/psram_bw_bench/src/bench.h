/*
 * Copyright (c) 2026 Yuzuki Tsuru
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef PSRAM_BW_BENCH_H_
#define PSRAM_BW_BENCH_H_

#include <stdbool.h>
#include <stdint.h>
#include <zephyr/device.h>

enum bench_limit_mode {
	BENCH_LIMIT_DEFAULT = 0,
	BENCH_LIMIT_UNCAPPED,
	BENCH_LIMIT_BOTH,
};

struct bench_config {
	char video_path[128];
	uint32_t peak_mbps;       /* Theoretical PSRAM peak bandwidth in MB/s (default 1008) */
	uint32_t warmup_ms;       /* Warmup period before sampling (default 1000) */
	uint32_t window_ms;       /* Single sampling window in ms (default 1000) */
	uint32_t num_windows;     /* Number of sampling windows (default 5) */
	enum bench_limit_mode limit_mode;
	bool preload_video;       /* Preload compressed video into PSRAM */
	bool sd_mounted;
};

extern struct bench_config g_bench_cfg;

int bench_mount_sd(void);
void bench_list_sd(void);

int bench_run_ve(bool with_disp, bool with_g2d);
int bench_run_cpu(void);
int bench_run_disp(void);
int bench_run_g2d(void);
int bench_run_code(void);
int bench_run_conc(void);
int bench_run_all(void);

/* Shared helper for measuring PSRAM code execution under contention */
uint32_t bench_code_icache_miss_step(uint32_t seed);

#endif /* PSRAM_BW_BENCH_H_ */
