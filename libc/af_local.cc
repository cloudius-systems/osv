/*
 * Copyright (C) 2013 Cloudius Systems, Ltd.
 *
 * This work is open source software, licensed under the terms of the
 * BSD license as described in the LICENSE file in the top-level directory.
 */

#include "af_local.h"
#include "pipe_buffer.hh"

#include <fs/fs.hh>
#include <osv/socket.hh>
#include <osv/fcntl.h>
#include <libc/libc.hh>

#include <fcntl.h>
#include <sys/socket.h>
#include <sys/poll.h>
#include <utility>
#include <algorithm>
#include <cstring>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <osv/stubbing.hh>

using namespace std;

struct af_local final : public special_file {
    af_local(const pipe_buffer_ref& s, const pipe_buffer_ref& r)
            : special_file(FREAD|FWRITE, DTYPE_UNSPEC), send(s), receive(r) { init(); }
    af_local(pipe_buffer_ref&& s, pipe_buffer_ref&& r)
            : special_file(FREAD|FWRITE, DTYPE_UNSPEC), send(std::move(s)), receive(std::move(r)) { init(); }
    void init();
    virtual int ioctl(u_long com, void *data) override;
    virtual int read(uio* data, int flags) override;
    virtual int write(uio* data, int flags) override;
    virtual int poll(int events) override;
    virtual int stat(struct stat* s) override;
    virtual int close() override;

    pipe_buffer_ref send;
    pipe_buffer_ref receive;
};

int af_local::ioctl(u_long cmd, void *data)
{
    int error = ENOTTY;
    switch (cmd) {
    case FIONBIO:
        {
            SCOPE_LOCK(f_lock);
            if (*(int *)data)
                f_flags |= FNONBLOCK;
            else
                f_flags &= ~FNONBLOCK;
        }
        error = 0;
        break;
    case FIOASYNC:
        WARN_ONCE("af_local::ioctl(FIOASYNC) stubbed\n");
        error = 0;
        break;
    }

    return error;
}

void af_local::init()
{
    send->attach_sender(this);
    send->set_no_receiver_event(POLLRDHUP);
    receive->attach_receiver(this);
}

int af_local::read(uio* data, int flags)
{
    return receive->read(data, is_nonblock(this));
}

int af_local::write(uio* data, int flags)
{
    return send->write(data, is_nonblock(this));
}

int af_local::poll(int events)
{
    return (receive->read_events() | send->write_events()) & events;
}

int af_local::stat(struct stat* s)
{
    special_file::stat(s);
    // A socket owned by its creator, with mode 0777 and an inode number of
    // its own, as on Linux.
    s->st_mode = S_IFSOCK | S_IRWXU | S_IRWXG | S_IRWXO;
    s->st_uid = getuid();
    s->st_gid = getgid();
    s->st_ino = reinterpret_cast<uintptr_t>(this);
    return 0;
}

int af_local::close()
{
    if (send) {
        send->detach_sender();
    }
    if (receive) {
        receive->detach_receiver();
    }
    send.reset();
    receive.reset();
    return 0;
}

int socketpair_af_local(int type, int proto, int sv[2])
{
    int flags = type & (SOCK_NONBLOCK | SOCK_CLOEXEC);
    int base_type = type & ~(SOCK_NONBLOCK | SOCK_CLOEXEC);
    assert(base_type == SOCK_STREAM);
    assert(proto == 0);
    pipe_buffer_ref b1{new pipe_buffer};
    pipe_buffer_ref b2{new pipe_buffer};
    try {
        fileref f1 = make_file<af_local>(b1, b2);
        fileref f2 = make_file<af_local>(std::move(b2), std::move(b1));
        if (flags & SOCK_NONBLOCK) {
            FD_LOCK(f1.get());
            f1->f_flags |= FNONBLOCK;
            FD_UNLOCK(f1.get());
            FD_LOCK(f2.get());
            f2->f_flags |= FNONBLOCK;
            FD_UNLOCK(f2.get());
        }
        fdesc fd1(f1);
        fdesc fd2(f2);
        // SOCK_CLOEXEC is a no-op in OSv (no fork/exec)
        // all went well, user owns descriptors now
        sv[0] = fd1.release();
        sv[1] = fd2.release();
        return 0;
    } catch (int error) {
        return libc_error(error);
    }
}

