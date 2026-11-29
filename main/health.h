/*
 * SPDX-FileCopyrightText: 2026 S. Rae
 * SPDX-License-Identifier: Apache-2.0
 */
/*
 * A health line on the monitor once a minute: free memory (and how broken up it is), how much of the
 * processor each task used, the buffer and dropout counts. For finding what changes over a long run.
 */
#pragma once
void health_start(void);

/* The screen's task calls this a few times a second (main.c's np_cb); a minute without it is logged. */
void health_ui_beat(void);
