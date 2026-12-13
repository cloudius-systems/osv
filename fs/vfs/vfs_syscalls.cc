/*
 * Copyright (C) 2013 Cloudius Systems, Ltd.
 *
 * This work is open source software, licensed under the terms of the
 * BSD license as described in the LICENSE file in the top-level directory.
 */

/*
 * Copyright (c) 2005-2007, Kohsuke Ohtani
 * All rights reserved.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 * 1. Redistributions of source code must retain the above copyright
 *    notice, this list of conditions and the following disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in the
 *    documentation and/or other materials provided with the distribution.
 * 3. Neither the name of the author nor the names of any co-contributors
 *    may be used to endorse or promote products derived from this software
 *    without specific prior written permission.
 *
 * THIS SOFTWARE IS PROVIDED BY THE AUTHOR AND CONTRIBUTORS ``AS IS'' AND
 * ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
 * IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE
 * ARE DISCLAIMED.  IN NO EVENT SHALL THE AUTHOR OR CONTRIBUTORS BE LIABLE
 * FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL
 * DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS
 * OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION)
 * HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT
 * LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY
 * OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF
 * SUCH DAMAGE.
 */

/*
 * vfs_syscalls.c - everything in this file is a routine implementing
 *                  a VFS system call.
 */

#include <sys/stat.h>
#include <dirent.h>
#include <sys/inotify.h>

#include <limits.h>
#include <unistd.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <errno.h>
#include <fcntl.h>
#include <atomic>

#include <osv/prex.h>
#include <osv/vnode.h>
#include <osv/vfs_file.hh>
#include <osv/export.h>
#include <osv/pagecache.hh>
#include "vfs.h"
#include <fs/fs.hh>

extern struct task *main_task;

static int
open_no_follow_chk(char *path)
{
	int           error;
	struct dentry *ddp;
	char          *name;
	struct dentry *dp;
	struct vnode  *vp;

	ddp = nullptr;
	dp  = nullptr;
	vp  = nullptr;

	error = lookup(path, &ddp, &name);
	if (error) {
		return (error);
	}

	error = namei_last_nofollow(path, ddp, &dp);
	if (error) {
		goto out;
	}

	vp = dp->d_vnode;
	vn_lock(vp);
	if (vp->v_type == VLNK) {
		error = ELOOP;
		goto out;
	}

	error = 0;
out:
	if (vp != nullptr) {
		vn_unlock(vp);
	}

	if (dp != nullptr) {
		drele(dp);
	}

	if (ddp != nullptr) {
		drele(ddp);
	}

	return (error);
}

/*
 * Create and open in one call to a filesystem that provides
 * vop_create_open. The descriptor gets the object that was created, even if
 * its name has been replaced since, and the open context the filesystem
 * returned, without a second open. Called with ddp held and its vnode
 * locked; releases both. *createdp says whether the file was created, also
 * when a later step fails.
 */
static int
create_open(struct dentry *ddp, char *filename, int flags, mode_t mode,
	    struct file **fpp, int *createdp)
{
	struct vnode *dvp = ddp->d_vnode, *vp;
	struct dentry *dp;
	std::vector<struct dentry *> stale;
	char node[PATH_MAX];
	void *data = nullptr;
	file *fp;
	int error, created = 0;

	/*
	 * Name it as namei() would: the parent's path in its mount. Copy that
	 * path with dentry_path(): the vnode lock held here doesn't keep a
	 * rename of a directory above ddp from replacing it.
	 */
	error = ENAMETOOLONG;
	{
		std::string dir = dentry_path(ddp);
		if (snprintf(node, sizeof(node), "%s/%s",
			     dir != "/" ? dir.c_str() : "",
			     filename) >= (int)sizeof(node))
			goto out;
	}

	try {
		fileref f = make_file<vfs_file>(flags & ~(O_CREAT | O_TRUNC));
		fp = f.get();
		fhold(fp);
	} catch (int err) {
		error = err;
		goto out;
	}

	error = dvp->v_op->vop_create_open(dvp, filename, flags, mode, &vp,
					   &data, &created);
	if (error) {
		delete fp;
		goto out;
	}
	*createdp = created;
	fp->f_data = data;

	/*
	 * dentry_alloc() returns the dentry already cached under the name, if
	 * there is one. If that dentry is for another object, it was cached
	 * after namei() missed the name. The filesystem has just created or
	 * opened vp under that name, so vp is the newer answer: replace it.
	 */
	while ((dp = dentry_alloc(ddp, vp, node)) && dp->d_vnode != vp) {
		dentry_remove(dp);
		stale.push_back(dp);
	}
	if (dp) {
		fp->f_dentry = dentry_ref(dp, false);
		*fpp = fp;
	} else {
		/* Opened but not nameable: close it once, here. */
		VOP_CLOSE(vp, fp);
		delete fp;
		error = ENOMEM;
	}
	vput(vp);
out:
	vn_unlock(dvp);
	for (auto *sdp : stale)
		drele(sdp);
	drele(ddp);
	return error;
}

/*
 * Return ENOENT if dvp is a directory that rmdir() or rename() has removed,
 * so that no new entry goes into it, as Linux does.  NB: the caller holds
 * dvp's lock, as the call that removed it did when it set VDEAD.
 */
static int
check_dir_alive(struct vnode *dvp)
{
	return (dvp->v_flags & VDEAD) ? ENOENT : 0;
}

