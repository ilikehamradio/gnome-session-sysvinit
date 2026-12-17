/* -*- Mode: C; tab-width: 8; indent-tabs-mode: nil; c-basic-offset: 8 -*-
 * Leaving a session that has outlived the display manager that started it.
 * See leader-recover.c.
 */

#pragma once

/* Call when the session is over. If the GDM that started this session is gone,
 * hands the screen to the current GDM's greeter; otherwise does nothing. */
void leader_recover_return_to_greeter (void);
