/*
 * Copyright (C) 2013 Cloudius Systems, Ltd.
 *
 * This work is open source software, licensed under the terms of the
 * BSD license as described in the LICENSE file in the top-level directory.
 */

#ifndef PIPE_BUFFER_HH_
#define PIPE_BUFFER_HH_

#include <deque>
#include <atomic>
#include <boost/intrusive_ptr.hpp>

#include <osv/mutex.h>
#include <osv/condvar.h>
#include <osv/file.h>
#include <fs/fs.hh>
#include <vector>

struct pipe_buffer {
private:
    static constexpr size_t max_buf = 8192;
public:
    // Files passed with SCM_RIGHTS travel with the byte they were sent with.
    using rights = std::vector<fileref>;
    pipe_buffer() = default;
    pipe_buffer(const pipe_buffer&) = delete;
    int read(uio* data, bool nonblock);
    int write(uio* data, bool nonblock);
    // read() and write() that also carry passed files.  A write takes its
    // own references to @files, which go with the bytes it queues first.  A read that reaches those
    // bytes stops at their end, so one read returns the files of at most
    // one write, in *@files; with @files null they are dropped, as a plain
    // read() drops them on Linux.
    int read(uio* data, bool nonblock, rights* files);
    int write(uio* data, bool nonblock, const rights& files);
    int read_events();
    int write_events();
    void detach_sender();
    void detach_receiver();
    void attach_sender(struct file *f);
    void attach_receiver(struct file *f);
    void set_no_receiver_event(int event) {
        this->no_receiver_event = event;
    }
private:
    int read_events_unlocked();
    int write_events_unlocked();
private:
    // Passed files and the stream positions (counted in bytes ever written)
    // [pos, end) of the bytes they came with, oldest first.  Only
    // detach_receiver() releases files nobody read, so an end that sits in
    // its own receive buffer here (the receiving end passed over its own
    // pair, or a cycle through two pairs) is never released; Linux frees
    // those with a garbage collector (unix_gc()), which OSv does not have.
    struct rights_record {
        uint64_t pos;
        uint64_t end;
        rights files;
    };
    mutex mtx;
    std::deque<char> q;
    uint64_t read_pos = 0;   // stream position of q.front()
    std::deque<rights_record> passed;
    struct file *receiver = nullptr;
    struct file *sender = nullptr;
    std::atomic<unsigned> refs = {};
    condvar may_read;
    condvar may_write;
    int no_receiver_event = POLLERR|POLLOUT;
    friend void intrusive_ptr_add_ref(pipe_buffer* p) {
        p->refs.fetch_add(1, std::memory_order_relaxed);
    }
    friend void intrusive_ptr_release(pipe_buffer* p) {
        if (p->refs.fetch_add(-1, std::memory_order_acquire) == 1) {
            delete p;
        }
    }
};

typedef boost::intrusive_ptr<pipe_buffer> pipe_buffer_ref;

#endif /* PIPE_BUFFER_HH */