OSV_LIBSOLARIS_API int
sys_open(char *path, int flags, mode_t mode, struct file **fpp)
{
	file *fp;
	struct dentry *dp, *ddp;
	struct vnode *vp;
	char *filename;
	int error;

	DPRINTF(VFSDB_SYSCALL, ("sys_open: path=%s flags=%x mode=%x\n",
				path, flags, mode));

	flags = fflags(flags);
	if (flags & O_CREAT) {
		error = namei(path, &dp);
		if (error == ENOENT) {
			/* Create new file. */
			if ((error = lookup(path, &ddp, &filename)) != 0)
				return error;

			vn_lock(ddp->d_vnode);
			if ((error = vn_access(ddp->d_vnode, VWRITE)) != 0 ||
			    (error = check_dir_alive(ddp->d_vnode)) != 0) {
				vn_unlock(ddp->d_vnode);
				drele(ddp);
				return error;
			}
			if (ddp->d_vnode->v_op->vop_create_open) {
				mode &= ~S_IFMT;
				mode |= S_IFREG;
				int created = 0;
				error = create_open(ddp, filename, flags, mode,
						    fpp, &created);
				if (created)
					osv_inotify_notify(path, IN_CREATE, 0, 0);
				return error;
			}
			/*
			 * Hold the directory's lock from checking that the file
			 * is still missing until looking up the file created
			 * here. Otherwise another thread could create the file
			 * in between, making this open() fail with EEXIST or
			 * ignore O_EXCL, or remove it, making it fail with
			 * ENOENT.
			 */
			bool created = false;
			error = namei_last_nofollow(path, ddp, &dp);
			if (error == ENOENT) {
				mode &= ~S_IFMT;
				mode |= S_IFREG;
				error = VOP_CREATE(ddp->d_vnode, filename, mode);
				if (!error) {
					created = true;
					error = namei_last_nofollow(path, ddp, &dp);
				}
			}
			vn_unlock(ddp->d_vnode);
			drele(ddp);

			if (created)
				osv_inotify_notify(path, IN_CREATE, 0, 0);
			if (error)
				return error;
			if (!created && (flags & O_EXCL)) {
				error = EEXIST;
				goto out_drele;
			}
			if (dp->d_vnode->v_type == VLNK) {
				/* A symbolic link to a file that namei() did not find */
				drele(dp);
				return ENOENT;
			}

			vp = dp->d_vnode;
			if (created)
				flags &= ~O_TRUNC;
		} else if (error) {
			return error;
		} else {
			/* File already exits */
			if (flags & O_EXCL) {
				error = EEXIST;
				goto out_drele;
			}
		}

		vp = dp->d_vnode;
		flags &= ~O_CREAT;
		/* As on Linux, O_CREAT never opens a directory. */
		if (vp->v_type == VDIR) {
			error = EISDIR;
			goto out_drele;
		}
	} else {
		/* Open */
		if (flags & O_NOFOLLOW) {
			error = open_no_follow_chk(path);
			if (error != 0) {
				return (error);
			}
		}
		error = namei(path, &dp);
		if (error)
			return error;

		vp = dp->d_vnode;

		if (flags & FWRITE || flags & O_TRUNC) {
			error = vn_access(vp, VWRITE);
			if (error)
				goto out_drele;

			error = EISDIR;
			if (vp->v_type == VDIR)
				goto out_drele;
		}
		if (flags & O_DIRECTORY) {
		    if (vp->v_type != VDIR) {
		        error = ENOTDIR;
		        goto out_drele;
		    }
		}
	}

	vn_lock(vp);
	/* Process truncate request */
	if (flags & O_TRUNC) {
		error = EINVAL;
		if (!(flags & FWRITE) || vp->v_type == VDIR)
			goto out_vn_unlock;

		/* A vop_create_open filesystem truncates in VOP_OPEN, once
		 * the open is authorized. */
		if (!vp->v_op->vop_create_open) {
			error = VOP_TRUNCATE(vp, 0);
			if (error)
				goto out_vn_unlock;
		}
	}

	try {
	    fileref f = make_file<vfs_file>(flags);
	    fp = f.get();
	    fhold(fp);
	} catch (int err) {
	    error = err;
	    goto out_vn_unlock;
	}
	// change to std::move once dp is a dentry_ref
	fp->f_dentry = dentry_ref(dp, false);
	dp = nullptr;

	error = VOP_OPEN(vp, fp);
	if (error) {
		vn_unlock(vp);
		// Note direct delete of fp instead of fdrop(fp). fp was never
		// returned so cannot be in use, and because it wasn't opened
		// it cannot be close()ed.
		delete fp;
		return error;
	}
	vn_unlock(vp);

	*fpp = fp;
	return 0;

out_vn_unlock:
	vn_unlock(vp);
out_drele:
	if (dp) {
		drele(dp);
	}
	return error;
}

int
sys_close(struct file *fp)
{

	return 0;
}

OSV_LIBSOLARIS_API int
sys_read(struct file *fp, const struct iovec *iov, size_t niov,
		off_t offset, size_t *count)
{
    if ((fp->f_flags & FREAD) == 0)
        return EBADF;

    // Reject an out-of-range iovec count with EINVAL *before* touching iov: a
    // caller-controlled niov > UIO_MAXIOV would otherwise (a) walk iov[] for
    // up to niov entries in the summation loop below (OOB read) and (b) hit
    // the assert() further down, which in a _KERNEL build is compiled in and
    // calls abort() -> whole-VM panic.  It also caps the VLA below to a sane
    // size.  (niov is size_t; guard both the >MAXIOV and, defensively, the
    // count itself.)
    if (niov > UIO_MAXIOV)
        return EINVAL;

    size_t bytes = 0;
    auto iovp = iov;
    for (unsigned i = 0; i < niov; i++) {
        if (iovp->iov_len > IOSIZE_MAX - bytes) {
            return EINVAL;
        }
        bytes += iovp->iov_len;
        iovp++;
    }

    if (bytes == 0) {
        *count = 0;
        return 0;
    }

    struct uio uio;
    // Unfortunately, the current implementation of fp->read zeros the
    // iov_len fields when it reads from disk, so we have to copy iov.
    assert(niov <= UIO_MAXIOV);
    struct iovec copy_iov[niov];
    memcpy(copy_iov, iov, sizeof(copy_iov));

    uio.uio_iov = copy_iov;
    uio.uio_iovcnt = niov;
    uio.uio_offset = offset;
    uio.uio_resid = bytes;
    uio.uio_rw = UIO_READ;
    auto error = fp->read(&uio, (offset == -1) ? 0 : FOF_OFFSET);
    *count = bytes - uio.uio_resid;
    return error;
}

OSV_LIBSOLARIS_API int
sys_write(struct file *fp, const struct iovec *iov, size_t niov,
		off_t offset, size_t *count)
{
    if ((fp->f_flags & FWRITE) == 0)
        return EBADF;

    // See sys_read: reject niov > UIO_MAXIOV up front (OOB-read + abort() DoS).
    if (niov > UIO_MAXIOV)
        return EINVAL;

    size_t bytes = 0;
    auto iovp = iov;
    for (unsigned i = 0; i < niov; i++) {
        if (iovp->iov_len > IOSIZE_MAX - bytes) {
            return EINVAL;
        }
        bytes += iovp->iov_len;
        iovp++;
    }

    if (bytes == 0) {
        *count = 0;
        return 0;
    }

    struct uio uio;
    // Unfortunately, the current implementation of fp->write zeros the
    // iov_len fields when it writes to disk, so we have to copy iov.
    assert(niov <= UIO_MAXIOV);
    struct iovec copy_iov[niov];
    memcpy(copy_iov, iov, sizeof(copy_iov));

    uio.uio_iov = copy_iov;
    uio.uio_iovcnt = niov;
    uio.uio_offset = offset;
    uio.uio_resid = bytes;
    uio.uio_rw = UIO_WRITE;
    auto error = fp->write(&uio, (offset == -1) ? 0 : FOF_OFFSET);
    *count = bytes - uio.uio_resid;
    return error;
}