// Make a uio over @msg's iovecs for pipe_buffer, which only reads the
// iovecs themselves, or fail with the errno Linux gives for a bad msghdr.
static int msg_uio(const struct msghdr* msg, uio_rw rw, uio* u)
{
    if ((unsigned)msg->msg_iovlen > UIO_MAXIOV) {
        return EMSGSIZE;
    }
    ssize_t total = 0;
    for (int i = 0; i < (int)msg->msg_iovlen; i++) {
        if (msg->msg_iov[i].iov_len > (size_t)(IOSIZE_MAX - total)) {
            return EINVAL;
        }
        total += msg->msg_iov[i].iov_len;
    }
    u->uio_iov = msg->msg_iov;
    u->uio_iovcnt = msg->msg_iovlen;
    u->uio_offset = 0;
    u->uio_resid = total;
    u->uio_rw = rw;
    return 0;
}

// Most files one SCM_RIGHTS message may pass, as on Linux (SCM_MAX_FD).
static constexpr size_t max_passed_files = 253;

// Collect the files of the SCM_RIGHTS messages of a sendmsg() into *@files.
// A malformed control message, or more than max_passed_files files, fails
// with EINVAL and a closed descriptor with EBADF, as on Linux; any other
// control message (SCM_CREDENTIALS among them) with EOPNOTSUPP, since none
// is carried.  A buffer too short for one header holds none.
static int take_rights(const struct msghdr* msg, pipe_buffer::rights* files)
{
    const char* base = static_cast<const char*>(msg->msg_control);
    size_t len = msg->msg_controllen;
    if (!base || len < sizeof(struct cmsghdr)) {
        return 0;
    }
    // The same walk as Linux's for_each_cmsghdr() and CMSG_OK().
    for (size_t off = 0; off + sizeof(struct cmsghdr) <= len; ) {
        auto c = reinterpret_cast<const struct cmsghdr*>(base + off);
        if (c->cmsg_len < sizeof(struct cmsghdr) || c->cmsg_len > len - off) {
            return EINVAL;
        }
        if (c->cmsg_level != SOL_SOCKET || c->cmsg_type != SCM_RIGHTS) {
            return EOPNOTSUPP;
        }
        size_t n = (c->cmsg_len - CMSG_LEN(0)) / sizeof(int);
        if (files->size() + n > max_passed_files) {
            return EINVAL;
        }
        for (size_t i = 0; i < n; i++) {
            int fd;
            memcpy(&fd, CMSG_DATA(c) + i * sizeof(int), sizeof(int));
            fileref f = fileref_from_fd(fd);
            if (!f) {
                return EBADF;
            }
            files->push_back(std::move(f));
        }
        off += CMSG_ALIGN(c->cmsg_len);
    }
    return 0;
}

// Give the files a recvmsg() received new descriptors, in one SCM_RIGHTS
// message in @msg's control buffer, as Linux's scm_detach_fds() does: as
// many as the buffer has room for, and MSG_CTRUNC if any did not fit or no
// descriptor was free.  The files that did not get one are released when
// @files goes.
static void give_rights(struct msghdr* msg, pipe_buffer::rights& files)
{
    size_t len = msg->msg_control ? msg->msg_controllen : 0;
    size_t room = len > CMSG_LEN(0) ? (len - CMSG_LEN(0)) / sizeof(int) : 0;
    auto c = static_cast<struct cmsghdr*>(msg->msg_control);
    msg->msg_controllen = 0;
    size_t given = 0;
    for (; given < std::min(room, files.size()); given++) {
        int fd;
        if (fdalloc(files[given].get(), &fd) != 0) {
            break;
        }
        memcpy(CMSG_DATA(c) + given * sizeof(int), &fd, sizeof(int));
    }
    if (given > 0) {
        // Clear the whole header first: our cmsg_len is 32 bits followed
        // by padding, but a program built against glibc reads a 64-bit
        // size_t there.
        memset(c, 0, sizeof(*c));
        c->cmsg_level = SOL_SOCKET;
        c->cmsg_type = SCM_RIGHTS;
        c->cmsg_len = CMSG_LEN(given * sizeof(int));
        msg->msg_controllen = std::min<size_t>(CMSG_SPACE(given * sizeof(int)), len);
    }
    if (given < files.size()) {
        msg->msg_flags |= MSG_CTRUNC;
    }
}

