/*
 * Copyright (c) 2026 Yuzuki Tsuru
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "fft.h"
#include "fft_math.h"

float fft_tw_re[FFT_N - 1];
float fft_tw_im[FFT_N - 1];

void fft_init(int n)
{
	for (int len = 2; len <= n; len <<= 1) {
		int half = len >> 1;

		for (int j = 0; j < half; j++) {
			float phase = -2.0f * FFT_PI * (float)j / (float)len;

			fft_tw_re[half - 1 + j] = fft_cos(phase);
			fft_tw_im[half - 1 + j] = fft_sin(phase);
		}
	}
}

void fft_bit_reverse(float *re, float *im, int n)
{
	for (int i = 1, j = 0; i < n; i++) {
		int bit = n >> 1;

		for (; j & bit; bit >>= 1) {
			j ^= bit;
		}
		j ^= bit;

		if (i < j) {
			float tr = re[i];
			float ti = im[i];

			re[i] = re[j];
			im[i] = im[j];
			re[j] = tr;
			im[j] = ti;
		}
	}
}