int
sys_lseek(struct file *fp, off_t off, int type, off_t *origin)
{
	struct vnode *vp;

	DPRINTF(VFSDB_SYSCALL, ("sys_seek: fp=%x off=%d type=%d\n",
				(u_long)fp, (u_int)off, type));

	if (!fp->f_dentry) {
	    // Linux doesn't implement lseek() on pipes, sockets, or ttys.
	    // In OSV, we only implement lseek() on regular files, backed by vnode
	    return ESPIPE;
	}

	vp = fp->f_dentry->d_vnode;
	int error = 0;
	off_t base = 0;
	vn_lock(vp);
	switch (type) {
	case SEEK_SET:
		break;
	case SEEK_CUR:
		base = fp->f_offset;
		break;
	case SEEK_END:
		/* The filesystem, not v_size, knows the size. */
		if (vp->v_mount->m_flags & MNT_NONAMECACHE) {
			struct vattr va = {};
			error = VOP_GETATTR(vp, &va);
			if (!error && va.va_size < 0)
				error = EIO; /* a server size is untrusted */
			if (!error)
				vp->v_size = va.va_size;
		}
		base = vp->v_size;
		break;
	default:
		error = EINVAL;
	}
	if (!error && (__builtin_add_overflow(base, off, &off) || off < 0))
		error = EINVAL;
	if (!error)
		error = VOP_SEEK(vp, fp, fp->f_offset, off);
	if (!error) {
		*origin      = off;
		fp->f_offset = off;
	}
	vn_unlock(vp);
	return error;
}

int
sys_ioctl(struct file *fp, u_long request, void *buf)
{
	int error;

	DPRINTF(VFSDB_SYSCALL, ("sys_ioctl: fp=%x request=%x\n", fp, request));

	if ((fp->f_flags & (FREAD | FWRITE)) == 0)
		return EBADF;

	error = fp->ioctl(request, buf);

	DPRINTF(VFSDB_SYSCALL, ("sys_ioctl: comp error=%d\n", error));
	return error;
}

int
sys_fsync(struct file *fp)
{
	struct vnode *vp;
	int error;

	DPRINTF(VFSDB_SYSCALL, ("sys_fsync: fp=%x\n", fp));

	if (!fp->f_dentry)
		return EINVAL;

	vp = fp->f_dentry->d_vnode;

	/*
	 * Flush any dirty pages from the write cache (MAP_SHARED mmap writes)
	 * before calling the filesystem's fsync handler.  Without this, mmap
	 * writes that have not been msync()ed would not reach the filesystem's
	 * journal/WAL and could be lost even after fsync() returns.  A writeback
	 * failure here must be reported: fsync() may not claim success if dirty
	 * data did not reach the filesystem.
	 */
	{
		struct stat st;
		if (sys_fstat(fp, &st) == 0) {
			error = pagecache::writeback_inode(st.st_dev, st.st_ino,
			                                   0, (off_t)st.st_size);
			if (error)
				return error;
		}
	}

	vn_lock(vp);
	error = VOP_FSYNC(vp, fp);
	vn_unlock(vp);
	return error;
}

int
sys_fstat(struct file *fp, struct stat *st)
{
	int error = 0;

	DPRINTF(VFSDB_SYSCALL, ("sys_fstat: fp=%x\n", fp));

	error = fp->stat(st);

	return error;
}

/*
 * Return 0 if the directory is empty, ENOTEMPTY if it is not, or the error
 * that reading it gave.
 *
 * NB: the caller holds the directory's vnode lock, and keeps it until it
 * has removed or replaced the directory: every call that adds an entry to a
 * directory holds that directory's lock, so none can add one in between.
 * The directory is read through dp, not looked up by path, because a path
 * lookup locks the directory's ancestors, which the caller may not take
 * while it holds the directory.
 */
static int
check_dir_empty(struct dentry *dp)
{
	struct vnode *vp = dp->d_vnode;
	int error;
	struct file *fp;
	struct dirent dir;

	DPRINTF(VFSDB_SYSCALL, ("check_dir_empty\n"));

	try {
		fileref f = make_file<vfs_file>(FREAD);
		fp = f.get();
		fhold(fp);
	} catch (int err) {
		return err;
	}
	fp->f_dentry = dentry_ref(dp);

	error = VOP_OPEN(vp, fp);
	if (error) {
		// As in sys_open(): fp was never opened, so it is not closed.
		delete fp;
		return error;
	}

	dir.d_name[0] = '\0';
	do {
		error = VOP_READDIR(vp, fp, &dir);
		if (error != 0 && error != EACCES)
			break;
	} while (!strcmp(dir.d_name, ".") || !strcmp(dir.d_name, ".."));

	if (error == ENOENT)
		error = 0;
	else if (error == 0) {
	    // Posix specifies to return EEXIST in this case (rmdir of non-empty
	    // directory, but Linux actually returns ENOTEMPTY).
		error = ENOTEMPTY;
	}
	fdrop(fp);
	return error;
}

int
sys_readdir(struct file *fp, struct dirent *dir)
{
	struct vnode *dvp;
	int error;

	DPRINTF(VFSDB_SYSCALL, ("sys_readdir: fp=%x\n", fp));

	if (!fp->f_dentry)
		return ENOTDIR;

	dvp = fp->f_dentry->d_vnode;
	vn_lock(dvp);
	if (dvp->v_type != VDIR) {
		vn_unlock(dvp);
		return ENOTDIR;
	}
	error = VOP_READDIR(dvp, fp, dir);
	DPRINTF(VFSDB_SYSCALL, ("sys_readdir: error=%d path=%s\n",
				error, dir->d_name));
	vn_unlock(dvp);
	return error;
}

int
sys_rewinddir(struct file *fp)
{
	struct vnode *dvp;

	if (!fp->f_dentry)
		return ENOTDIR;

	dvp = fp->f_dentry->d_vnode;
	vn_lock(dvp);
	if (dvp->v_type != VDIR) {
		vn_unlock(dvp);
		return EBADF;
	}
	fp->f_offset = 0;
	vn_unlock(dvp);
	return 0;
}

