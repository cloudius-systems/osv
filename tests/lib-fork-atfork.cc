/*
 * Copyright (C) 2026 Greg Burd
 *
 * This work is open source software, licensed under the terms of the
 * BSD license as described in the LICENSE file in the top-level directory.
 */

// A library that registers a fork prepare handler when it is loaded, for
// tst-fork.  pthread_atfork() here is glibc's libc_nonshared.a copy, linked
// into this library, so the registration carries this library's __dso_handle.

#include <pthread.h>

extern "C" {
int fork_atfork_prepare_calls;
}

static void prepare()
{
    fork_atfork_prepare_calls++;
}

__attribute__((constructor))
static void register_handler()
{
    pthread_atfork(prepare, nullptr, nullptr);
}
