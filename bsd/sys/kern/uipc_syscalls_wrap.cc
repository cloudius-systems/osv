#include <stdint.h>
#include <fcntl.h>
#include <errno.h>
#include <assert.h>

#include <limits.h>
#include <string.h>
#include <bsd/uipc_syscalls.h>
#include <bsd/sys/compat/linux/linux.h>
#include <bsd/sys/compat/linux/linux_socket.h>
#include <osv/debug.h>
#include <osv/fork_arena.hh>
#include <osv/kernel_config_fork.h>
#include <osv/export.h>
#include "libc/af_local.h"

#include "libc/internal/libc.h"

#define sock_d(...)		tprintf_d("socket-api", __VA_ARGS__);

#if CONF_fork
// Pin every kernel allocation made while servicing a socket
// syscall onto the shared identity kernel heap (not the calling backend's
// COW fork arena), so sockets/PCBs/llentries/poll nodes are coherently
// mapped in AS0 (netisr/callout/poll_wake) and every other backend AS.
// Chasing each malloc site individually does not converge (socket, inpcb,
// inpcbport, lbgroup, poll_link, pollreq, llentry, callout node, ... all
// land in the arena); one scope at the syscall boundary covers them all.
#define NET_SYSCALL_KH fork_arena::kernel_heap_scope _net_sys_kh
#else
#define NET_SYSCALL_KH do {} while (0)
#endif

extern "C" OSV_LIBC_API
int socketpair(int domain, int type, int protocol, int sv[2])
{
	NET_SYSCALL_KH;
	int error;

	sock_d("socketpair(domain=%d, type=%d, protocol=%d)", domain, type,
		protocol);

	if (domain == AF_LOCAL)
		return socketpair_af_local(type, protocol, sv);

	error = linux_socketpair(domain, type, protocol, sv);
	if (error) {
		sock_d("socketpair() failed, errno=%d", error);
		errno = error;
		return -1;
	}

	return 0;
}

extern "C" OSV_LIBC_API
int getsockname(int sockfd, struct bsd_sockaddr *addr, socklen_t *addrlen)
{
	NET_SYSCALL_KH;
	int error;

	sock_d("getsockname(sockfd=%d, ...)", sockfd);

	error = linux_getsockname(sockfd, addr, addrlen);
	if (error) {
		sock_d("getsockname() failed, errno=%d", error);
		errno = error;
		return -1;
	}

	return 0;
}

extern "C" OSV_LIBC_API
int getpeername(int sockfd, struct bsd_sockaddr *addr, socklen_t *addrlen)
{
	NET_SYSCALL_KH;
	int error;

	sock_d("getpeername(sockfd=%d, ...)", sockfd);

	error = linux_getpeername(sockfd, addr, addrlen);
	if (error) {
		sock_d("getpeername() failed, errno=%d", error);
		errno = error;
		return -1;
	}

	return 0;
}

extern "C" OSV_LIBC_API
int accept4(int fd, struct bsd_sockaddr *__restrict addr, socklen_t *__restrict len, int flg)
{
	NET_SYSCALL_KH;
	int fd2, error;

	sock_d("accept4(fd=%d, ..., flg=%d)", fd, flg);

	error = linux_accept4(fd, addr, len, &fd2, flg);
	if (error) {
		sock_d("accept4() failed, errno=%d", error);
		errno = error;
		return -1;
	}

	return fd2;
}

extern "C" OSV_LIBC_API
int accept(int fd, struct bsd_sockaddr *__restrict addr, socklen_t *__restrict len)
{
	NET_SYSCALL_KH;
	int fd2, error;

	sock_d("accept(fd=%d, ...)", fd);

	error = linux_accept(fd, addr, len, &fd2);
	if (error) {
		sock_d("accept() failed, errno=%d", error);
		errno = error;
		return -1;
	}

	return fd2;
}

extern "C" OSV_LIBC_API
int bind(int fd, const struct bsd_sockaddr *addr, socklen_t len)
{
	NET_SYSCALL_KH;
	int error;

	sock_d("bind(fd=%d, ...)", fd);

	error = linux_bind(fd, (void *)addr, len);
	if (error) {
		sock_d("bind() failed, errno=%d", error);
		errno = error;
		return -1;
	}

	return 0;
}

