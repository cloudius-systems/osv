/*
 * Copyright (C) 2026 Greg Burd
 *
 * This work is open source software, licensed under the terms of the
 * BSD license as described in the LICENSE file in the top-level directory.
 */

// Test that a shared object built by OSv's main Makefile (libtls_osv.so, see
// libtls_osv.c) gets its own TLS block: its code must see the same
// thread-local variables as this test, which reaches them through the
// dynamic linker, and the same kernel thread-local variables as the kernel,
// and each thread must get its own copy, initialized from the object's TLS
// template.

#include <iostream>
#include <thread>
#include <errno.h>

static int tests = 0, fails = 0;

static void report(bool ok, std::string msg)
{
    ++tests;
    fails += !ok;
    std::cout << (ok ? "PASS" : "FAIL") << ": " << msg << "\n";
}

extern "C" {
extern __thread int tls_osv_var;
int *tls_osv_var_addr(void);
int *tls_osv_errno_addr(void);
int tls_osv_var_get(void);
int tls_osv_static_get(void);
void tls_osv_static_set(int v);
}

static void check_initial(std::string where)
{
    report(tls_osv_var_addr() == &tls_osv_var, "same address in library and test" + where);
    report(tls_osv_var_get() == 1234, "initial value seen by library" + where);
    report(tls_osv_var == 1234, "initial value seen by test" + where);
    report(tls_osv_static_get() == 5678, "initial value of static variable" + where);
    report(tls_osv_errno_addr() == &errno, "same kernel errno in library and kernel" + where);
}

int main(int argc, char** argv)
{
    check_initial("");
    tls_osv_var = 1;
    report(tls_osv_var_get() == 1, "library sees the test's write");
    tls_osv_static_set(2);
    report(tls_osv_static_get() == 2, "static variable keeps the library's write");

    std::thread t([] {
        check_initial(" in new thread");
        tls_osv_var = 3;
        tls_osv_static_set(4);
    });
    t.join();
    report(tls_osv_var_get() == 1, "new thread did not change this thread's variable");
    report(tls_osv_static_get() == 2, "new thread did not change this thread's static variable");

    std::cout << "SUMMARY: " << tests << " tests, " << fails << " failures\n";
    return fails == 0 ? 0 : 1;
}
