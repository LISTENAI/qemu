/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef TESTS_QTEST_LISTENAI_TEST_UTILS_H
#define TESTS_QTEST_LISTENAI_TEST_UTILS_H

#include <glib.h>
#include "libqtest.h"

/* Quote one argument for libqtest's platform-specific process launcher. */
static inline char *listenai_test_quote_arg(const char *arg)
{
#ifdef _WIN32
    GString *quoted = g_string_new("\"");
    gsize slashes = 0;

    for (const char *p = arg; ; p++) {
        if (*p == '\\') {
            slashes++;
            continue;
        }
        /* Escape quotes and double trailing backslashes before a quote. */
        gsize count = (*p == '"' || !*p) ? slashes * 2 : slashes;

        for (gsize i = 0; i < count; i++) {
            g_string_append_c(quoted, '\\');
        }
        slashes = 0;
        if (!*p) {
            break;
        }
        if (*p == '"') {
            g_string_append_c(quoted, '\\');
        }
        g_string_append_c(quoted, *p);
    }
    g_string_append_c(quoted, '"');
    return g_string_free(quoted, false);
#else
    return g_shell_quote(arg);
#endif
}

/* Start a one-device fixture on the public LS2684 assembly interface. */
static inline QTestState *listenai_test_arcs_board(const char *devices)
{
    g_auto(GStrv) env = g_listenv();
    g_autofree char *board = NULL;
    g_autofree char *json = g_strdup_printf(
        "{\"version\":1,\"chip\":\"ls2684\",\"buttons\":[],"
        "\"indicators\":[],%s}", devices);
    int fd = g_file_open_tmp("listenai-qtest-board-XXXXXX", &board, NULL);
    QTestState *q;

    g_assert_cmpint(fd, >=, 0);
    close(fd);
    g_assert_true(g_file_set_contents(board, json, -1, NULL));
    /* An ambient instance may point to writable Flash, OTP or captures. */
    for (char **name = env; *name; name++) {
        if (g_str_has_prefix(*name, "ARCS_QEMU_")) {
            g_unsetenv(*name);
        }
    }
    g_setenv("ARCS_QEMU_BOARD", board, true);
    g_setenv("ARCS_QEMU_BUDGET_NS", "10000000000", true);
    q = qtest_init("-machine arcs-board");
    g_unsetenv("ARCS_QEMU_BOARD");
    g_unsetenv("ARCS_QEMU_BUDGET_NS");
    unlink(board);
    return q;
}

/* Let exit notifiers finish captures before releasing the test process. */
static inline void listenai_test_quit(QTestState *q)
{
    qtest_qmp_assert_success(q, "{'execute': 'quit'}");
    qtest_wait_qemu(q);
    qtest_quit(q);
}

#endif
