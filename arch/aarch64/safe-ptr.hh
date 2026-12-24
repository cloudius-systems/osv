/*
 * Copyright (C) 2014 Huawei Technologies Duesseldorf GmbH
 *
 * This work is open source software, licensed under the terms of the
 * BSD license as described in the LICENSE file in the top-level directory.
 */

#ifndef SAFE_PTR_HH_
#define SAFE_PTR_HH_

#include <osv/compiler.h>

// One load of exactly sizeof(T) bytes from *potentially_bad_ptr into reg,
// with insn and the register width (operand modifier w or x) chosen for
// sizeof(T).  If the load faults, the fault fixup clears ok and resumes
// after it, so ok keeps the 1 it started with only if the load succeeded.
#define SAFE_LOAD_ASM(insn, width)                                        \
    asm ("1: " insn " %" width "[reg], %[ptr] \n"                          \
         "2: \n"                                                          \
         ".pushsection .text.fixup, \"ax\" \n"                            \
         "3: \n"                                                          \
         "mov %w[ok], #0 \n"                                              \
         "b 2b \n"                                                        \
         ".popsection \n"                                                 \
         ".pushsection .fixup, \"aw\" \n"                                 \
         ".quad 1b, 3b \n"                                                \
         ".popsection\n"                                                  \
         : [reg]"=r"(reg), [ok]"+r"(ok)                                   \
         : [ptr]"Q"(*potentially_bad_ptr))

// One store of exactly sizeof(T) bytes from reg to *potentially_bad_ptr.
// If the store faults, the fault fixup resumes at the fail label.
#define SAFE_STORE_ASM(insn, width)                                       \
    asm goto ("1: " insn " %" width "[reg], %[ptr] \n"                     \
              ".pushsection .fixup, \"aw\" \n"                            \
              ".quad 1b, %l[fail] \n"                                     \
              ".popsection\n"                                             \
              :                                                           \
              : [reg]"r"(reg), [ptr]"Q"(*potentially_bad_ptr)             \
              : "memory"                                                  \
              : fail)

template <typename T>
static inline bool
safe_load(const T* potentially_bad_ptr, T& data)
{
    static_assert(sizeof(T) == 1 || sizeof(T) == 2 || sizeof(T) == 4 || sizeof(T) == 8,
                  "safe_load() moves 1, 2, 4 or 8 bytes");
    unsigned long long reg;
    unsigned char ok = 1;
    switch (sizeof(T)) {
    case 1:
        SAFE_LOAD_ASM("ldrb", "w");
        break;
    case 2:
        SAFE_LOAD_ASM("ldrh", "w");
        break;
    case 4:
        SAFE_LOAD_ASM("ldr", "w");
        break;
    default:
        SAFE_LOAD_ASM("ldr", "x");
        break;
    }
    if (ok) {
        __builtin_memcpy(&data, &reg, sizeof(T));
    }
    return ok;
}

template <typename T>
static inline bool
safe_store(const T* potentially_bad_ptr, const T& data)
{
    static_assert(sizeof(T) == 1 || sizeof(T) == 2 || sizeof(T) == 4 || sizeof(T) == 8,
                  "safe_store() moves 1, 2, 4 or 8 bytes");
    unsigned long long reg = 0;
    __builtin_memcpy(&reg, &data, sizeof(T));
    switch (sizeof(T)) {
    case 1:
        SAFE_STORE_ASM("strb", "w");
        break;
    case 2:
        SAFE_STORE_ASM("strh", "w");
        break;
    case 4:
        SAFE_STORE_ASM("str", "w");
        break;
    default:
        SAFE_STORE_ASM("str", "x");
        break;
    }
    return true;
fail: ATTR_COLD_LABEL;
    return false;
}

#undef SAFE_LOAD_ASM
#undef SAFE_STORE_ASM

#endif /* SAFE_PTR_HH_ */
