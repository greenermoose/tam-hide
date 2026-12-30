/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef TAM_HIDE_TUI_LOCK_H
#define TAM_HIDE_TUI_LOCK_H

#include "auth.h"

/* The cover as text, in the terminal on descriptors in_fd and out_fd, for
 * tam-balm, which shows that terminal on every display and gives it the keys.
 * It takes the alternate screen once it is ready to be typed at.
 *
 * Returns 0 only when the password was right. Anything else means that nobody
 * unlocked it: 1 when it could not go on, 2 when this is not a terminal. */
int tui_lock_run(int in_fd, int out_fd, auth_verify_fn verify, void *ctx);

#endif
