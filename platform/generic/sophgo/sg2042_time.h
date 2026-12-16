/* SPDX-License-Identifier: BSD-2-Clause */
#ifndef __SOPHGO_SG2042_TIME_H__
#define __SOPHGO_SG2042_TIME_H__

#include <sbi/sbi_types.h>

u64 sg2042_pisces_time(void);
int sg2042_pisces_time_init(bool cold_boot);

#endif
