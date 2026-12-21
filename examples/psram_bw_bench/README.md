# F101 PSRAM Bandwidth Utilization Benchmark (`psram_bw_bench`)

Evaluates PSRAM bandwidth utilization on YuzukiHD F101 (`sun252i_f101`) using the hardware MBUS PMU (`mbus_sunxi`, equivalent to Allwinner `mtop`) across 6 workload scenarios:

1. `ve` — Hardware VE H.264 decode (display blanked)
2. `ve_disp` — VE H.264 decode + direct NV12 display on DE video plane
3. `ve_g2d_disp` — VE H.264 decode + G2D NV12->RGB565 scale + DE display
4. `cpu` — CPU memory access patterns (seq read/write/copy, 64B stride), with default CPU cap vs uncapped comparison
5. `disp` — Display Engine scanout (static RGB565, static NV12 YUV, active UI refresh)
6. `g2d` — G2D 2D accelerator operations (fill, RGB copy, NV12->RGB565 scale, 90° rotate, alpha blend)
7. `code` — Code execution efficiency from PSRAM (L1 I-Cache hit vs >128 KiB PSRAM I-fetch vs mixed compute+R/W)
8. `conc` — Multi-master concurrency (DE+G2D+CPU, VE+G2D+DE, 4-master full load with memcpy or I-Cache miss code)

## Build

```sh
. ./env.sh
west build -p always -b yuzukineko -d build/psram_bw_bench zephyr-components/examples/psram_bw_bench
```

## Run via FEL RAM boot

```sh
xfel write 0x20000 out/syterkit-efex/init_psram_efex.bin
xfel exec 0x20000
xfel write 0x40000000 build/psram_bw_bench/zephyr/zephyr.bin
xfel exec 0x40000000
```

## Shell commands

- `bench ls` — List files in `/SD:`
- `bench file <path>` — Set video file path (`.mp4` or `.h264`, e.g. `/SD:/test.mp4`)
- `bench preload <on|off>` — Preload compressed bitstream into RAM (isolates VE from SD I/O) or stream from SD
- `bench limit <default|uncapped|both>` — MBUS CPU bandwidth cap mode
- `bench peak <MB/s>` — Set theoretical PSRAM peak bandwidth reference (default `1008` MB/s)
- `bench dur <warmup_s> <sample_s>` — Set warmup and sampling duration (default `1 5`)
- `bench run <all|ve|ve_disp|ve_g2d_disp|cpu|disp|g2d|code|conc>` — Run benchmark scenario(s)
- `mbus stats [ms]` / `mbus prio` / `mbus limit` — Raw MBUS driver shell commands
