/*
 * Copyright (C) 2026 Greg Burd
 *
 * This work is open source software, licensed under the terms of the
 * BSD license as described in the LICENSE file in the top-level directory.
 */

// A shared object built by OSv's main Makefile, with the same rules as OSv's
// own shared objects (such as libzfs.so), and not by modules/tests.  Its code
// reaches its thread-local variables with whatever TLS model those rules
// choose; tst-tls-osv.cc checks that it sees the same variables as code
// outside it.

__thread int tls_osv_var = 1234;
static __thread int tls_osv_static = 5678;

int *tls_osv_var_addr(void)
{
    return &tls_osv_var;
}

// A thread-local variable of the kernel, which the kernel's own code reaches
// with the local-exec model.  This library reaches it with the dynamic model
// that OSv's rules give shared objects; with a local-exec model it would not
// link, since the linker refuses a local-exec access to another object's
// variable.
extern __thread int errno;

int *tls_osv_errno_addr(void)
{
    return &errno;
}

int tls_osv_var_get(void)
{
    return tls_osv_var;
}

int tls_osv_static_get(void)
{
    return tls_osv_static;
}

void tls_osv_static_set(int v)
{
    tls_osv_static = v;
}
