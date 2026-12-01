/*
 * Copyright (c) 2026 Yuzuki Tsuru
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef FFT_H_
#define FFT_H_

#define FFT_N 1024

/* stage twiddles, contiguous per stage: stage len = 2^s starts at 2^(s-1) - 1 */
extern float fft_tw_re[FFT_N - 1];
extern float fft_tw_im[FFT_N - 1];

void fft_init(int n);
void fft_bit_reverse(float *re, float *im, int n);

/* complex radix-2 DIT, split real/imaginary arrays, in place */
void fft_scalar(float *re, float *im, int n);
void fft_rvv(float *re, float *im, int n);

#endif /* FFT_H_ */