int
sys_seekdir(struct file *fp, long loc)
{
	struct vnode *dvp;

	if (!fp->f_dentry)
		return ENOTDIR;

	dvp = fp->f_dentry->d_vnode;
	vn_lock(dvp);
	if (dvp->v_type != VDIR) {
		vn_unlock(dvp);
		return EBADF;
	}
	fp->f_offset = (off_t)loc;
	vn_unlock(dvp);
	return 0;
}

int
sys_telldir(struct file *fp, long *loc)
{
	struct vnode *dvp;

	if (!fp->f_dentry)
		return ENOTDIR;

	dvp = fp->f_dentry->d_vnode;
	vn_lock(dvp);
	if (dvp->v_type != VDIR) {
		vn_unlock(dvp);
		return EBADF;
	}
	*loc = (long)fp->f_offset;
	vn_unlock(dvp);
	return 0;
}

int
sys_mkdir(char *path, mode_t mode)
{
	char *name;
	struct dentry *dp, *ddp;
	int error;

	DPRINTF(VFSDB_SYSCALL, ("sys_mkdir: path=%s mode=%d\n",	path, mode));

	/* POSIX allows trailing slashes in the name of the new directory. */
	size_t len = strlen(path);
	while (len > 1 && path[len - 1] == '/')
		path[--len] = '\0';

	error = namei(path, &dp);
	if (!error) {
		/* File already exists */
		drele(dp);
		return EEXIST;
	}

	if ((error = lookup(path, &ddp, &name)) != 0) {
		/* Directory already exists */
		return error;
	}

	vn_lock(ddp->d_vnode);
	if ((error = vn_access(ddp->d_vnode, VWRITE)) != 0)
		goto out;
	if ((error = check_dir_alive(ddp->d_vnode)) != 0)
		goto out;
	mode &= ~S_IFMT;
	mode |= S_IFDIR;

	error = VOP_MKDIR(ddp->d_vnode, name, mode);
	if (!error) {
		osv_inotify_notify(path, IN_CREATE, 1, 0);
	}
 out:
	vn_unlock(ddp->d_vnode);
	drele(ddp);
	return error;
}

int
sys_rmdir(char *path)
{
	struct dentry *dp, *ddp;
	struct vnode *vp;
	int error;
	char *name;

	DPRINTF(VFSDB_SYSCALL, ("sys_rmdir: path=%s\n", path));

	if ((error = lookup(path, &ddp, &name)) != 0)
		return error;

	/*
	 * Lock the parent directory before looking the directory up, and keep
	 * it locked until the directory's dentry is removed, as sys_unlink()
	 * does, so that another thread cannot remove it and create a new one
	 * with the same name in between.
	 */
	vn_lock(ddp->d_vnode);
	if ((error = namei_last_nofollow(path, ddp, &dp)) != 0) {
		vn_unlock(ddp->d_vnode);
		drele(ddp);
		return error;
	}

	vp = dp->d_vnode;
	vn_lock(vp);
	if (vp->v_type != VDIR) {
		error = ENOTDIR;
		goto out_unlock;
	}
	if (vp->v_flags & VROOT) {
		error = EBUSY;
		goto out_unlock;
	}
	/* Under vp's lock, which every call adding an entry to vp holds. */
	if ((error = check_dir_empty(dp)) != 0)
		goto out_unlock;
	if ((error = vn_access(vp, VWRITE)) != 0)
		goto out_unlock;
	error = VOP_RMDIR(ddp->d_vnode, vp, name);

	if (!error) {
		vp->v_flags |= VDEAD;
		osv_inotify_notify(path, IN_DELETE, 1, 0);
	}
	vn_unlock(vp);
	dentry_remove(dp);
	vn_unlock(ddp->d_vnode);
	drele(ddp);
	drele(dp);
	return error;

 out_unlock:
	vn_unlock(vp);
	vn_unlock(ddp->d_vnode);
	drele(ddp);
	drele(dp);
	return error;
}

int
sys_mknod(char *path, mode_t mode)
{
	char *name;
	struct dentry *dp, *ddp;
	int error;

	DPRINTF(VFSDB_SYSCALL, ("sys_mknod: path=%s mode=%d\n",	path, mode));

	switch (mode & S_IFMT) {
	case S_IFREG:
	case S_IFDIR:
	case S_IFIFO:
	case S_IFSOCK:
		/* OK */
		break;
	default:
		return EINVAL;
	}

	error = namei(path, &dp);
	if (!error) {
		drele(dp);
		return EEXIST;
	}

	if ((error = lookup(path, &ddp, &name)) != 0)
		return error;

	vn_lock(ddp->d_vnode);
	if ((error = vn_access(ddp->d_vnode, VWRITE)) != 0)
		goto out;
	if ((error = check_dir_alive(ddp->d_vnode)) != 0)
		goto out;
	if (S_ISDIR(mode))
		error = VOP_MKDIR(ddp->d_vnode, name, mode);
	else
		error = VOP_CREATE(ddp->d_vnode, name, mode);
	if (!error) {
		osv_inotify_notify(path, IN_CREATE, S_ISDIR(mode) ? 1 : 0, 0);
	}
 out:
	vn_unlock(ddp->d_vnode);
	drele(ddp);
	return error;
}

/*
 * Returns true when @parent path could represent parent directory
 * of a file or directory represented by @child path.
 *
 * Assumes both paths do not have trailing slashes.
 */
static bool
is_parent(const char *parent, const char *child)
{
	size_t p_len = strlen(parent);
	return !strncmp(parent, child, p_len) && (parent[p_len-1] == '/' || child[p_len] == '/');
}

static bool
has_trailing(const char *path, char ch)
{
	size_t len = strlen(path);
	return len && path[len - 1] == ch;
}

static void
strip_trailing(char *path, char ch)
{
	size_t len = strlen(path);

	while (len && path[len - 1] == ch)
		len--;

	path[len] = '\0';
}

