cmake_minimum_required(VERSION 3.20.0)
find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(psram_bw_bench)

target_sources(app PRIVATE
	src/main.c
	src/mtop_sampler.c
	src/video_source.c
	src/bench_ve.c
	src/bench_cpu.c
	src/bench_disp.c
	src/bench_g2d.c
	src/bench_code.c
	src/bench_conc.c
	src/bench_shell.c
)
