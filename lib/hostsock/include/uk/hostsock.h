/* SPDX-License-Identifier: BSD-3-Clause */
/* Copyright (c) 2026, Unikraft GmbH and The Unikraft Authors.
 * Licensed under the BSD-3-Clause License (the "License").
 * You may not use this file except in compliance with the License.
 */

#ifndef __UK_HOSTSOCK_H__
#define __UK_HOSTSOCK_H__

#include <uk/config.h>

#ifdef __cplusplus
extern "C" {
#endif

#if CONFIG_LIBHOSTSOCK
int hostsock_poll_rings(int can_sleep);
int hostsock_rings_have_pending(void);
int hostsock_has_hot_ring(void);
int hostsock_rescan_events(void);
void hostsock_resume(void);
#endif /* CONFIG_LIBHOSTSOCK */

#ifdef __cplusplus
}
#endif

#endif /* __UK_HOSTSOCK_H__ */