int
sys_rename(char *src, char *dest)
{
	struct dentry *dp1, *dp2 = 0, *ddp1, *ddp2;
	struct vnode *vp1, *vp2 = 0, *dvp1, *dvp2;
	char *sname, *dname;
	int error;
	char root[] = "/";
	bool ts; /* trailing slash */
	bool locked = false;

	DPRINTF(VFSDB_SYSCALL, ("sys_rename: src=%s dest=%s\n", src, dest));

	ts = false;
	if (has_trailing(src, '/') == true) {
		if (strlen(src) != 1) {
			/* remove trailing slash iff path is none root */
			strip_trailing(src, '/');
			ts = true;
		}
	}

	error = lookup(src, &ddp1, &sname);
	if (error != 0) {
		return (error);
	}

	error = namei_last_nofollow(src, ddp1, &dp1);
	if (error != 0) {
		drele(ddp1);
		return (error);
	}

	vp1 = dp1->d_vnode;

	/* v_type is fixed when the vnode is created, so these checks need
	 * no vnode lock. */
	if (vp1->v_type != VDIR && ts == true) {
		error = ENOTDIR;
		goto err1;
	}

	ts = false;
	if (has_trailing(dest, '/') == true) {
		if (strlen(dest) != 1) {
			/* remove trailing slash iff path is none root */
			strip_trailing(dest, '/');
			ts = true;
		}
	}

	error = lookup(dest, &ddp2, &dname);
	if (error != 0) {
		goto err1;
	}

	error = namei_last_nofollow(dest, ddp2, &dp2);
	if (error == 0) {
		/* target exists */

		vp2 = dp2->d_vnode;

		if (vp2->v_type != VDIR && vp2->v_type != VLNK) {
			if (vp1->v_type == VDIR || ts == true) {
				error = ENOTDIR;
				goto err2;
			}
		} else if (vp1->v_type != VDIR && vp2->v_type == VDIR) {
			error = EISDIR;
			goto err2;
		}
		/* POSIX: if both names refer to the same file, do nothing. */
		if (vp2 == vp1)
			goto err2;
	} else if (error == ENOENT) {
		if (vp1->v_type != VDIR && ts == true) {
			error = ENOTDIR;
			goto err2;
		}
	} else {
		goto err2;
	}

	if (strcmp(dest, "/"))
		strip_trailing(dest, '/');

	if (strcmp(src, "/"))
		strip_trailing(src, '/');

	/* If source and dest are the same, do nothing */
	if (!strncmp(src, dest, PATH_MAX))
		goto err2;

	/* Check if target is directory of source */
	if (is_parent(src, dest)) {
		error = EINVAL;
		goto err2;
	}

	dname = strrchr(dest, '/');
	if (dname == nullptr) {
		error = ENOTDIR;
		goto err2;
	}
	if (dname == dest)
		dest = root;

	*dname = 0;
	dname++;

	dvp1 = ddp1->d_vnode;
	dvp2 = ddp2->d_vnode;

	/*
	 * Lock the directories before the entries, the order lookup takes
	 * them in. Of two directories, lock an ancestor before its
	 * descendant (lookup's order again); otherwise lock in a fixed
	 * order. vn_lock() is recursive, so the same directory twice is
	 * fine.
	 */
	if (dentry_is_ancestor(ddp2, ddp1) ||
	    (!dentry_is_ancestor(ddp1, ddp2) && dvp2 < dvp1)) {
		vn_lock(dvp2);
		vn_lock(dvp1);
	} else {
		vn_lock(dvp1);
		vn_lock(dvp2);
	}
	vn_lock(vp1);
	if (vp2)
		vn_lock(vp2);
	locked = true;

	/* Source and destination directions should be writable) */
	if ((error = vn_access(dvp1, VWRITE)) != 0)
	    goto err2;
	if ((error = vn_access(dvp2, VWRITE)) != 0)
	    goto err2;
	if ((error = check_dir_alive(dvp2)) != 0)
	    goto err2;

	/* The source and dest must be same file system */
	if (dvp1->v_mount != dvp2->v_mount) {
		error = EXDEV;
		goto err2;
	}

	/* Linux: the root, or a mount point, cannot be replaced. */
	if (vp2 && (vp2->v_flags & VROOT)) {
		error = EBUSY;
		goto err2;
	}
	/* Under vp2's lock, which every call adding an entry to vp2 holds. */
	if (vp2 && vp2->v_type == VDIR && (error = check_dir_empty(dp2)) != 0)
		goto err2;

	error = VOP_RENAME(dvp1, vp1, sname, dvp2, vp2, dname);

	/* Touch the dentry cache only if the filesystem renamed the entry. */
	if (!error) {
		/* Unless both names were one directory, which stays. */
		if (vp2 && vp2 != vp1 && vp2->v_type == VDIR)
			vp2->v_flags |= VDEAD;
		dentry_move(dp1, ddp2, dname);
		if (dp2)
			dentry_remove(dp2);
		/* After the dentry cache update, so a woken reader sees the new names. */
		int is_dir = (vp1->v_type == VDIR) ? 1 : 0;
		// `src` is still the full source path, but `dest` was truncated to its
		// parent above (*dname was NUL'd), so rebuild the full dest path.
		char full_dest[PATH_MAX];
		if (dest[0] == '/' && dest[1] == '\0') {
			snprintf(full_dest, sizeof(full_dest), "/%s", dname);
		} else {
			snprintf(full_dest, sizeof(full_dest), "%s/%s", dest, dname);
		}
		// A single move fires an IN_MOVED_FROM/IN_MOVED_TO pair that readers
		// correlate by a shared non-zero cookie.
		static std::atomic<uint32_t> move_cookie_seq{1};
		uint32_t cookie = move_cookie_seq++;
		if (cookie == 0) {
			cookie = move_cookie_seq++;
		}
		osv_inotify_notify(src, IN_MOVED_FROM, is_dir, cookie);
		osv_inotify_notify(full_dest, IN_MOVED_TO, is_dir, cookie);
	}

 err2:
	if (locked) {
		if (vp2)
			vn_unlock(vp2);
		vn_unlock(vp1);
		vn_unlock(dvp2);
		vn_unlock(dvp1);
	}
	if (vp2)
		drele(dp2);
	drele(ddp2);
 err1:
	drele(dp1);
	drele(ddp1);
	return error;
}

