/*
 * Copyright (c) 2026 Yuzuki Tsuru
 * SPDX-License-Identifier: Apache-2.0
 */

#include "bench.h"
#include "mtop_sampler.h"

#include <ctype.h>
#include <ff.h>
#include <string.h>
#include <zephyr/fs/fs.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/printk.h>

#define SD_MOUNT_POINT "/SD:"

static FATFS fat_fs;
static struct fs_mount_t sd_mnt = {
	.type = FS_FATFS,
	.fs_data = &fat_fs,
	.mnt_point = SD_MOUNT_POINT,
};

struct bench_config g_bench_cfg = {
	.video_path = SD_MOUNT_POINT "/test.mp4",
	.peak_mbps = 1008U,
	.warmup_ms = 1000U,
	.window_ms = 1000U,
	.num_windows = 5U,
	.limit_mode = BENCH_LIMIT_BOTH,
	.preload_video = false,
	.sd_mounted = false,
};

static bool is_video_name(const char *name)
{
	size_t n = strlen(name);
	static const char *const exts[] = { ".mp4", ".mov", ".m4v", ".h264", ".264" };

	for (size_t i = 0; i < ARRAY_SIZE(exts); i++) {
		size_t e = strlen(exts[i]);

		if (n >= e) {
			bool match = true;

			for (size_t j = 0; j < e; j++) {
				if (tolower((unsigned char)name[n - e + j]) != exts[i][j]) {
					match = false;
					break;
				}
			}
			if (match) {
				return true;
			}
		}
	}
	return false;
}

int bench_mount_sd(void)
{
	if (g_bench_cfg.sd_mounted) {
		return 0;
	}
	int ret = fs_mount(&sd_mnt);

	if (ret == 0) {
		g_bench_cfg.sd_mounted = true;
		printk("[sd] mounted %s\n", SD_MOUNT_POINT);
	} else {
		printk("[sd] fs_mount(%s) failed: %d\n", SD_MOUNT_POINT, ret);
	}
	return ret;
}

void bench_list_sd(void)
{
	struct fs_dir_t dir;
	struct fs_dirent ent;
	bool picked = false;

	fs_dir_t_init(&dir);
	int ret = fs_opendir(&dir, SD_MOUNT_POINT);

	if (ret != 0) {
		printk("[sd] fs_opendir(%s) failed: %d\n", SD_MOUNT_POINT, ret);
		return;
	}
	printk("[sd] contents of %s:\n", SD_MOUNT_POINT);
	while (fs_readdir(&dir, &ent) == 0 && ent.name[0] != '\0') {
		printk("  %s %-32s %u B\n", ent.type == FS_DIR_ENTRY_DIR ? "[D]" : "[F]",
		       ent.name, (uint32_t)ent.size);
		if (!picked && ent.type == FS_DIR_ENTRY_FILE && is_video_name(ent.name)) {
			snprintk(g_bench_cfg.video_path, sizeof(g_bench_cfg.video_path), "%s/%s",
				 SD_MOUNT_POINT, ent.name);
			picked = true;
		}
	}
	fs_closedir(&dir);
	if (picked) {
		printk("[sd] auto-selected video: %s\n", g_bench_cfg.video_path);
	}
}

int bench_run_all(void)
{
	printk("\n================ PSRAM BANDWIDTH BENCHMARK SUITE ================\n");
	printk("CSV_HEADER,tag,limit,ve,g2d,de,rv_sys,cpu,dma,mahb,total,util_pct\n");

	bench_run_disp();
	bench_run_g2d();
	bench_run_cpu();
	bench_run_code();
	bench_run_ve(false, false);
	bench_run_ve(true, false);
	bench_run_ve(true, true);
	bench_run_conc();

	printk("\n================ BENCHMARK SUITE COMPLETE ================\n");
	return 0;
}

int main(void)
{
	uint32_t def_cap = 0;

	printk("\n=== F101 PSRAM Bandwidth Utilization Benchmark ===\n");
	if (mtop_init(&def_cap) == 0) {
		printk("[mtop] MBUS PMU ready (default CPU cap=%u MB/s, peak ref=%u MB/s)\n",
		       def_cap, g_bench_cfg.peak_mbps);
	}
	if (bench_mount_sd() == 0) {
		bench_list_sd();
	}
	printk("Type 'bench run all' or 'bench --help' (also 'mbus stats 1000').\n");
	return 0;
}
