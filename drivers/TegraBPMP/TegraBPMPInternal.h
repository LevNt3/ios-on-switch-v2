/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef TEGRA_BPMP_INTERNAL_H
#define TEGRA_BPMP_INTERNAL_H

#include <stdbool.h>
#include <stdint.h>

#define TEGRA_BPMP_CLK_ID_MAX 0x00ffffffu

int bpmp_begin_request(bool allow_init, bool serialize_set, uint32_t required_cap, char *line,
		       unsigned long size);
void bpmp_end_request(bool serialize_set);
int bpmp_clk_call(uint32_t clk_id, unsigned int cmd, const void *args, int args_size, void *reply,
		  int reply_size);
int bpmp_clk_rate(uint32_t clk_id, unsigned int cmd, int64_t hz, int64_t *out);
int bpmp_clk_get_rate(uint32_t clk_id, int64_t *out);

#ifdef TEGRA_BPMP_HOST_TEST
void tegra_bpmp_test_reset(void);
#endif

#endif
