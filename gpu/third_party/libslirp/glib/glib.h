/* SPDX-License-Identifier: GPL-2.0-or-later */
/* The few GLib names libslirp uses, on plain libc, so the app needs no GLib. */
#ifndef SODIOID_GLIB_H
#define SODIOID_GLIB_H
#include <arpa/inet.h>
#include <errno.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef char gchar;
typedef int gint, gboolean;
typedef unsigned int guint;
typedef void *gpointer;
typedef char **GStrv;
typedef int GPid, GSpawnFlags;
typedef void (*GSpawnChildSetupFunc)(gpointer);
typedef struct { char *message; } GError;
typedef struct { const char *key; guint value; } GDebugKey;
typedef struct { char *str; size_t len, room; } GString;
typedef struct { int unused; } GRand;

#define TRUE 1
#define FALSE 0
#define G_OS_UNIX 1
#define G_BIG_ENDIAN __ORDER_BIG_ENDIAN__
#define G_LITTLE_ENDIAN __ORDER_LITTLE_ENDIAN__
#define G_BYTE_ORDER __BYTE_ORDER__
#define G_SPAWN_SEARCH_PATH 0
#define G_UNLIKELY(x) __builtin_expect(!!(x), 0)
#define G_LIKELY(x) __builtin_expect(!!(x), 1)
#define G_N_ELEMENTS(a) (sizeof(a) / sizeof((a)[0]))
#define G_SIZEOF_MEMBER(t, m) sizeof(((t *)0)->m)
#define G_STATIC_ASSERT(x) _Static_assert(x, #x)
#define G_GNUC_PRINTF(a, b) __attribute__((format(printf, a, b)))
#define GLIB_CHECK_VERSION(a, b, c) 1
#ifndef MIN
#define MIN(a, b) ((a) < (b) ? (a) : (b))
#define MAX(a, b) ((a) > (b) ? (a) : (b))
#endif

/* Where libslirp's messages go; set by net_core.c */
extern void (*slirp_glib_log)(const char *msg);
static inline G_GNUC_PRINTF(1, 2) void g_log_(const char *fmt, ...)
{
	char b[256];
	va_list ap;

	va_start(ap, fmt);
	vsnprintf(b, sizeof(b), fmt, ap);
	va_end(ap);
	if (slirp_glib_log)
		slirp_glib_log(b);
}
#define g_debug(...) do { } while (0)
#define g_warning(...) g_log_(__VA_ARGS__)
#define g_critical(...) g_log_(__VA_ARGS__)
#define g_error(...) do { g_log_(__VA_ARGS__); abort(); } while (0)
#define g_assert(x) do { if (!(x)) g_error("assertion failed: %s", #x); } while (0)
#define g_assert_not_reached() g_error("unreachable: %s:%d", __FILE__, __LINE__)
#define g_warn_if_fail(x) do { if (!(x)) g_warning("check failed: %s", #x); } while (0)
#define g_warn_if_reached() g_warning("reached: %s:%d", __FILE__, __LINE__)
#define g_return_if_fail(x) do { if (!(x)) { g_critical("check failed: %s", #x); return; } } while (0)
#define g_return_val_if_fail(x, v) do { if (!(x)) { g_critical("check failed: %s", #x); return (v); } } while (0)

static inline void *g_check_(void *p) { if (!p) abort(); return p; }
#define g_malloc(n) g_check_(malloc((n) ? (n) : 1))
#define g_malloc0(n) g_check_(calloc(1, (n) ? (n) : 1))
#define g_realloc(p, n) g_check_(realloc(p, (n) ? (n) : 1))
#define g_new(t, n) ((t *)g_check_(calloc((n) ? (n) : 1, sizeof(t))))
#define g_new0(t, n) g_new(t, n)
#define g_free free
#define g_strdup(s) ((s) ? (char *)g_check_(strdup(s)) : NULL)
#define g_strerror strerror
#define g_getenv getenv
#define g_snprintf snprintf
#define g_vsnprintf vsnprintf
#define g_str_has_prefix(s, p) (!strncmp(s, p, strlen(p)))
static inline size_t g_strlcpy(char *d, const char *s, size_t n)
{
	snprintf(d, n, "%s", s);
	return strlen(s);
}
static inline guint g_strv_length(GStrv v) { guint n = 0; while (v[n]) n++; return n; }
static inline void g_strfreev(GStrv v) { for (int i = 0; v && v[i]; i++) free(v[i]); free(v); }
static inline char *g_strstr_len(const char *h, ptrdiff_t n, const char *needle)
{
	return n < 0 ? strstr(h, needle) : memmem(h, strnlen(h, n), needle, strlen(needle));
}

static inline GString *g_string_new(const char *s)
{
	GString *g = g_new(GString, 1);

	g->str = g_strdup(s ? s : "");
	g->len = strlen(g->str);
	return g;
}
static inline G_GNUC_PRINTF(2, 3) void g_string_append_printf(GString *g, const char *fmt, ...)
{
	char *add = NULL;
	va_list ap;
	int n;

	va_start(ap, fmt);
	n = vasprintf(&add, fmt, ap);
	va_end(ap);
	if (n < 0)
		abort();
	g->str = g_realloc(g->str, g->len + n + 1);
	memcpy(g->str + g->len, add, n + 1);
	g->len += n;
	free(add);
}
static inline char *g_string_free(GString *g, gboolean all)
{
	char *s = g->str;

	free(g);
	if (all) {
		free(s);
		s = NULL;
	}
	return s;
}

static inline GRand *g_rand_new(void) { return g_new(GRand, 1); }
#define g_rand_free free
static inline int g_rand_int_range(GRand *r, int from, int to)
{
	(void)r;
	return from + (int)(arc4random() % (unsigned int)(to - from));
}

/* Never used: nothing here forwards the guest to a program or sets SLIRP_DEBUG */
static inline guint g_parse_debug_string(const char *s, const GDebugKey *k, guint n) { return 0; }
static inline void g_error_free(GError *e) { free(e); }
static inline gboolean g_no_spawn_(GError **e)
{
	*e = g_new(GError, 1);
	(*e)->message = (char *)"not supported";
	return FALSE;
}
#define g_shell_parse_argv(s, c, v, e) g_no_spawn_(e)
#define g_spawn_async_with_fds(wd, v, env, f, c, d, p, i, o, er, e) g_no_spawn_(e)
#define g_spawn_async(wd, v, env, f, c, d, p, e) g_no_spawn_(e)
typedef int16_t gint16;
typedef int32_t gint32;
#define GUINT16_FROM_BE(x) ntohs(x)
#define GUINT16_TO_BE(x)   htons(x)
#define GUINT32_FROM_BE(x) ntohl(x)
#define GUINT32_TO_BE(x)   htonl(x)
#define GINT16_FROM_BE(x)  ((gint16)ntohs((uint16_t)(x)))
#define GINT16_TO_BE(x)    ((gint16)htons((uint16_t)(x)))
#define GINT32_FROM_BE(x)  ((gint32)ntohl((uint32_t)(x)))
#define GINT32_TO_BE(x)    ((gint32)htonl((uint32_t)(x)))

#endif
