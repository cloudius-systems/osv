/*
 * Copyright (C) 2026 Yutaka Matsubara
 *
 * This work is open source software, licensed under the terms of the
 * BSD license as described in the LICENSE file in the top-level directory.
 */

// clearenv() must not free the environment strings, as in glibc: OSv runs
// glibc-built programs, and some keep pointers to the strings across
// clearenv() and then read and write them (Redis's setproctitle.c keeps a
// shallow copy of environ and rebuilds the environment from it).  Musl's
// clearenv() frees the strings that its setenv() allocated, which turned that
// into a use-after-free (issue #1731).
//
// The loader puts OSV_* into the environment with setenv() before main(), and
// the test adds one more with setenv().  After clearenv() every string must
// keep its contents, and none of their addresses may come back from malloc().

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

extern char **environ;

static int tests, failures;

static void report(bool ok, const char *what)
{
    tests++;
    if (!ok) {
        failures++;
    }
    printf("%s: %s\n", ok ? "PASS" : "FAIL", what);
}

int main()
{
    if (setenv("TST_CLEARENV", "set-by-setenv", 1) != 0) {
        report(false, "setenv(TST_CLEARENV)");
        return 1;
    }

    struct saved {
        char *addr;
        std::string text;
    };
    std::vector<saved> env;
    bool have_osv = false, have_ours = false;
    for (char **e = environ; e && *e; e++) {
        env.push_back({*e, *e});
        have_osv |= strncmp(*e, "OSV_", 4) == 0;
        have_ours |= strncmp(*e, "TST_CLEARENV=", 13) == 0;
    }
    report(have_osv, "the loader set OSV_* with setenv()");
    report(have_ours, "TST_CLEARENV is in environ");

    report(clearenv() == 0, "clearenv() returns 0");
    report(environ == nullptr || *environ == nullptr, "environ is empty after clearenv()");
    report(getenv("TST_CLEARENV") == nullptr, "getenv() no longer finds TST_CLEARENV");

    // Read through the old pointers, as Redis does.  This is valid only if
    // clearenv() kept the strings, which is what the test checks.
    int changed = 0;
    for (auto &s : env) {
        if (s.text != s.addr) {
            printf("  changed after clearenv(): %s\n", s.text.c_str());
            changed++;
        }
    }
    report(changed == 0, "environment strings keep their contents after clearenv()");

    // A freed string would be handed out again by malloc() of the same size.
    std::vector<void *> blocks;
    int reused = 0;
    for (int round = 0; round < 4; round++) {
        for (auto &s : env) {
            void *p = malloc(s.text.size() + 1);
            blocks.push_back(p);
            for (auto &t : env) {
                if (p == t.addr) {
                    printf("  malloc() returned the old string of %s\n", t.text.c_str());
                    reused++;
                }
            }
        }
    }
    for (void *p : blocks) {
        free(p);
    }
    report(reused == 0, "malloc() does not reuse the environment strings");

    printf("SUMMARY: %d tests, %d failures\n", tests, failures);
    return failures == 0 ? 0 : 1;
}
