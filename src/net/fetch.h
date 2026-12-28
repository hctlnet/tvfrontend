/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Asynchronous HTTP requests with small responses (JSON): a few worker threads,
 * the result arrives in the main thread from fetch_poll(). For teletext pages,
 * subtitle events and the like.
 */
#pragma once

#include <stdarg.h>
#include <stddef.h>

#define FETCH_URL_MAX 2048 /* a longer address is cut off */

/* status: HTTP status (0 = no connection), body NUL-terminated or NULL */
typedef void (*fetch_cb)(void *user, int status, const char *body, size_t len);

/* wake: wakes the main thread (may be NULL) */
void fetch_init(void (*wake)(void));
/* url "local:<path>" goes to the registered handler (in the calling
 * thread); the result arrives from fetch_poll as usual */
void fetch_get(const char *url, fetch_cb cb, void *user);
/* POST of a form: name, value, name, value, ..., NULL; an argument with the value NULL is left out. The body of the
 * answer comes with every status, that of an error too */
void fetch_post(const char *url, fetch_cb cb, void *user, ...) __attribute__((sentinel));
void fetch_postv(const char *url, fetch_cb cb, void *user, va_list args);
/* appends s to out (*o: the length so far) with %XX for all but the unreserved characters; -1 = no room */
int fetch_escape(char *out, size_t n, size_t *o, const char *s);
/* Handler for "local:": returns the status and *body (malloc, NUL-terminated) */
typedef int (*fetch_local_fn)(const char *path, char **body, size_t *len);
void fetch_set_local(fetch_local_fn fn);
void fetch_poll(void);
