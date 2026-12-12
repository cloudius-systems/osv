/*
 * Copyright (C) 2013 Cloudius Systems, Ltd.
 *
 * This work is open source software, licensed under the terms of the
 * BSD license as described in the LICENSE file in the top-level directory.
 */

#include "pipe_buffer.hh"
#include <osv/fork_arena.hh>
#include <osv/kernel_config_fork.h>

#include <fs/fs.hh>
#include <osv/fcntl.h>
#include <libc/libc.hh>

#include <fcntl.h>
#include <unistd.h>
#include <sys/poll.h>
#include <sys/stat.h>

struct pipe_writer {
    pipe_buffer_ref buf;
    pipe_writer(pipe_buffer *b) : buf(b) { }
    ~pipe_writer() { buf->detach_sender(); }
};

struct pipe_reader {
    pipe_buffer_ref buf;
    pipe_reader(pipe_buffer *b) : buf(b) { }
    ~pipe_reader() { buf->detach_receiver(); }
};

class pipe_file final : public special_file {
public:
    explicit pipe_file(std::unique_ptr<pipe_reader>&& s);
    explicit pipe_file(std::unique_ptr<pipe_writer>&& s);
    virtual int read(uio* data, int flags) override;
    virtual int write(uio* data, int flags) override;
    virtual int poll(int events) override;
    virtual int stat(struct stat* s) override;
    virtual int close() override;
private:
    pipe_writer* writer = nullptr;
    pipe_reader* reader = nullptr;
};

pipe_file::pipe_file(std::unique_ptr<pipe_writer>&& s)
    : special_file(FWRITE, DTYPE_UNSPEC)
    , writer(s.release())
{
    writer->buf->attach_sender(this);
}

pipe_file::pipe_file(std::unique_ptr<pipe_reader>&& s)
    : special_file(FREAD, DTYPE_UNSPEC)
    , reader(s.release())
{
    reader->buf->attach_receiver(this);
}

int pipe_file::read(uio *data, int flags)
{
    return reader->buf->read(data, is_nonblock(this));
}

int pipe_file::write(uio *data, int flags)
{
    return writer->buf->write(data, is_nonblock(this));
}

int pipe_file::poll(int events)
{
    // One end of the pipe is read-only, the other write-only:
    if (f_flags & FWRITE) {
        return writer->buf->write_events() & events;
    } else {
        return reader->buf->read_events() & events;
    }
}

int pipe_file::stat(struct stat* s)
{
    special_file::stat(s);
    // A FIFO owned by its creator. Both ends report the same inode number,
    // as on Linux: that of the pipe they share.
    s->st_mode = S_IFIFO | S_IRUSR | S_IWUSR;
    s->st_uid = getuid();
    s->st_gid = getgid();
    pipe_buffer* buf = (f_flags & FWRITE) ? writer->buf.get() : reader->buf.get();
    s->st_ino = reinterpret_cast<uintptr_t>(buf);
    return 0;
}

int pipe_file::close()
{
    if (f_flags & FWRITE) {
        delete writer;
        writer = nullptr;
    } else {
        delete reader;
        reader = nullptr;
    }
    return 0;
}

OSV_LIBC_API
int pipe2(int pipefd[2], int flags) {
    if (flags & ~(O_NONBLOCK | O_CLOEXEC)) {
        return libc_error(EINVAL);
    }

#if CONF_fork
    // Allocate the pipe_buffer + pipe_file on the identity kernel heap so the
    // self-pipe backing a PostgreSQL latch is coherent across every fork
    // address space: a cross-backend SetLatch delivers SIGURG whose handler
    // writes the self-pipe from another AS, and the waiting backend polls the
    // same pipe.  Same rule as the epoll_file / struct file containers.
    fork_arena::kernel_heap_scope _pipe_kh;
#endif
    auto b = new pipe_buffer;
    std::unique_ptr<pipe_reader> s1{new pipe_reader(b)};
    std::unique_ptr<pipe_writer> s2{new pipe_writer(b)};
    try {
        fileref f1 = make_file<pipe_file>(move(s1));
        fileref f2 = make_file<pipe_file>(move(s2));
        fdesc fd1(f1);
        fdesc fd2(f2);

#if CONF_fork
        // execve() in a fork process closes the numbers with the flag.
        if (flags & O_CLOEXEC) {
            f1->f_flags |= O_CLOEXEC;
            f2->f_flags |= O_CLOEXEC;
        }
#else
        // O_CLOEXEC ignored by now
#endif
        if (flags & O_NONBLOCK) {
            f1->f_flags |= FNONBLOCK;
            f2->f_flags |= FNONBLOCK;
        }

        // all went well, user owns descriptors now
        pipefd[0] = fd1.release();
        pipefd[1] = fd2.release();
        return 0;
    } catch (int error) {
        return libc_error(error);
    }
}

OSV_LIBC_API
int pipe(int pipefd[2])
{
    return pipe2(pipefd, 0);
}
