/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * The JSON API of tvheadend (/api/..., the one of its web interface), asked
 * asynchronously with the login of the settings. Most of what TVF asks here
 * needs the admin right. Main thread only: the answer comes from fetch_poll().
 */
#pragma once

#include "cJSON.h"

#include <stddef.h>

/* host NULL/"" = there is no server: every call answers "offline" */
void tvhapi_init(const char *host, const char *port, const char *user, const char *pass);

/* reply: the document (the callee's until the callback returns), NULL with an
 * err. err: NULL = answered, "noaccess" (the user lacks the right),
 * "unknown" (this server does not have the call), "refused" (it has it, but
 * not with these arguments), "offline" (no answer, or no JSON) */
typedef void (*tvhapi_cb)(void *user, const cJSON *reply, const char *err);

/* path: below /api ("status/inputs"), or with a leading '/' from the root
 * ("/comet/poll"). Then name, value, name, value, ..., NULL; an argument
 * with the value NULL is left out. */
void tvhapi_call(const char *path, tvhapi_cb cb, void *user, ...) __attribute__((sentinel));
/* the same as a POST: for calls that change something, and for arguments of any length */
void tvhapi_post(const char *path, tvhapi_cb cb, void *user, ...) __attribute__((sentinel));

/* the address of a path from the root with the login, for a request of one's own; 0 = ok, -1 = there is no server */
int tvhapi_url(const char *path, char *out, size_t n);
