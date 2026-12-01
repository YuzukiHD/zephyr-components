/*
 * Copyright (c) 2026 Yuzuki Tsuru
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Float helpers for the FFT example. The minimal libc used by the Zephyr
 * port does not provide libm, so the twiddle generation and the error
 * checks use local implementations of sin, cos, sqrt and abs. The sine and
 * cosine polynomials are Taylor series reduced to [-pi/2, pi/2]; the
 * truncation error is below the float epsilon in that interval.
 */

#ifndef FFT_MATH_H_
#define FFT_MATH_H_

#define FFT_PI   3.14159265358979323846f
#define FFT_PI_2 1.57079632679489661923f
#define FFT_2PI  6.28318530717958647692f

static inline float fft_fabs(float x)
{
	return x < 0.0f ? -x : x;
}

static inline float fft_sqrt(float x)
{
	float r;

	__asm__ volatile("fsqrt.s %0, %1" : "=f"(r) : "f"(x));
	return r;
}

static inline float fft_sin_small(float x)
{
	float x2 = x * x;
	float p = 1.0f / 6227020800.0f;	/* 1/13! */

	p = -1.0f / 39916800.0f + x2 * p;	/* -1/11! */
	p = 1.0f / 362880.0f + x2 * p;		/* 1/9! */
	p = -1.0f / 5040.0f + x2 * p;		/* -1/7! */
	p = 1.0f / 120.0f + x2 * p;		/* 1/5! */
	p = -1.0f / 6.0f + x2 * p;		/* -1/3! */
	p = 1.0f + x2 * p;
	return x * p;
}

static inline float fft_sin(float x)
{
	int k = (int)(x / FFT_2PI);

	x -= (float)k * FFT_2PI;
	if (x > FFT_PI) {
		x -= FFT_2PI;
	} else if (x < -FFT_PI) {
		x += FFT_2PI;
	}
	if (x > FFT_PI_2) {
		x = FFT_PI - x;
	} else if (x < -FFT_PI_2) {
		x = -FFT_PI - x;
	}
	return fft_sin_small(x);
}

static inline float fft_cos(float x)
{
	return fft_sin(x + FFT_PI_2);
}

#endif /* FFT_MATH_H_ */
