/*
 * Copyright (c) 2026 Yuzuki Tsuru
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Reference implementation: the same radix-2 DIT FFT as fft_rvv.c, written
 * without vector intrinsics. CMake compiles this file with
 * -fno-tree-vectorize, so the compiler cannot turn the loops into RVV code
 * either; the two functions are a fair scalar/vector comparison.
 */

#include "fft.h"

void fft_scalar(float *re, float *im, int n)
{
	fft_bit_reverse(re, im, n);

	for (int len = 2; len <= n; len <<= 1) {
		int half = len >> 1;
		const float *twr = &fft_tw_re[half - 1];
		const float *twi = &fft_tw_im[half - 1];

		for (int i = 0; i < n; i += len) {
			for (int j = 0; j < half; j++) {
				int a = i + j;
				int b = a + half;
				float wr = twr[j];
				float wi = twi[j];
				float vr = re[b] * wr - im[b] * wi;
				float vi = re[b] * wi + im[b] * wr;
				float ur = re[a];
				float ui = im[a];

				re[a] = ur + vr;
				im[a] = ui + vi;
				re[b] = ur - vr;
				im[b] = ui - vi;
			}
		}
	}
}
