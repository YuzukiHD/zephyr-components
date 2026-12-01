/*
 * Copyright (c) 2026 Yuzuki Tsuru
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * This application computes a 1024-point complex FFT with a scalar and an
 * RVV implementation, verifies both against known spectra, and measures
 * their execution time.
 */

#include <string.h>

#include <riscv_vector.h>
#include <zephyr/kernel.h>

#include "fft.h"
#include "fft_math.h"

#define N FFT_N
#define REPS 10

static float sig_re[N], sig_im[N];
static float work_re[N], work_im[N];
static float ref_re[N], ref_im[N];
static float out_re[N], out_im[N];

/* results retained to prevent dead-code elimination */
static volatile float sink_re, sink_im;

typedef void (*fft_fn)(float *, float *, int);

static void fill_random(void)
{
	uint32_t seed = 0x12345678U;

	for (int i = 0; i < N; i++) {
		seed = seed * 1664525U + 1013904223U;
		sig_re[i] = (float)(int32_t)(seed >> 8) / 8388608.0f;
		seed = seed * 1664525U + 1013904223U;
		sig_im[i] = (float)(int32_t)(seed >> 8) / 8388608.0f;
	}
}

static void fill_impulse(void)
{
	memset(sig_re, 0, sizeof(sig_re));
	memset(sig_im, 0, sizeof(sig_im));
	sig_re[0] = 1.0f;
}

static void fill_tone(int bin)
{
	for (int n = 0; n < N; n++) {
		float phase = 2.0f * FFT_PI * (float)bin * (float)n / (float)N;

		sig_re[n] = fft_cos(phase);
		sig_im[n] = fft_sin(phase);
	}
}

/* a delta at n = 0 transforms to 1 in every bin */
static float max_error_flat(const float *re, const float *im)
{
	float worst = 0.0f;

	for (int k = 0; k < N; k++) {
		float dr = re[k] - 1.0f;
		float di = im[k];
		float e = fft_sqrt(dr * dr + di * di);

		if (e > worst) {
			worst = e;
		}
	}
	return worst;
}

/* one positive-frequency tone of amplitude 1 lands in `bin` with value N */
static float max_error_tone(const float *re, const float *im, int bin)
{
	float worst = 0.0f;

	for (int k = 0; k < N; k++) {
		float er = (k == bin) ? (float)N : 0.0f;
		float dr = re[k] - er;
		float di = im[k];
		float e = fft_sqrt(dr * dr + di * di);

		if (e > worst) {
			worst = e;
		}
	}
	return worst;
}

static float max_error(const float *ar, const float *ai,
		       const float *br, const float *bi)
{
	float worst = 0.0f;

	for (int k = 0; k < N; k++) {
		float dr = ar[k] - br[k];
		float di = ai[k] - bi[k];
		float e = fft_sqrt(dr * dr + di * di);

		if (e > worst) {
			worst = e;
		}
	}
	return worst;
}

static float parseval_error(const float *re, const float *im)
{
	double spectrum = 0.0;
	double signal = 0.0;

	for (int k = 0; k < N; k++) {
		spectrum += (double)re[k] * (double)re[k] +
			    (double)im[k] * (double)im[k];
		signal += (double)sig_re[k] * (double)sig_re[k] +
			  (double)sig_im[k] * (double)sig_im[k];
	}
	spectrum /= (double)N;
	return (float)fft_fabs((float)((spectrum - signal) / signal));
}

static uint32_t measure(fft_fn fn, int reps)
{
	uint64_t total = 0;

	for (int r = 0; r < reps; r++) {
		uint32_t t0, t1;

		memcpy(work_re, sig_re, sizeof(sig_re));
		memcpy(work_im, sig_im, sizeof(sig_im));

		t0 = k_cycle_get_32();
		fn(work_re, work_im, N);
		t1 = k_cycle_get_32();

		total += (uint32_t)(t1 - t0);
	}

	sink_re = work_re[N / 2];
	sink_im = work_im[N / 2];
	return (uint32_t)(total / (uint64_t)reps);
}

