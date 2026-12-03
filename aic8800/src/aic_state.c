/*
 * Copyright (c) 2026 Yuzuki Tsuru
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * The static data of the driver is in two sections of its own (aic_state.ld). The kernel does not
 * set them up at boot, this file does, and puts them back to the start values when the driver is
 * shut down, so that the next start finds the driver as it was after the boot.
 */

#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <zephyr/init.h>
#include <zephyr/kernel.h>

/* allocate the boot .aic_data snapshot from the libc arena, not the driver pool */
#undef malloc

extern char __aic_bss_start[], __aic_bss_end[];
extern char __aic_data_start[], __aic_data_end[], __aic_data_load_start[];
extern void aic_sdio_state_reset(void);

/* lives in AIC_KEEP (aic_state.ld): never reset or freed once captured */
static void *aic_data_snapshot;

static bool aic_data_has_separate_load_addr(void)
{
	uintptr_t volatile data_addr = (uintptr_t)__aic_data_start;
	uintptr_t volatile load_addr = (uintptr_t)__aic_data_load_start;

	return load_addr != data_addr;
}

void aic_state_save_initial(void)
{
	size_t data_len = (size_t)((uintptr_t)__aic_data_end - (uintptr_t)__aic_data_start);

	if (aic_data_has_separate_load_addr() || data_len == 0U || aic_data_snapshot != NULL) {
		return;
	}

	aic_data_snapshot = malloc(data_len);
	if (aic_data_snapshot != NULL) {
		memcpy(aic_data_snapshot, __aic_data_start, data_len);
	}
}

void aic_state_reset(void)
{
	size_t bss_len = (size_t)((uintptr_t)__aic_bss_end - (uintptr_t)__aic_bss_start);
	size_t data_len = (size_t)((uintptr_t)__aic_data_end - (uintptr_t)__aic_data_start);

	memset(__aic_bss_start, 0, bss_len);
	if (aic_data_has_separate_load_addr()) {
		memcpy(__aic_data_start, __aic_data_load_start, data_len);
	} else if (aic_data_snapshot != NULL) {
		memcpy(__aic_data_start, aic_data_snapshot, data_len);
	} else {
		aic_sdio_state_reset();
	}
}

static int aic_state_init(void)
{
	size_t bss_len = (size_t)((uintptr_t)__aic_bss_end - (uintptr_t)__aic_bss_start);
	size_t data_len = (size_t)((uintptr_t)__aic_data_end - (uintptr_t)__aic_data_start);

	memset(__aic_bss_start, 0, bss_len);
	if (aic_data_has_separate_load_addr()) {
		memcpy(__aic_data_start, __aic_data_load_start, data_len);
	}

	return 0;
}
SYS_INIT(aic_state_init, PRE_KERNEL_1, 0);
