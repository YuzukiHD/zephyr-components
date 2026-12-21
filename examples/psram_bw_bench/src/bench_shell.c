/*
 * Copyright (c) 2026 Yuzuki Tsuru
 * SPDX-License-Identifier: Apache-2.0
 */

#include "bench.h"
#include "mtop_sampler.h"

#include <stdlib.h>
#include <string.h>
#include <zephyr/shell/shell.h>

static const char *limit_mode_str(enum bench_limit_mode m)
{
	switch (m) {
	case BENCH_LIMIT_DEFAULT:
		return "default";
	case BENCH_LIMIT_UNCAPPED:
		return "uncapped";
	case BENCH_LIMIT_BOTH:
		return "both";
	default:
		return "?";
	}
}

static int cmd_status(const struct shell *sh, size_t argc, char **argv)
{
	ARG_UNUSED(argc);
	ARG_UNUSED(argv);
	uint32_t cap = 0;

	mtop_get_cpu_limit(&cap);
	shell_print(sh, "video_path   : %s", g_bench_cfg.video_path);
	shell_print(sh, "sd_mounted   : %s", g_bench_cfg.sd_mounted ? "yes" : "no");
	shell_print(sh, "preload      : %s", g_bench_cfg.preload_video ? "on" : "off");
	shell_print(sh, "limit_mode   : %s (current CPU cap=%u MB/s)",
		    limit_mode_str(g_bench_cfg.limit_mode), cap);
	shell_print(sh, "peak_ref     : %u MB/s", g_bench_cfg.peak_mbps);
	shell_print(sh, "timing       : warmup %u ms, %u x %u ms windows",
		    g_bench_cfg.warmup_ms, g_bench_cfg.num_windows, g_bench_cfg.window_ms);
	return 0;
}

static int cmd_ls(const struct shell *sh, size_t argc, char **argv)
{
	ARG_UNUSED(sh);
	ARG_UNUSED(argc);
	ARG_UNUSED(argv);
	if (!g_bench_cfg.sd_mounted) {
		bench_mount_sd();
	}
	bench_list_sd();
	return 0;
}

static int cmd_file(const struct shell *sh, size_t argc, char **argv)
{
	if (argc < 2) {
		shell_print(sh, "current video: %s", g_bench_cfg.video_path);
		return 0;
	}
	strncpy(g_bench_cfg.video_path, argv[1], sizeof(g_bench_cfg.video_path) - 1);
	g_bench_cfg.video_path[sizeof(g_bench_cfg.video_path) - 1] = '\0';
	shell_print(sh, "video file set to: %s", g_bench_cfg.video_path);
	return 0;
}

static int cmd_preload(const struct shell *sh, size_t argc, char **argv)
{
	if (argc < 2) {
		shell_print(sh, "preload: %s", g_bench_cfg.preload_video ? "on" : "off");
		return 0;
	}
	if (strcmp(argv[1], "on") == 0 || strcmp(argv[1], "1") == 0) {
		g_bench_cfg.preload_video = true;
	} else if (strcmp(argv[1], "off") == 0 || strcmp(argv[1], "0") == 0) {
		g_bench_cfg.preload_video = false;
	} else {
		shell_error(sh, "usage: bench preload <on|off>");
		return -EINVAL;
	}
	shell_print(sh, "preload: %s", g_bench_cfg.preload_video ? "on" : "off");
	return 0;
}

static int cmd_limit(const struct shell *sh, size_t argc, char **argv)
{
	if (argc < 2) {
		shell_print(sh, "limit_mode: %s", limit_mode_str(g_bench_cfg.limit_mode));
		return 0;
	}
	if (strcmp(argv[1], "default") == 0) {
		g_bench_cfg.limit_mode = BENCH_LIMIT_DEFAULT;
	} else if (strcmp(argv[1], "uncapped") == 0) {
		g_bench_cfg.limit_mode = BENCH_LIMIT_UNCAPPED;
	} else if (strcmp(argv[1], "both") == 0) {
		g_bench_cfg.limit_mode = BENCH_LIMIT_BOTH;
	} else {
		shell_error(sh, "usage: bench limit <default|uncapped|both>");
		return -EINVAL;
	}
	shell_print(sh, "limit_mode: %s", limit_mode_str(g_bench_cfg.limit_mode));
	return 0;
}

