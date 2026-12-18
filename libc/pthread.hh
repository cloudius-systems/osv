/*
 * Copyright (C) 2015 Cloudius Systems, Ltd.
 *
 * This work is open source software, licensed under the terms of the
 * BSD license as described in the LICENSE file in the top-level directory.
 */

#ifndef PTHREAD_HH_
#define PTHREAD_HH_

#ifdef __cplusplus
extern "C" {
#endif

#ifdef __cplusplus
}

namespace pthread_private {
void run_tsd_dtors();
// Forget the fork handlers registered by an object that occupied [start, end).
void forget_atfork(const void *start, const void *end);
}
#endif

#endif /* PTHREAD_HH_ */
