/*
 * Copyright (C) 2013 Cloudius Systems, Ltd.
 *
 * This work is open source software, licensed under the terms of the
 * BSD license as described in the LICENSE file in the top-level directory.
 */

// Implement a pipe-like buffer, used for implementing both Posix-like pipes
// and bidirectional pipes (unix-domain stream socketpair).

#include "pipe_buffer.hh"

#include <osv/poll.h>
#include <osv/fork_arena.hh>

#if CONF_fork
// The queue's blocks are shared by every process that holds the pipe, so they
// must be identity memory whichever process's thread grows or frees them.
#define PIPE_KH() fork_arena::kernel_heap_scope _pipe_kh
#else
#define PIPE_KH() do {} while (0)
#endif

#include <algorithm>

void pipe_buffer::detach_sender()
{
    std::lock_guard<mutex> guard(mtx);
    if (sender) {
        sender = nullptr;
        if (receiver)
            poll_wake(receiver, POLLHUP);
        may_read.wake_all();
    }
}

void pipe_buffer::detach_receiver()
{
    // Files nobody will receive now are released after mtx is dropped:
    // closing a passed file can detach another pipe_buffer, or this one if
    // an end of this pair was passed over it.  A deque allocates even when
    // empty, and unread's blocks become the shared passed.
    PIPE_KH();
    std::deque<rights_record> unread;
    std::lock_guard<mutex> guard(mtx);
    if (receiver) {
        receiver = nullptr;
        if (sender)
            poll_wake(sender, no_receiver_event);
        may_write.wake_all();
        unread.swap(passed);
    }
}

void pipe_buffer::attach_sender(struct file *f)
{
    assert(sender == nullptr);
    sender = f;
}

void pipe_buffer::attach_receiver(struct file *f)
{
    assert(receiver == nullptr);
    receiver = f;
}

int pipe_buffer::read_events_unlocked()
{
    int ret = 0;
    ret |= !q.empty() ? POLLIN : 0;
    ret |= !sender ? POLLHUP : 0;
    return ret;
}

int pipe_buffer::write_events_unlocked()
{
    if (!receiver) {
        return no_receiver_event;
    }
    int ret = 0;
    ret |= q.size() < max_buf ? POLLOUT : 0;
    return ret;
}

int pipe_buffer::read_events()
{
    WITH_LOCK(mtx) {
        return read_events_unlocked();
    }
}

int pipe_buffer::write_events()
{
    WITH_LOCK(mtx) {
        return write_events_unlocked();
    }
}

// Copy at most @limit bytes from the pipe into the given iovec array, until
// the array is full or the queue is empty. Decrements uio->uio_resid and
// returns the number of bytes copied.
static size_t copy_to_uio(std::deque<char> &q, uio *uio, size_t limit)
{
    size_t copied = 0;
    for (int i = 0; i < uio->uio_iovcnt && !q.empty() && copied < limit; i++) {
        auto &iov = uio->uio_iov[i];
        size_t n = std::min<size_t>({q.size(), iov.iov_len, limit - copied});
        char* p = static_cast<char*>(iov.iov_base);
        std::copy(q.begin(), q.begin() + n, p);
        q.erase(q.begin(), q.begin() + n);
        uio->uio_resid -= n;
        copied += n;
    }
    return copied;
}

int pipe_buffer::read(uio* data, bool nonblock)
{
    return read(data, nonblock, nullptr);
}