extern "C" OSV_LIBC_API
int connect(int fd, const struct bsd_sockaddr *addr, socklen_t len)
{
	NET_SYSCALL_KH;
	int error;

	sock_d("connect(fd=%d, ...)", fd);

	error = linux_connect(fd, (void *)addr, len);
	if (error) {
		sock_d("connect() failed, errno=%d", error);
		errno = error;
		return -1;
	}

	return 0;
}

extern "C" OSV_LIBC_API
int listen(int fd, int backlog)
{
	NET_SYSCALL_KH;
	int error;

	sock_d("listen(fd=%d, backlog=%d)", fd, backlog);

	error = linux_listen(fd, backlog);
	if (error) {
		sock_d("listen() failed, errno=%d", error);
		errno = error;
		return -1;
	}

	return 0;
}

extern "C" OSV_LIBC_API
ssize_t recvfrom(int fd, void *__restrict buf, size_t len, int flags,
		struct bsd_sockaddr *__restrict addr, socklen_t *__restrict alen)
{
	NET_SYSCALL_KH;
	int error;
	ssize_t bytes;

	sock_d("recvfrom(fd=%d, buf=<uninit>, len=%d, flags=0x%x, ...)", fd,
		len, flags);

	error = linux_recvfrom(fd, (caddr_t)buf, len, flags, addr, alen, &bytes);
	if (error) {
		sock_d("recvfrom() failed, errno=%d", error);
		errno = error;
		return -1;
	}

	return bytes;
}

extern "C" OSV_LIBC_API
ssize_t recv(int fd, void *buf, size_t len, int flags)
{
	NET_SYSCALL_KH;
	int error;
	ssize_t bytes;

	sock_d("recv(fd=%d, buf=<uninit>, len=%d, flags=0x%x)", fd, len, flags);

	error = linux_recv(fd, (caddr_t)buf, len, flags, &bytes);
	if (error) {
		sock_d("recv() failed, errno=%d", error);
		errno = error;
		return -1;
	}

	return bytes;
}

/*
 * sendmsg() and recvmsg() take the Linux struct msghdr, whose counts are
 * size_t; af_local.cc takes the C library's, whose counts are int and
 * socklen_t.  Refuse counts that do not fit with the errors the network
 * socket path gives (linux_sendmsg(), linux_recvmsg()), then copy.
 */
static int to_af_local_msghdr(const struct l_msghdr *l, struct msghdr *m)
{
	if (l->msg_iovlen > UIO_MAXIOV)
		return EMSGSIZE;
	if (l->msg_controllen > INT_MAX)
		return ENOBUFS;
	memset(m, 0, sizeof(*m));
	m->msg_name = (void *)l->msg_name;
	m->msg_namelen = l->msg_namelen;
	m->msg_iov = (struct iovec *)l->msg_iov;
	m->msg_iovlen = l->msg_iovlen;
	m->msg_control = (void *)l->msg_control;
	m->msg_controllen = l->msg_controllen;
	return 0;
}

extern "C" OSV_LIBC_API
ssize_t recvmsg(int fd, struct l_msghdr *msg, int flags)
{
	NET_SYSCALL_KH;
	ssize_t bytes;
	int error;

	sock_d("recvmsg(fd=%d, msg=..., flags=0x%x)", fd, flags);

	// A socketpair(AF_LOCAL) end (af_local.cc), else a network socket.
	struct msghdr m;
	error = to_af_local_msghdr(msg, &m);
	if (!error) {
		error = recvmsg_af_local(fd, &m, flags, &bytes);
		if (!error) {
			msg->msg_namelen = m.msg_namelen;
			msg->msg_controllen = m.msg_controllen;
			msg->msg_flags = m.msg_flags;
		}
	}
	if (error == ENOTSOCK)
		error = linux_recvmsg(fd, msg, flags, &bytes);
	if (error) {
		sock_d("recvmsg() failed, errno=%d", error);
		errno = error;
		return -1;
	}

	return bytes;
}