int
sys_symlink(const char *oldpath, const char *newpath)
{
	struct task	*t = main_task;
	int		error;
	std::unique_ptr<char []> up_op (new char[PATH_MAX]);
	char		*op = up_op.get();
	std::unique_ptr<char []> up_np (new char[PATH_MAX]);
	char		*np = up_np.get();
	struct dentry	*newdp;
	struct dentry	*newdirdp;
	char		*name;

	if (oldpath == nullptr || newpath == nullptr) {
		return (EFAULT);
	}
	/* As on Linux, a symbolic link can't have an empty target. */
	if (oldpath[0] == '\0') {
		return (ENOENT);
	}

	DPRINTF(VFSDB_SYSCALL, ("sys_link: oldpath=%s newpath=%s\n",
				oldpath, newpath));

	newdp		= nullptr;
	newdirdp	= nullptr;

	error = task_conv(t, newpath, VWRITE, np);
	if (error != 0) {
		return (error);
	}

	/* parent directory for new path must exist */
	if ((error = lookup(np, &newdirdp, &name)) != 0) {
		error = ENOENT;
		goto out;
	}
	vn_lock(newdirdp->d_vnode);

	/* newpath should not already exist */
	if (namei_last_nofollow(np, newdirdp, &newdp) == 0) {
		drele(newdp);
		error = EEXIST;
		goto out;
	}

	/* check for write access at newpath */
	if ((error = vn_access(newdirdp->d_vnode, VWRITE)) != 0) {
		goto out;
	}
	if ((error = check_dir_alive(newdirdp->d_vnode)) != 0) {
		goto out;
	}

	/* oldpath may not be const char * to VOP_SYMLINK - need to copy */
	size_t tocopy;
	tocopy = strlcpy(op, oldpath, PATH_MAX);
	if (tocopy >= PATH_MAX - 1) {
		error = ENAMETOOLONG;
		goto out;
	}
	error = VOP_SYMLINK(newdirdp->d_vnode, name, op);
	if (!error) {
		osv_inotify_notify(np, IN_CREATE, 0, 0);
	}

out:
	if (newdirdp != nullptr) {
		vn_unlock(newdirdp->d_vnode);
		drele(newdirdp);
	}

	return (error);
}

int
sys_link(char *oldpath, char *newpath)
{
	struct dentry *olddp, *newdp, *newdirdp;
	struct vnode *vp;
	char *name;
	int error;

	DPRINTF(VFSDB_SYSCALL, ("sys_link: oldpath=%s newpath=%s\n",
				oldpath, newpath));

	/* File from oldpath must exist */
	if ((error = namei(oldpath, &olddp)) != 0)
		return error;

	vp = olddp->d_vnode;
	newdp = nullptr;

	/* v_type is fixed when the vnode is created. */
	if (vp->v_type == VDIR) {
		error = EPERM;
		goto out;
	}

	/* If newpath exists, it shouldn't be overwritten */
	if (!namei(newpath, &newdp)) {
		error = EEXIST;
		goto out;
	}

	/* Get pointer to the parent dentry of newpath */
	if ((error = lookup(newpath, &newdirdp, &name)) != 0)
		goto out;

	/* Directory before entry, the order lookup takes them in. */
	vn_lock(newdirdp->d_vnode);
	vn_lock(vp);

	/* Both files must reside on the same mounted file system */
	if (olddp->d_mount != newdirdp->d_mount) {
		error = EXDEV;
		goto out1;
	}

	/* Write access to the dir containing newpath is required */
	if ((error = vn_access(newdirdp->d_vnode, VWRITE)) != 0)
		goto out1;
	if ((error = check_dir_alive(newdirdp->d_vnode)) != 0)
		goto out1;

	/* Map newpath into dentry hash with the same vnode as oldpath */
	if (!(newdp = dentry_alloc(newdirdp, vp, newpath))) {
		error = ENOMEM;
		goto out1;
	}

	error = VOP_LINK(newdirdp->d_vnode, vp, name);
	if (!error) {
		osv_inotify_notify(newpath, IN_CREATE, 0, 0);
	}
 out1:
	vn_unlock(vp);
	vn_unlock(newdirdp->d_vnode);
	drele(newdirdp);
 out:
	drele(olddp);
	if (newdp)
		drele(newdp);
	return error;
}

int
sys_unlink(char *path)
{
	char *name;
	struct dentry *dp, *ddp;
	struct vnode *vp;
	int error;

	DPRINTF(VFSDB_SYSCALL, ("sys_unlink: path=%s\n", path));

	ddp   = nullptr;
	dp    = nullptr;
	vp    = nullptr;

	error = lookup(path, &ddp, &name);
	if (error != 0) {
		return (error);
	}

	/*
	 * Lock the directory before looking the file up, and keep it locked
	 * until the file's dentry is removed. Otherwise another thread could
	 * remove the file and create a new one with the same name in between,
	 * and VOP_REMOVE(), which removes the entry by name, would be given
	 * the vnode of a file that is already gone.
	 */
	vn_lock(ddp->d_vnode);
	error = namei_last_nofollow(path, ddp, &dp);
	if (error != 0) {
		goto out;
	}

	vp = dp->d_vnode;
	vn_lock(vp);
	if (vp->v_type == VDIR) {
	    // Posix specifies that we should return EPERM here, but Linux
	    // actually returns EISDIR.
		error = EISDIR;
		goto out;
	}
	if (vp->v_flags & VROOT) {
		error = EBUSY;
		goto out;
	}

	if ((error = vn_access(ddp->d_vnode, VWRITE)) != 0) {
	    goto out;
	}
	error = VOP_REMOVE(ddp->d_vnode, vp, name);

	if (!error) {
		osv_inotify_notify(path, IN_DELETE, 0, 0);
	}
	vn_unlock(vp);
	dentry_remove(dp);
	vn_unlock(ddp->d_vnode);
	drele(ddp);
	drele(dp);
	return error;
 out:
	if (vp != nullptr) {
		vn_unlock(vp);
	}
	vn_unlock(ddp->d_vnode);

	if (dp != nullptr) {
		drele(dp);
	}

	if (ddp != nullptr) {
		drele(ddp);
	}
	return error;
}

int
sys_access(char *path, int mode)
{
	struct dentry *dp;
	int error, flags;

	DPRINTF(VFSDB_SYSCALL, ("sys_access: path=%s mode=%x\n", path, mode));

	/* If F_OK is set, we return here if file is not found. */
	error = namei(path, &dp);
	if (error)
		return error;

	flags = 0;
	if (mode & R_OK)
		flags |= VREAD;
	if (mode & W_OK)
		flags |= VWRITE;
	if (mode & X_OK)
		flags |= VEXEC;

	error = vn_access(dp->d_vnode, flags);

	drele(dp);
	return error;
}

int
sys_stat(char *path, struct stat *st)
{
	DPRINTF(VFSDB_SYSCALL, ("sys_stat: path=%s\n", path));

	try {
		dentry_ref dp = namei(path);
		if (!dp) {
			return ENOENT;
		}
		return vn_stat(dp->d_vnode, st);
	} catch (error e) {
		return e.get();
	}
}