static int cmd_peak(const struct shell *sh, size_t argc, char **argv)
{
	if (argc < 2) {
		shell_print(sh, "peak_ref: %u MB/s", g_bench_cfg.peak_mbps);
		return 0;
	}
	uint32_t v = strtoul(argv[1], NULL, 0);

	if (v == 0) {
		shell_error(sh, "peak must be > 0");
		return -EINVAL;
	}
	g_bench_cfg.peak_mbps = v;
	shell_print(sh, "peak_ref set to %u MB/s", g_bench_cfg.peak_mbps);
	return 0;
}

static int cmd_dur(const struct shell *sh, size_t argc, char **argv)
{
	if (argc < 3) {
		shell_print(sh, "warmup %u ms, %u x %u ms windows",
			    g_bench_cfg.warmup_ms, g_bench_cfg.num_windows, g_bench_cfg.window_ms);
		return 0;
	}
	uint32_t warm_s = strtoul(argv[1], NULL, 0);
	uint32_t samp_s = strtoul(argv[2], NULL, 0);

	if (samp_s == 0) {
		samp_s = 1;
	}
	g_bench_cfg.warmup_ms = warm_s * 1000U;
	g_bench_cfg.window_ms = 1000U;
	g_bench_cfg.num_windows = samp_s;
	shell_print(sh, "timing: warmup %u s, sample %u s (%u x 1000 ms)", warm_s, samp_s, samp_s);
	return 0;
}

static int cmd_run(const struct shell *sh, size_t argc, char **argv)
{
	if (argc < 2) {
		shell_error(sh, "usage: bench run <all|ve|ve_disp|ve_g2d_disp|cpu|disp|g2d|code|conc>");
		return -EINVAL;
	}
	const char *s = argv[1];

	if (strcmp(s, "all") == 0) {
		return bench_run_all();
	}
	if (strcmp(s, "ve") == 0) {
		return bench_run_ve(false, false);
	}
	if (strcmp(s, "ve_disp") == 0) {
		return bench_run_ve(true, false);
	}
	if (strcmp(s, "ve_g2d_disp") == 0) {
		return bench_run_ve(true, true);
	}
	if (strcmp(s, "cpu") == 0) {
		return bench_run_cpu();
	}
	if (strcmp(s, "disp") == 0) {
		return bench_run_disp();
	}
	if (strcmp(s, "g2d") == 0) {
		return bench_run_g2d();
	}
	if (strcmp(s, "code") == 0) {
		return bench_run_code();
	}
	if (strcmp(s, "conc") == 0) {
		return bench_run_conc();
	}
	shell_error(sh, "unknown scenario '%s' (use all|ve|ve_disp|ve_g2d_disp|cpu|disp|g2d|code|conc)", s);
	return -EINVAL;
}

SHELL_STATIC_SUBCMD_SET_CREATE(sub_bench,
	SHELL_CMD(status, NULL, "Show current benchmark configuration", cmd_status),
	SHELL_CMD(ls, NULL, "List files on /SD:", cmd_ls),
	SHELL_CMD_ARG(file, NULL, "file [path]: get/set SD video path (.mp4/.h264)", cmd_file, 1, 1),
	SHELL_CMD_ARG(preload, NULL, "preload [on|off]: preload video into PSRAM", cmd_preload, 1, 1),
	SHELL_CMD_ARG(limit, NULL, "limit [default|uncapped|both]: CPU MBUS cap mode", cmd_limit, 1, 1),
	SHELL_CMD_ARG(peak, NULL, "peak [MB/s]: set theoretical PSRAM peak (default 1008)", cmd_peak, 1, 1),
	SHELL_CMD_ARG(dur, NULL, "dur [warmup_s sample_s]: set warmup & sample duration", cmd_dur, 1, 2),
	SHELL_CMD_ARG(run, NULL, "run <all|ve|ve_disp|ve_g2d_disp|cpu|disp|g2d|code|conc>", cmd_run, 2, 0),
	SHELL_SUBCMD_SET_END);

SHELL_CMD_REGISTER(bench, &sub_bench, "PSRAM bandwidth utilization benchmark", NULL);
