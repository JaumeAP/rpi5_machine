/*
 * Move a machine from one QEMU to another in the middle of a qtest
 *
 * Copyright (c) 2026 Jaume Puig
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef TESTS_MOVE_MACHINE_H
#define TESTS_MOVE_MACHINE_H

#include "libqtest.h"
#include "qobject/qdict.h"

static inline void move_machine_wait(QTestState *qts)
{
    for (;;) {
        QDict *rsp = qtest_qmp(qts, "{ 'execute': 'query-migrate' }");
        const char *status = qdict_get_try_str(qdict_get_qdict(rsp, "return"),
                                               "status");
        bool done = status && g_str_equal(status, "completed");

        g_assert_false(status && g_str_equal(status, "failed"));
        qobject_unref(rsp);
        if (done) {
            return;
        }
        g_usleep(10 * 1000);
    }
}

/*
 * Save the state of @src, at @now, and load it into @dst, which has been
 * started with "-incoming defer". The qtest clock does not go with it.
 */
static inline void move_machine(QTestState *src, QTestState *dst, int64_t now)
{
    g_autofree char *file = g_strdup_printf("%s/qtest-move-%d",
                                            g_get_tmp_dir(), getpid());
    g_autofree char *out = g_strdup_printf("exec:cat > %s", file);
    g_autofree char *in = g_strdup_printf("exec:cat %s", file);

    qtest_qmp_assert_success(src, "{ 'execute': 'migrate',"
                             "  'arguments': { 'uri': %s } }", out);
    move_machine_wait(src);
    qtest_qmp_assert_success(dst, "{ 'execute': 'migrate-incoming',"
                             "  'arguments': { 'uri': %s } }", in);
    move_machine_wait(dst);
    unlink(file);
    qtest_clock_set(dst, now);
}

#endif
