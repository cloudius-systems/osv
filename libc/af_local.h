/*
 * Copyright (C) 2013 Cloudius Systems, Ltd.
 *
 * This work is open source software, licensed under the terms of the
 * BSD license as described in the LICENSE file in the top-level directory.
 */

#ifndef AF_LOCAL_H_
#define AF_LOCAL_H_

#include <sys/types.h>

#ifdef __cplusplus
extern "C" {
#endif

int socketpair_af_local(int type, int proto, int sv[2]);

int shutdown_af_local(int fd, int how);

struct msghdr;
/*
 * sendmsg() and recvmsg() on a socketpair(AF_LOCAL) end.  Return an errno,
 * or 0 with the byte count in *bytes; ENOTSOCK when fd is not such an end.
 */
int sendmsg_af_local(int fd, const struct msghdr *msg, int flags, ssize_t *bytes);
int recvmsg_af_local(int fd, struct msghdr *msg, int flags, ssize_t *bytes);

#ifdef __cplusplus
}
#endif

#endif /* AF_LOCAL_H_ */