extern "C" OSV_LIBC_API
ssize_t sendto(int fd, const void *buf, size_t len, int flags,
    const struct bsd_sockaddr *addr, socklen_t alen)
{
	NET_SYSCALL_KH;
	int error;
	ssize_t bytes;

	sock_d("sendto(fd=%d, buf=..., len=%d, flags=0x%x, ...", fd, len, flags);

	error = linux_sendto(fd, (caddr_t)buf, len, flags, (caddr_t)addr,
			   alen, &bytes);
	if (error) {
		sock_d("sendto() failed, errno=%d", error);
		errno = error;
		return -1;
	}

	return bytes;
}

extern "C" OSV_LIBC_API
ssize_t send(int fd, const void *buf, size_t len, int flags)
{
	NET_SYSCALL_KH;
	int error;
	ssize_t bytes;

	sock_d("send(fd=%d, buf=..., len=%d, flags=0x%x)", fd, len, flags)

	error = linux_send(fd, (caddr_t)buf, len, flags, &bytes);
	if (error) {
		sock_d("send() failed, errno=%d", error);
		errno = error;
		return -1;
	}

	return bytes;
}

extern "C" OSV_LIBC_API
ssize_t sendmsg(int fd, const struct l_msghdr *msg, int flags)
{
	NET_SYSCALL_KH;
	ssize_t bytes;
	int error;

	sock_d("sendmsg(fd=%d, msg=..., flags=0x%x)", fd, flags)

	// A socketpair(AF_LOCAL) end (af_local.cc), else a network socket.
	struct msghdr m;
	error = to_af_local_msghdr(msg, &m);
	if (!error)
		error = sendmsg_af_local(fd, &m, flags, &bytes);
	if (error == ENOTSOCK)
		error = linux_sendmsg(fd, (struct l_msghdr *)msg, flags, &bytes);
	if (error) {
		sock_d("sendmsg() failed, errno=%d", error);
		errno = error;
		return -1;
	}

	return bytes;
}

extern "C" OSV_LIBC_API
int getsockopt(int fd, int level, int optname, void *__restrict optval,
		socklen_t *__restrict optlen)
{
	NET_SYSCALL_KH;
	int error;

	sock_d("getsockopt(fd=%d, level=%d, optname=%d)", fd, level, optname);

	error = linux_getsockopt(fd, level, optname, optval, optlen);
	if (error) {
		sock_d("getsockopt() failed, errno=%d", error);
		errno = error;
		return -1;
	}

	return 0;
}

extern "C" OSV_LIBC_API
int setsockopt(int fd, int level, int optname, const void *optval, socklen_t optlen)
{
	NET_SYSCALL_KH;
	int error;

	sock_d("setsockopt(fd=%d, level=%d, optname=%d, (*(int)optval)=%d, optlen=%d)",
		fd, level, optname, *(int *)optval, optlen);

	error = linux_setsockopt(fd, level, optname, (caddr_t)optval, optlen);
	if (error) {
		sock_d("setsockopt() failed, errno=%d", error);
		errno = error;
		return -1;
	}

	return 0;
}

extern "C" OSV_LIBC_API
int shutdown(int fd, int how)
{
	NET_SYSCALL_KH;
	int error;

	sock_d("shutdown(fd=%d, how=%d)", fd, how);

	// Try first if it's a AF_LOCAL socket (af_local.cc), and if not
	// fall back to network sockets. TODO: do this more cleanly.
	error = shutdown_af_local(fd, how);
	if (error != ENOTSOCK) {
	    return error;
	}
	error = linux_shutdown(fd, how);
	if (error) {
		sock_d("shutdown() failed, errno=%d", error);
		errno = error;
		return -1;
	}

	return 0;
}

extern "C" OSV_LIBC_API
int socket(int domain, int type, int protocol)
{
	NET_SYSCALL_KH;
	int s, error;

	sock_d("socket(domain=%d, type=%d, protocol=%d)", domain, type, protocol);

	error = linux_socket(domain, type, protocol, &s);
	if (error) {
		sock_d("socket() failed, errno=%d", error);
		errno = error;
		return -1;
	}

	return s;
}
