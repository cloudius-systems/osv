/*
 * Copyright (C) 2017 ScyllaDB, Ltd.
 *
 * This work is open source software, licensed under the terms of the
 * BSD license as described in the LICENSE file in the top-level directory.
 */

// This test works on both Linux and OSv.
// To compile on Linux, use: c++ -std=c++11 tests/tst-feexcept.cc

#include <fenv.h>
#ifdef __OSV__
#include <__fenv.h>
#endif
#include <signal.h>
#include <assert.h>
#include <setjmp.h>
#include <string.h>
#include <math.h>

#include <iostream>

static int tests = 0, fails = 0;

#define expect(actual, expected) do_expect(actual, expected, #actual, #expected, __FILE__, __LINE__)
template<typename T>
bool do_expect(T actual, T expected, const char *actuals, const char *expecteds, const char *file, int line)
{
    ++tests;
    if (actual != expected) {
        fails++;
        std::cout << "FAIL: " << file << ":" << line << ": For " << actuals <<
                ", expected " << expecteds << ", saw " << actual << ".\n";
        return false;
    }
    return true;
}

#define expect_errno(call, experrno) ( \
        do_expect(call, -1, #call, "-1", __FILE__, __LINE__) && \
        do_expect(errno, experrno, #call " errno",  #experrno, __FILE__, __LINE__) )

#ifndef __OSV__
extern "C" int __sigsetjmp(sigjmp_buf env, int savemask);
#define sigsetjmp(env, savemask) __sigsetjmp (env, savemask)
#endif

thread_local sigjmp_buf env;
template<typename Func>
bool sig_check(Func f, int sig) {
    // save_except works around a bug in Linux glibc
    // (https://sourceware.org/bugzilla/show_bug.cgi?id=21035) where
    // longjmp resets the FPU exception mask. So if we want it to  survive
    // the longjmp in this test, we unfortunately need to save it ourselves
    int save_except = fegetexcept();
    if (sigsetjmp(env, 1)) {
        // got the signal (and automatically restored handler)
        fedisableexcept(FE_ALL_EXCEPT);
        feenableexcept(save_except);
        return true;
    }
    struct sigaction sa;
    sa.sa_flags = SA_RESETHAND;
    sigemptyset(&sa.sa_mask);
    sa.sa_handler = [] (int) {
        siglongjmp(env, 1);
    };
    assert(sigaction(sig, &sa, NULL) == 0);
    f();
    sa.sa_handler = SIG_DFL;
    assert(sigaction(sig, &sa, NULL) == 0);
    fedisableexcept(FE_ALL_EXCEPT);
    feenableexcept(save_except);
    return false;
}

#ifdef __x86_64__
// divide_by_zero() divides by zero at the instruction labeled
// divide_by_zero_insn, so a test can check the address SIGFPE reports.
extern "C" void divide_by_zero();
extern "C" char divide_by_zero_insn[];
asm(".pushsection .text\n"
    ".globl divide_by_zero\n"
    ".type divide_by_zero, @function\n"
    "divide_by_zero:\n"
    "    movl $1, %eax\n"
    "    xorl %edx, %edx\n"
    "    xorl %ecx, %ecx\n"
    ".globl divide_by_zero_insn\n"
    "divide_by_zero_insn:\n"
    "    divl %ecx\n"
    "    ret\n"
    ".size divide_by_zero, . - divide_by_zero\n"
    ".popsection\n");

static siginfo_t fpe_info;

// Check that the siginfo of the SIGFPE of an integer division by zero is
// complete: si_code FPE_INTDIV, si_addr the address of the dividing
// instruction, and si_errno 0.
static void test_intdiv_siginfo()
{
    struct sigaction sa = {}, old;
    sa.sa_flags = SA_SIGINFO;
    sigemptyset(&sa.sa_mask);
    sa.sa_sigaction = [] (int, siginfo_t *si, void *) {
        fpe_info = *si;
        siglongjmp(env, 1);
    };
    assert(sigaction(SIGFPE, &sa, &old) == 0);
    memset(&fpe_info, 0, sizeof(fpe_info));
    bool faulted = sigsetjmp(env, 1);
    if (!faulted) {
        divide_by_zero();
    }
    assert(sigaction(SIGFPE, &old, NULL) == 0);
    expect(faulted, true);
    expect(fpe_info.si_signo, SIGFPE);
    expect(fpe_info.si_code, (int)FPE_INTDIV);
    expect(fpe_info.si_addr, (void*)divide_by_zero_insn);
    expect(fpe_info.si_errno, 0);
}
#endif

int zero_i() {
    return 0;
}
double zero_d() {
    return 0.0;
}

int main(int argc, char **argv)
{
    // Test that fegetexcept() does not return a negative number
    expect(fegetexcept() >= 0, true);

#ifdef __x86_64__
    // Test that *integer* division by zero generates, ironically, a SIGFPE.
    // Starting with Gcc 12, division by zero in C no longer generates a
    // SIGFPE and just returns 0. So to check this we need to use assembly
    // directly.
    //expect(sig_check([] { printf("%d\n", 1 / zero_i()); }, SIGFPE), true);
    expect(sig_check([] { asm("movl $1,%eax; movl $0,%ebx; movl $0, %edx; divl %ebx;"); }, SIGFPE), true);
    test_intdiv_siginfo();
#endif

    // While, continuing the irony, by default a floating-point division by
    // zero does NOT generate a SIGFPE signal, but rather inf or nan:
    expect(sig_check([] { expect(isinf(1 / zero_d()), true); }, SIGFPE), false);
    expect(sig_check([] { expect(isnan(0.0 / zero_d()), true); }, SIGFPE), false);

    // Using feenableexcept, we can cause a division by zero to cause a
    // SIGFPE even for floating point.
    // First, let's test the FE_DIVBYZERO flag, which applies to division
    // of a non-zero by zero (which would generate an inf without this flag)
    int old = feenableexcept(FE_DIVBYZERO);
    expect(old & FE_DIVBYZERO, 0);
    expect(fegetexcept() & FE_DIVBYZERO, FE_DIVBYZERO);
    expect(sig_check([] { expect(isinf(1 / zero_d()), true); }, SIGFPE), true);
    // 0/0 isn't considered a "divide by zero" (inf) but rather an
    // "invalid operation" (nan) so FE_DIVBYZERO won't catch it. but
    // FE_INVALID would.
    expect(sig_check([] { expect(isnan(0.0 / zero_d()), true); }, SIGFPE), false);
    feenableexcept(FE_INVALID);
    expect(sig_check([] { expect(isnan(0.0 / zero_d()), true); }, SIGFPE), true);
    // enabling a bit doesn't clear the previous bit we've set
    expect(fegetexcept() & (FE_DIVBYZERO | FE_INVALID), (FE_DIVBYZERO | FE_INVALID));
    expect(sig_check([] { expect(isinf(1 / zero_d()), true); }, SIGFPE), true);

    std::cout << "SUMMARY: " << tests << " tests, " << fails << " failures\n";
    return fails == 0 ? 0 : 1;
}
