/*
 * tap_lite.h - Minimal header-only TAP producer, used when libtap is not
 * installed. Implements the subset of the libtap API used by the test suite:
 * plan(), ok(), cmp_ok() (int), diag(), done_testing().
 */
#ifndef TAP_LITE_H
#define TAP_LITE_H

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#define NO_PLAN -1

static int tap_lite_run;
static int tap_lite_failed;
static int tap_lite_planned = NO_PLAN;

static inline void tap_lite_plan(int n)
{
    tap_lite_planned = n;
    if (n != NO_PLAN)
        printf("1..%d\n", n);
}

static inline int diag(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    fputs("# ", stderr);
    vfprintf(stderr, fmt, ap);
    fputc('\n', stderr);
    va_end(ap);
    return 0;
}

static inline int tap_lite_ok(int pass, const char *file, int line, const char *fmt, ...)
{
    va_list ap;
    ++tap_lite_run;
    printf("%sok %d - ", pass ? "" : "not ", tap_lite_run);
    va_start(ap, fmt);
    vprintf(fmt, ap);
    va_end(ap);
    putchar('\n');
    if (!pass) {
        ++tap_lite_failed;
        diag("  Failed test at %s line %d.", file, line);
    }
    fflush(stdout);
    return pass;
}

static inline int tap_lite_cmp(int a, const char *op, int b)
{
    if (!strcmp(op, "==")) return a == b;
    if (!strcmp(op, "!=")) return a != b;
    if (!strcmp(op, "<"))  return a < b;
    if (!strcmp(op, "<=")) return a <= b;
    if (!strcmp(op, ">"))  return a > b;
    if (!strcmp(op, ">=")) return a >= b;
    return 0;
}

static inline int tap_lite_exit_status(void)
{
    if (tap_lite_planned == NO_PLAN)
        printf("1..%d\n", tap_lite_run);
    else if (tap_lite_planned != tap_lite_run) {
        diag("Looks like you planned %d tests but ran %d.", tap_lite_planned, tap_lite_run);
        return 255;
    }
    if (tap_lite_failed)
        diag("Looks like you failed %d test(s) of %d.", tap_lite_failed, tap_lite_run);
    return tap_lite_failed > 254 ? 254 : tap_lite_failed;
}

#define plan(n)               tap_lite_plan(n)
#define ok(test, ...)         tap_lite_ok(!!(test), __FILE__, __LINE__, __VA_ARGS__)
#define cmp_ok(a, op, b, ...) tap_lite_ok(tap_lite_cmp((a), (op), (b)), __FILE__, __LINE__, __VA_ARGS__)
#define done_testing()        return tap_lite_exit_status()

#endif /* TAP_LITE_H */