int pipe_buffer::read(uio* data, bool nonblock, rights* files)
{
    if (!data->uio_resid) {
        return 0;
    }
    PIPE_KH();
    // The files of the bytes read; released after mtx is dropped when
    // nobody asked for them (see detach_receiver()).
    rights taken;
    std::unique_lock<mutex> lock(mtx);
    if (nonblock && q.empty()) {
        return sender ? EAGAIN : 0;
    }
    while (sender && q.empty()) {
        may_read.wait(&mtx);
    }
    if (q.empty()) {
        return 0;
    }
    // Passed files are a barrier, as on Linux (unix(7)): a read that
    // reaches the bytes they came with stops at the end of those bytes, and
    // the files go to the read that returns the first of them.
    size_t limit = q.size();
    if (!passed.empty() && passed.front().pos < read_pos + q.size()) {
        limit = passed.front().end - read_pos;
    }
    read_pos += copy_to_uio(q, data, limit);
    if (!passed.empty() && passed.front().pos < read_pos) {
        taken = std::move(passed.front().files);
        passed.pop_front();
    }
    if (files) {
        *files = std::move(taken);
    }
    if (write_events_unlocked() & POLLOUT)
        poll_wake(sender, (POLLOUT | POLLWRNORM));
    lock.unlock();
    may_write.wake_all();
    return 0;
}

// Copy from a certain iovec array into a pipe, starting at a given index
// and offset, until the buffer or the array ends. Decrements uio->uio_resid,
// and modifies ind and offset to where the copy stopped.
static void copy_from_uio(uio *uio, size_t *ind, size_t *offset,
        std::deque<char> &buf, size_t bufsize)
{
    int i = *ind;
    size_t off = *offset;

    while (i < uio->uio_iovcnt && buf.size() < bufsize) {
        auto &iov = uio->uio_iov[i];
        auto n = std::min(bufsize - buf.size(), iov.iov_len - off);
        char* p = static_cast<char*>(iov.iov_base) + off;
        std::copy(p, p + n, std::back_inserter(buf));
        uio->uio_resid -= n;
        off += n;
        if (off == iov.iov_len) {
            ++i;
            off = 0;
        }
    }

    *offset = off;
    *ind = i;
}

int pipe_buffer::write(uio* data, bool nonblock)
{
    return write(data, nonblock, rights());
}

int pipe_buffer::write(uio* data, bool nonblock, const rights& files)
{
    if (!data->uio_resid) {
        return 0;
    }
    PIPE_KH();
    WITH_LOCK(mtx) {
        // A write() smaller than PIPE_BUF (=4096 in Linux) will not be split
        // (i.e., will be "atomic"): For such a small write, we need to wait
        // until there's enough room for all it in the buffer.
        int needroom = data->uio_resid <= 4096 ? data->uio_resid : 1;
        if (nonblock) {
            if (!receiver) {
                // FIXME: If we don't generate a SIGPIPE here, at least assert
                // that the user did not install a SIGPIPE handler.
                return EPIPE;
            } else if (q.size() + needroom > max_buf) {
                return EAGAIN;
            }
        } else {
            while (receiver && q.size() + needroom > max_buf) {
                may_write.wait(&mtx);
            }
            if (!receiver) {
                return EPIPE;
            }
        }

        // A blocking write() to a pipe never returns with partial success -
        // it waits, possibly writing its output in parts and waiting multiple
        // times, until the whole given buffer is written.
        size_t ind = 0, offset = 0;
        bool files_queued = files.empty();
        while (data->uio_resid && receiver) {
            uint64_t start = read_pos + q.size();
            copy_from_uio(data, &ind, &offset, q, max_buf);
            // The files go with the bytes queued before the lock is first
            // dropped, which another writer's bytes cannot split.
            if (!files_queued) {
                passed.push_back(rights_record{start, read_pos + q.size(), files});
                files_queued = true;
            }
            if (data->uio_resid) {
                // The buffer is full but we still have more to send. Wake up
                // readers, and go to sleep ourselves.
                assert(q.size() == max_buf);
                poll_wake(receiver, (POLLIN | POLLRDNORM));
                may_read.wake_all();
                if (nonblock) {
                    return 0;
                }
                while (receiver && q.size() == max_buf) {
                    may_write.wait(&mtx);
                }
            }
        }
        if (read_events_unlocked() & POLLIN)
            poll_wake(receiver, (POLLIN | POLLRDNORM));
    }
    may_read.wake_all();
    return 0;
}
