/*
 * Copyright (C) 2013-2014 Cloudius Systems, Ltd.
 *
 * This work is open source software, licensed under the terms of the
 * BSD license as described in the LICENSE file in the top-level directory.
 */

/* The following are functions that can be used for struct file
 * in file implementations that do not support these operations.
 */

#include <sys/errno.h>
#include <sys/stat.h>
#include <string.h>

#include <osv/file.h>

int special_file::truncate(off_t length)
{
    /* ftruncate() should return EINVAL when the file descriptor does not
     * refer to a regular file.
     */
    return EINVAL;
}

int special_file::ioctl(ulong comm, void* data)
{
    /* ioctl() should return the anachronistically named ENOTTY when the request
     * does not apply to the object that the file descriptor refers to. If an
     * object does not support any ioctls, it should return this error for any
     * ioctl request.
     */
    return ENOTTY;
}

int special_file::stat(struct stat* s)
{
    /* Posix, Linux and BSD support fstat() on every kind of file descriptor,
     * with partial information. By default, report what Linux reports for
     * its anonymous files (eventfd, epoll, signalfd, inotify): no file type,
     * mode 0600, owned by root. Special files that have a type, such as
     * pipes and sockets, override this.
     */
    memset(s, 0, sizeof(*s));
    s->st_mode = S_IRUSR | S_IWUSR;
    s->st_nlink = 1;
    s->st_blksize = 4096;
    return 0;
}

int special_file::chmod(mode_t m)
{
    /* Posix specifies that EINVAL should be returned when trying to do
     * fchmod() on a pipe, which doesn't support fchmod(). By the way,
     * Linux doesn't actually fail in this case - I don't know what it does.
     */
    return EINVAL;
}

int special_file::read(struct uio *uio, int flags)
{
    /* The Linux read(2) manual page is not clear as to what to return when
     * the file is unsuitable for reading: It says that EBADF should be
     * returned when "fd is not a valid file descriptor or is not open for
     * reading" and EINVAL should be returned when "fd is attached to an
     * object which is unsuitable for reading".
     *
     * In reality, it doesn't matter what we return here - a file unsuitable
     * for reading will not have the FREAD bit, so this function will never
     * get called and instead EBADF will be returned.
     */
    return EINVAL; /* as explained above, doesn't matter what we return */
}

int special_file::write(struct uio *uio, int flags)
{
    return EINVAL; /* as explained above, doesn't matter what we return */
}

int special_file::poll(int events)
{
    return 0;
}
