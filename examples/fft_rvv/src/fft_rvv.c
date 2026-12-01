/*
 * Copyright (c) 2026 Yuzuki Tsuru
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * RVV implementation of the radix-2 DIT FFT. Each stage has groups * half
 * butterflies; the butterfly index j and the group index g are independent.
 * The kernel vectorizes the larger of the two:
 *
 *   - few groups, long half (late stages): unit-stride vectors over j, the
 *     twiddle is loaded as a vector as well;
 *   - many groups, short half (early stages): strided vectors over g, the
 *     twiddle for a fixed j is a scalar.
 *
 * Both paths use e32, m4: one vector holds 16 floats. The vector products
 * are written as separate multiply and add/subtract operations. The fused
 * multiply-add intrinsics (__riscv_vfmacc_* / __riscv_vfmsac_*) compiled to
 * the matching instructions but produced incorrect results on this C907
 * with the XuanTie 14.1.1 toolchain, so they are not used here.
 */

#include <riscv_vector.h>

#include "fft.h"

static void stage_over_groups(float *re, float *im, int half, int len, int groups)
{
	const float *twr = &fft_tw_re[half - 1];
	const float *twi = &fft_tw_im[half - 1];
	ptrdiff_t stride = (ptrdiff_t)len * (ptrdiff_t)sizeof(float);

	for (int j = 0; j < half; j++) {
		float wr = twr[j];
		float wi = twi[j];
		int g = 0;

		while (g < groups) {
			size_t vl = __riscv_vsetvl_e32m4((size_t)(groups - g));
			size_t off = (size_t)g * (size_t)len + (size_t)j;
			vfloat32m4_t ur = __riscv_vlse32_v_f32m4(re + off, stride, vl);
			vfloat32m4_t ui = __riscv_vlse32_v_f32m4(im + off, stride, vl);
			vfloat32m4_t vr = __riscv_vlse32_v_f32m4(re + off + half, stride, vl);
			vfloat32m4_t vi = __riscv_vlse32_v_f32m4(im + off + half, stride, vl);
			vfloat32m4_t tr = __riscv_vfsub_vv_f32m4(
				__riscv_vfmul_vf_f32m4(vr, wr, vl),
				__riscv_vfmul_vf_f32m4(vi, wi, vl), vl);
			vfloat32m4_t ti = __riscv_vfadd_vv_f32m4(
				__riscv_vfmul_vf_f32m4(vr, wi, vl),
				__riscv_vfmul_vf_f32m4(vi, wr, vl), vl);

			__riscv_vsse32_v_f32m4(re + off, stride,
					       __riscv_vfadd_vv_f32m4(ur, tr, vl), vl);
			__riscv_vsse32_v_f32m4(im + off, stride,
					       __riscv_vfadd_vv_f32m4(ui, ti, vl), vl);
			__riscv_vsse32_v_f32m4(re + off + half, stride,
					       __riscv_vfsub_vv_f32m4(ur, tr, vl), vl);
			__riscv_vsse32_v_f32m4(im + off + half, stride,
					       __riscv_vfsub_vv_f32m4(ui, ti, vl), vl);

			g += (int)vl;
		}
	}
}

static void stage_over_j(float *re, float *im, int i, int half)
{
	const float *twr = &fft_tw_re[half - 1];
	const float *twi = &fft_tw_im[half - 1];
	int j = 0;

	while (j < half) {
		size_t vl = __riscv_vsetvl_e32m4((size_t)(half - j));
		size_t a = (size_t)i + (size_t)j;
		size_t b = a + (size_t)half;
		vfloat32m4_t ur = __riscv_vle32_v_f32m4(re + a, vl);
		vfloat32m4_t ui = __riscv_vle32_v_f32m4(im + a, vl);
		vfloat32m4_t vr = __riscv_vle32_v_f32m4(re + b, vl);
		vfloat32m4_t vi = __riscv_vle32_v_f32m4(im + b, vl);
		vfloat32m4_t wr = __riscv_vle32_v_f32m4(twr + j, vl);
		vfloat32m4_t wi = __riscv_vle32_v_f32m4(twi + j, vl);
		vfloat32m4_t tr = __riscv_vfsub_vv_f32m4(
			__riscv_vfmul_vv_f32m4(vr, wr, vl),
			__riscv_vfmul_vv_f32m4(vi, wi, vl), vl);
		vfloat32m4_t ti = __riscv_vfadd_vv_f32m4(
			__riscv_vfmul_vv_f32m4(vr, wi, vl),
			__riscv_vfmul_vv_f32m4(vi, wr, vl), vl);

		__riscv_vse32_v_f32m4(re + a, __riscv_vfadd_vv_f32m4(ur, tr, vl), vl);
		__riscv_vse32_v_f32m4(im + a, __riscv_vfadd_vv_f32m4(ui, ti, vl), vl);
		__riscv_vse32_v_f32m4(re + b, __riscv_vfsub_vv_f32m4(ur, tr, vl), vl);
		__riscv_vse32_v_f32m4(im + b, __riscv_vfsub_vv_f32m4(ui, ti, vl), vl);

		j += (int)vl;
	}
}

void fft_rvv(float *re, float *im, int n)
{
	fft_bit_reverse(re, im, n);

	for (int len = 2; len <= n; len <<= 1) {
		int half = len >> 1;
		int groups = n / len;

		if (groups >= half) {
			stage_over_groups(re, im, half, len, groups);
		} else {
			for (int i = 0; i < n; i += len) {
				stage_over_j(re, im, i, half);
			}
		}
	}
}