int sys_lstat(char *path, struct stat *st)
{
	int           error;
	struct dentry *ddp;
	char          *name;
	struct dentry *dp;

	DPRINTF(VFSDB_SYSCALL, ("sys_lstat: path=%s\n", path));

	error = lookup(path, &ddp, &name);
	if (error) {
		return (error);
	}

	error = namei_last_nofollow(path, ddp, &dp);
	if (error) {
		drele(ddp);
		return error;
	}

	error = vn_stat(dp->d_vnode, st);
	drele(dp);
	drele(ddp);
	return error;
}

int
sys_statfs(char *path, struct statfs *buf)
{
	memset(buf, 0, sizeof(*buf));
	try {
		dentry_ref dp = namei(path);
		if (!dp) {
			return ENOENT;
		}
		return VFS_STATFS(dp->d_mount, buf);
	} catch (error e) {
		return e.get();
	}
}

int
sys_fstatfs(struct file *fp, struct statfs *buf)
{
	struct vnode *vp;
	int error = 0;

	if (!fp->f_dentry)
		return EBADF;

	vp = fp->f_dentry->d_vnode;
	memset(buf, 0, sizeof(*buf));

	vn_lock(vp);
	error = VFS_STATFS(vp->v_mount, buf);
	vn_unlock(vp);

	return error;
}

int
sys_truncate(char *path, off_t length)
{
	struct dentry *dp;
	int error;

	error = namei(path, &dp);
	if (error)
		return error;

	vn_lock(dp->d_vnode);
	error = VOP_TRUNCATE(dp->d_vnode, length);
	vn_unlock(dp->d_vnode);

	drele(dp);
	return error;
}

int
sys_ftruncate(struct file *fp, off_t length)
{
	struct vnode *vp;
	int error;

	/* As on Linux, only a regular file open for writing can be truncated. */
	if (!(fp->f_flags & FWRITE))
		return EINVAL;

	if (!fp->f_dentry) {
		// No VFS dentry — delegate to the file object's own truncate().
		// special_file::truncate() returns EINVAL by default, but
		// subclasses (e.g. shm_file) may override it.
		return fp->truncate(length);
	}

	vp = fp->f_dentry->d_vnode;
	if (vp->v_type != VREG)
		return EINVAL;

	vn_lock(vp);
	error = VOP_TRUNCATE(vp, length);
	vn_unlock(vp);

	return error;
}

int
sys_fchdir(struct file *fp, char *cwd)
{
	struct vnode *dvp;

	if (!fp->f_dentry)
		return EBADF;

	dvp = fp->f_dentry->d_vnode;
	vn_lock(dvp);
	if (dvp->v_type != VDIR) {
		vn_unlock(dvp);
		return EBADF;
	}
	/*
	 * The cwd is an absolute path, but d_path is relative to the mount
	 * point, so prepend the mount point (unless it is the root, "/").
	 */
	const char *mpath = fp->f_dentry->d_mount->m_path;
	std::string dpath_copy = dentry_path(fp->f_dentry.get());
	const char *dpath = dpath_copy.c_str();
	if (!strcmp(mpath, "/")) {
		strlcpy(cwd, dpath, PATH_MAX);
	} else {
		strlcpy(cwd, mpath, PATH_MAX);
		if (strcmp(dpath, "/"))
			strlcat(cwd, dpath, PATH_MAX);
	}
	vn_unlock(dvp);
	return 0;
}

int
sys_readlink(char *path, char *buf, size_t bufsize, ssize_t *size)
{
	int		error;
	struct dentry	*ddp;
	char		*name;
	struct dentry	*dp;
	struct vnode	*vp;
	struct iovec	vec;
	struct uio	uio;

	*size = 0;
	error = lookup(path, &ddp, &name);
	if (error) {
		return (error);
	}

	error = namei_last_nofollow(path, ddp, &dp);
	if (error) {
		drele(ddp);
		return (error);
	}

	if (dp->d_vnode->v_type != VLNK) {
		drele(dp);
		drele(ddp);
		return (EINVAL);
	}
	vec.iov_base	= buf;
	vec.iov_len	= bufsize;

	uio.uio_iov	= &vec;
	uio.uio_iovcnt	= 1;
	uio.uio_offset	= 0;
	uio.uio_resid	= bufsize;
	uio.uio_rw	= UIO_READ;

	vp = dp->d_vnode;
	vn_lock(vp);
	error = VOP_READLINK(vp, &uio);
	vn_unlock(vp);

	drele(dp);
	drele(ddp);

	if (error) {
		return (error);
	}

	*size = bufsize - uio.uio_resid;
	return (0);
}

/*
 * Check the validity of the members of a struct timeval.  As on Linux, any
 * tv_sec is valid: a time before 1970 is negative.
 */
static bool is_timeval_valid(const struct timeval *time)
{
    return time->tv_usec >= 0 && time->tv_usec < 1000000;
}

/*
 * Convert a timeval struct to a timespec one.
 */
static void convert_timeval(struct timespec &to, const struct timeval *from)
{
    if (from) {
        to.tv_sec = from->tv_sec;
        to.tv_nsec = from->tv_usec * 1000; // Convert microseconds to nanoseconds
    } else {
        clock_gettime(CLOCK_REALTIME, &to);
    }
}

static int handle_symlink_nofollow(const char *path, int flags, struct dentry **dpp)
{
    int error;
    char *_path = const_cast<char *>(path);
    if (flags & AT_SYMLINK_NOFOLLOW) {
        struct dentry *ddp;
        error = lookup(_path, &ddp, nullptr);
        if (error) {
            return error;
        }

        error = namei_last_nofollow(_path, ddp, dpp);
        if (ddp != nullptr) {
            drele(ddp);
        }
        if (error) {
            return error;
        }
    } else {
        error = namei(_path, dpp);
        if (error)
            return error;
    }
    return 0;
}

int
sys_utimes(char *path, const struct timeval times[2], int flags)
{
    int error;
    struct dentry *dp;
    struct timespec timespec_times[2];

    DPRINTF(VFSDB_SYSCALL, ("sys_utimes: path=%s\n", path));

    if (times && (!is_timeval_valid(&times[0]) || !is_timeval_valid(&times[1])))
        return EINVAL;

    // Convert each element of timeval array to the timespec type
    convert_timeval(timespec_times[0], times ? times + 0 : nullptr);
    convert_timeval(timespec_times[1], times ? times + 1 : nullptr);

    error = handle_symlink_nofollow(path, flags, &dp);
    if (error) {
        return error;
    }

    if (dp->d_mount->m_flags & MNT_RDONLY) {
        error = EROFS;
    } else {
        error = vn_settimes(dp->d_vnode, timespec_times);
    }

    drele(dp);
    return error;
}

