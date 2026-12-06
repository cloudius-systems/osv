/*
 * Copyright (C) 2026 Greg Burd
 *
 * This work is open source software, licensed under the terms of the
 * BSD license as described in the LICENSE file in the top-level directory.
 */

// A library for tst-namespace-reuse.  It is linked without the standard
// libraries, so it has no DT_NEEDED entry and nothing but the program it is
// loaded in refers to it.

extern "C" {

// Called, if set, when the library is unloaded.
void (*namespace_reuse_fini_hook)();

// Called through the PLT, so that the first call resolves the symbol through
// the library's program.
__attribute__((noinline)) int namespace_reuse_mul(int x, int y)
{
    return x * y;
}

int namespace_reuse_square(int x)
{
    return namespace_reuse_mul(x, x);
}

}

__attribute__((destructor))
static void run_fini_hook()
{
    if (namespace_reuse_fini_hook) {
        namespace_reuse_fini_hook();
    }
}