int main(void)
{
	size_t vlenb = __riscv_vsetvlmax_e8m1();
	uint32_t cycles_scalar, cycles_rvv;
	float err_impulse, err_tone, err_diff, err_parseval;

	fft_init(N);

	printk("\nFFT RVV sample, N=%d\n", N);
	printk("VLEN = %u bits (vlenb = %u)\n",
	       (unsigned int)(vlenb * 8U), (unsigned int)vlenb);

	/* delta at n = 0 transforms to a flat spectrum of 1 */
	fill_impulse();
	memcpy(work_re, sig_re, sizeof(sig_re));
	memcpy(work_im, sig_im, sizeof(sig_im));
	fft_rvv(work_re, work_im, N);
	err_impulse = max_error_flat(work_re, work_im);
	printk("impulse: max error %.6f\n", (double)err_impulse);

	/* a single positive-frequency tone lands in one bin with amplitude N */
	fill_tone(37);
	memcpy(work_re, sig_re, sizeof(sig_re));
	memcpy(work_im, sig_im, sizeof(sig_im));
	fft_rvv(work_re, work_im, N);
	err_tone = max_error_tone(work_re, work_im, 37);
	printk("tone bin 37: max error %.6f\n", (double)err_tone);
	{
		int peak = 0;
		float peak_power = 0.0f;

		for (int k = 0; k < N; k++) {
			float p = work_re[k] * work_re[k] + work_im[k] * work_im[k];

			if (p > peak_power) {
				peak_power = p;
				peak = k;
			}
		}
		printk("tone RVV peak bin %d, X[37] = %.3f %+.3f\n", peak,
		       (double)work_re[37], (double)work_im[37]);
	}

	memcpy(work_re, sig_re, sizeof(sig_re));
	memcpy(work_im, sig_im, sizeof(sig_im));
	fft_scalar(work_re, work_im, N);
	printk("tone scalar X[37] = %.3f %+.3f\n",
	       (double)work_re[37], (double)work_im[37]);

	/* scalar and vector kernels must agree on a random signal */
	fill_random();
	memcpy(work_re, sig_re, sizeof(sig_re));
	memcpy(work_im, sig_im, sizeof(sig_im));
	fft_scalar(work_re, work_im, N);
	memcpy(ref_re, work_re, sizeof(ref_re));
	memcpy(ref_im, work_im, sizeof(ref_im));

	memcpy(work_re, sig_re, sizeof(sig_re));
	memcpy(work_im, sig_im, sizeof(sig_im));
	fft_rvv(work_re, work_im, N);
	memcpy(out_re, work_re, sizeof(out_re));
	memcpy(out_im, work_im, sizeof(out_im));

	err_diff = max_error(ref_re, ref_im, out_re, out_im);
	err_parseval = parseval_error(out_re, out_im);
	printk("scalar vs RVV: max error %.6f\n", (double)err_diff);
	printk("Parseval: relative error %.6f\n", (double)err_parseval);

	cycles_scalar = measure(fft_scalar, REPS);
	cycles_rvv = measure(fft_rvv, REPS);

	printk("scalar: %u cycles/FFT (%u us)\n", cycles_scalar,
	       (unsigned int)((uint64_t)cycles_scalar * 1000000ULL /
			      CONFIG_SYS_CLOCK_HW_CYCLES_PER_SEC));
	printk("RVV:    %u cycles/FFT (%u us)\n", cycles_rvv,
	       (unsigned int)((uint64_t)cycles_rvv * 1000000ULL /
			      CONFIG_SYS_CLOCK_HW_CYCLES_PER_SEC));
	printk("speedup: %.2fx\n", (double)cycles_scalar / (double)cycles_rvv);
	printk("checksum: %.3f %.3f\n", (double)sink_re, (double)sink_im);
	return 0;
}
