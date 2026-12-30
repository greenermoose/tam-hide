/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef TAM_HIDE_DESKTOP_LOCK_H
#define TAM_HIDE_DESKTOP_LOCK_H

#include <sys/types.h>

/*
 * Ask uid's running tam-pane compositor to launch tam-hide by sending "lock\n"
 * to /run/user/<uid>/tam-pane/wayland-*.sock (verifying SO_PEERCRED == uid).
 * Non-blocking: returns 0 if the request was queued, -ENOENT if no matching
 * socket exists, or negative errno on error.
 */
int desktop_lock_request(uid_t uid);

#endif