/*
 * Check the validity of members of a struct timespec.  As on Linux, any
 * tv_sec is valid: a time before 1970 is negative.
 */
static bool is_timespec_valid(const struct timespec &time)
{
    return (time.tv_nsec >= 0 && time.tv_nsec <= 999999999) ||
           time.tv_nsec == UTIME_NOW ||
           time.tv_nsec == UTIME_OMIT;
}

void init_timespec(struct timespec &_times, const struct timespec *times)
{
    if (times == nullptr || times->tv_nsec == UTIME_NOW) {
        clock_gettime(CLOCK_REALTIME, &_times);
    } else {
        _times.tv_sec = times->tv_sec;
        _times.tv_nsec = times->tv_nsec;
    }
    return;
}

int
sys_utimensat(int dirfd, const char *pathname, const struct timespec times[2], int flags, bool syscall)
{
    int error;
    std::string ap;
    struct timespec timespec_times[2];
    extern struct task *main_task;
    struct dentry *dp;

    /* utimensat should return ENOENT when pathname is empty */
    if(pathname && pathname[0] == 0)
        return ENOENT;

    if (flags && !(flags & AT_SYMLINK_NOFOLLOW))
        return EINVAL;

    if (times && (!is_timespec_valid(times[0]) || !is_timespec_valid(times[1])))
        return EINVAL;

    init_timespec(timespec_times[0], times ? times + 0 : nullptr);
    init_timespec(timespec_times[1], times ? times + 1 : nullptr);

    if (pathname && pathname[0] == '/') {
	ap = pathname;
    } else if (dirfd == AT_FDCWD) {
	if (!pathname)
	    return EFAULT;
	ap = std::string(main_task->t_cwd) + "/" + pathname;
    } else {
        struct file *fp;
        fileref f(fileref_from_fd(dirfd));

        if (!f)
	    return EBADF;

	fp = f.get();

	if(!fp->f_dentry)
	    return EBADF;

	if (!syscall && !(fp->f_dentry->d_vnode->v_type & VDIR))
	    return ENOTDIR;

	if (pathname)
	    ap = dentry_path(fp->f_dentry.get()) + "/" + pathname;
	else
	    ap = dentry_path(fp->f_dentry.get());

	ap = std::string(fp->f_dentry->d_mount->m_path) + "/" + ap;
    }

    error = handle_symlink_nofollow(ap.c_str(), flags, &dp);
    if (error) {
        return error;
    }

    if (dp->d_mount->m_flags & MNT_RDONLY) {
        error = EROFS;
    } else {
        if (vn_access(dp->d_vnode, VWRITE)) {
            drele(dp);
            return EACCES;
        }
	    if (times &&
               (times[0].tv_nsec != UTIME_NOW || times[1].tv_nsec != UTIME_NOW) &&
               (times[0].tv_nsec != UTIME_OMIT || times[1].tv_nsec != UTIME_OMIT) &&
	       (!(dp->d_vnode->v_mode & ~VAPPEND))) {
	        drele(dp);
	        return EPERM;
	    }
        error = vn_settimes(dp->d_vnode, timespec_times);
    }

    drele(dp);
    return error;
}

int
sys_futimens(int fd, const struct timespec times[2])
{
    struct file *fp;

    fileref f(fileref_from_fd(fd));
    if (!f)
        return EBADF;

    fp = f.get();

    if (!fp->f_dentry)
        return EBADF;

    std::string pathname = std::string(fp->f_dentry->d_mount->m_path) + dentry_path(fp->f_dentry.get());
    auto error = sys_utimensat(AT_FDCWD, pathname.c_str(), times, 0, false);
    return error;
}

int
sys_fallocate(struct file *fp, int mode, loff_t offset, loff_t len)
{
    int error;
    struct vnode *vp;

    DPRINTF(VFSDB_SYSCALL, ("sys_fallocate: fp=%x", fp));

    if (!fp->f_dentry || !(fp->f_flags & FWRITE)) {
        return EBADF;
    }

    if (offset < 0 || len <= 0) {
        return EINVAL;
    }

    // Strange, but that's what Linux returns.
    if ((mode & FALLOC_FL_PUNCH_HOLE) && !(mode & FALLOC_FL_KEEP_SIZE)) {
        return ENOTSUP;
    }

    vp = fp->f_dentry->d_vnode;
    vn_lock(vp);

    // NOTE: It's not detected here whether or not the device underlying
    // the fs is a block device. It's up to the fs itself tell us whether
    // or not fallocate is supported. See below:
    if (vp->v_type != VREG && vp->v_type != VDIR) {
        error = ENODEV;
        goto ret;
    }

    // EOPNOTSUPP here means that the underlying file system
    // referred by vp doesn't support fallocate.
    if (!vp->v_op->vop_fallocate) {
        error = EOPNOTSUPP;
        goto ret;
    }

    error = VOP_FALLOCATE(vp, mode, offset, len);
ret:
    vn_unlock(vp);
    return error;
}

int
sys_chmod(const char *path, mode_t mode)
{
    int error;
    struct dentry *dp;
    DPRINTF(VFSDB_SYSCALL, ("sys_chmod: path=%s\n", path));
    error = namei(path, &dp);
    if (error)
        return error;
    if (dp->d_mount->m_flags & MNT_RDONLY) {
        error = EROFS;
    } else {
        error = vn_setmode(dp->d_vnode, mode);
    }
    drele(dp);
    return error;
}

int
sys_fchmod(int fd, mode_t mode)
{
    fileref f(fileref_from_fd(fd));
    if (!f)
        return EBADF;
    // Posix is ambivalent on what fchmod() should do on an fd that does not
    // refer to a real file. It suggests an implementation may (but not must)
    // fail EINVAL on a pipe, can behave in an "unspecified" manner on a
    // socket, and for a STREAM, it must succeed and do nothing. Linux seems
    // to just do the last thing (do nothing and succeed).
    if (!f->f_dentry) {
        return 0;
    }
    if (f->f_dentry->d_mount->m_flags & MNT_RDONLY) {
        return EROFS;
    } else {
        return vn_setmode(f->f_dentry->d_vnode, mode);
    }
}
