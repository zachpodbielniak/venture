/*
 * venture-work-service-private.h - What the work service's tests reach into
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef VENTURE_WORK_SERVICE_PRIVATE_H
#define VENTURE_WORK_SERVICE_PRIVATE_H

#include <glib.h>

G_BEGIN_DECLS

/**
 * VentureWorkServiceTestStage:
 * @VENTURE_WORK_TEST_BEFORE_LOOP: on the agent thread, after it has reported
 *   itself started and before it runs its loop
 * @VENTURE_WORK_TEST_QUIT_SENT: on the finalizing thread, after it has asked
 *   the loop to quit and before it joins the agent thread
 *
 * Where a test hook is called from.
 */
typedef enum
{
	VENTURE_WORK_TEST_BEFORE_LOOP,
	VENTURE_WORK_TEST_QUIT_SENT
} VentureWorkServiceTestStage;

/**
 * VentureWorkServiceTestHook:
 * @stage: where the caller is
 * @user_data: what venture_work_service_set_test_hook() was given
 */
typedef void (*VentureWorkServiceTestHook)(VentureWorkServiceTestStage stage,
                                           gpointer user_data);

/**
 * venture_work_service_set_test_hook:
 * @hook: (nullable) (scope forever): the hook, or %NULL for none
 * @user_data: data for @hook
 *
 * Lets a test hold the agent thread at a chosen point. Process wide and not
 * locked: set it before a service is made and clear it after the service is
 * gone.
 */
void
venture_work_service_set_test_hook(
	VentureWorkServiceTestHook	 hook,
	gpointer			 user_data
);

G_END_DECLS

#endif /* VENTURE_WORK_SERVICE_PRIVATE_H */
