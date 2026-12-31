/*
 * Copyright (C) 2026 Greg Burd
 *
 * This work is open source software, licensed under the terms of the
 * BSD license as described in the LICENSE file in the top-level directory.
 */

// Fail an assertion whose text is in a page that isn't mapped, so that the
// kernel takes a page fault when it reads the text for its message.  This
// always aborts the guest.  scripts/tests/test_abort.py boots it, and checks
// that the message is printed and that the guest powers off.

#include <assert.h>
#include <stdio.h>
#include <sys/mman.h>

#define PAGE 4096

// The text has the middle one of three pages to itself, and nothing reads it
// before the kernel does.
struct padded_text {
    char before[PAGE];
    char text[PAGE];
    char after[PAGE];
};
extern const struct padded_text padded __attribute__((aligned(PAGE)));
const struct padded_text padded = {
    "before", "this text is alone in its page", "after"
};

int main()
{
    // The ELF loader may have mapped the page already, so unmap it.  mincore()
    // doesn't map it again.
    madvise((void *)padded.text, PAGE, MADV_DONTNEED);
    unsigned char mapped = 1;
    if (mincore((void *)padded.text, PAGE, &mapped) != 0 || mapped) {
        printf("FAIL: the text's page is already mapped, or mincore() failed\n");
        return 1;
    }
    __assert_fail(padded.text, __FILE__, __LINE__, __func__);
}