// The af_local end that @fd names, held in *@fr, or ENOTSOCK if @fd is open
// but not an af_local file (the caller then tries the BSD sockets).
static int af_local_from_fd(int fd, fileref* fr, af_local** f)
{
    *fr = fileref_from_fd(fd);
    if (!*fr) {
        return EBADF;
    }
    *f = dynamic_cast<af_local*>(fr->get());
    return *f ? 0 : ENOTSOCK;
}

int sendmsg_af_local(int fd, const struct msghdr* msg, int flags, ssize_t* bytes)
{
    fileref fr;
    af_local* f;
    int error = af_local_from_fd(fd, &fr, &f);
    if (error) {
        return error;
    }
    // A socketpair end is connected and has no other address.
    if (msg->msg_name && msg->msg_namelen) {
        return EISCONN;
    }
    if (flags & ~(MSG_DONTWAIT | MSG_NOSIGNAL | MSG_MORE)) {
        return EOPNOTSUPP;
    }
    pipe_buffer::rights files;
    if ((error = take_rights(msg, &files)) != 0) {
        return error;
    }
    if (!(f->f_flags & FWRITE)) {
        return EPIPE;
    }
    uio u;
    if ((error = msg_uio(msg, UIO_WRITE, &u)) != 0) {
        return error;
    }
    ssize_t total = u.uio_resid;
    // Note that a sendmsg() with files and no data sends nothing, as on
    // Linux for a stream socket.
    error = f->send->write(&u, is_nonblock(f) || (flags & MSG_DONTWAIT), files);
    if (error && u.uio_resid == total) {
        return error;
    }
    *bytes = total - u.uio_resid;
    return 0;
}

int recvmsg_af_local(int fd, struct msghdr* msg, int flags, ssize_t* bytes)
{
    fileref fr;
    af_local* f;
    int error = af_local_from_fd(fd, &fr, &f);
    if (error) {
        return error;
    }
    // MSG_CMSG_CLOEXEC is accepted and not applied: close-on-exec is a flag
    // of the struct file, which the received descriptor shares with the
    // sender's, and OSv has no exec() that would honour it.
    if (flags & ~(MSG_DONTWAIT | MSG_CMSG_CLOEXEC)) {
        return EOPNOTSUPP;
    }
    uio u;
    if ((error = msg_uio(msg, UIO_READ, &u)) != 0) {
        return error;
    }
    ssize_t total = u.uio_resid;
    pipe_buffer::rights files;
    // Note that a read of zero bytes returns at once, so a recvmsg() with no
    // iovec space receives no file; Linux delivers the files queued with the
    // next bytes even then.
    if (f->f_flags & FREAD) {
        error = f->receive->read(&u, is_nonblock(f) || (flags & MSG_DONTWAIT), &files);
        if (error) {
            return error;
        }
    }
    *bytes = total - u.uio_resid;
    msg->msg_namelen = 0;
    msg->msg_flags = 0;
    if (files.empty()) {
        msg->msg_controllen = 0;
    } else {
        give_rights(msg, files);
    }
    return 0;
}

int shutdown_af_local(int fd, int how) {
    fileref fr(fileref_from_fd(fd));
    if (!fr) {
        return EBADF;
    }
    auto f = dynamic_cast<af_local*>(fr.get());
    if (!f) {
        return ENOTSOCK;
    }
    switch (how) {
    case SHUT_RD:
        f->receive->detach_receiver();
        FD_LOCK(f);
        f->f_flags &= ~FREAD;
        FD_UNLOCK(f);
        break;
    case SHUT_WR:
        f->send->detach_sender();
        FD_LOCK(f);
        f->f_flags &= ~FWRITE;
        FD_UNLOCK(f);
        break;
    case SHUT_RDWR:
        f->receive->detach_receiver();
        f->send->detach_sender();
        FD_LOCK(f);
        f->f_flags &= ~(FREAD|FWRITE);
        FD_UNLOCK(f);
        break;
    default:
        return EINVAL;
    }
    return 0;
}
