/*
 * Copyright (C) 2013 Cloudius Systems, Ltd.
 *
 * This work is open source software, licensed under the terms of the
 * BSD license as described in the LICENSE file in the top-level directory.
 */


#include <fcntl.h>
#include <sys/stat.h>
#include <osv/file.h>
#include <osv/poll.h>
#include <fs/vfs/vfs.h>
#include <osv/vfs_file.hh>
#include <osv/mmu.hh>
#include <osv/pagecache.hh>

vfs_file::vfs_file(unsigned flags)
	: file(flags, DTYPE_VNODE)
{
}

int vfs_file::close()
{
	auto fp = this;
	struct vnode *vp = fp->f_dentry->d_vnode;
	int error;

	vn_lock(vp);
	error = VOP_CLOSE(vp, fp);
	vn_unlock(vp);

	if (error)
		return error;

	fp->f_dentry.reset();
	return 0;
}

int vfs_file::read(struct uio *uio, int flags)
{
	auto fp = this;
	int ioflags = (fp->f_flags & O_NONBLOCK) ? IO_NONBLOCK : 0;
	struct vnode *vp = fp->f_dentry->d_vnode;
	int error;
	size_t count;
	ssize_t bytes;

	bytes = uio->uio_resid;

	/*
	 * Block devices carry no mutable per-vnode state that VOP_READ touches,
	 * and the block layer below (bdev_read -> strategy -> driver) is already
	 * thread-safe and asynchronous. Holding the exclusive per-vnode mutex
	 * across the whole synchronous VOP_READ (which blocks in bio_wait)
	 * serializes every concurrent pread on a shared fd, pinning throughput at
	 * the queue-depth-1 value. A pread supplies its own offset (FOF_OFFSET),
	 * so there is no fp->f_offset to protect: skip the lock and let N callers
	 * keep N requests in flight. The FOF_OFFSET==0 path still shares
	 * fp->f_offset, so it keeps the lock.
	 */
	if (vp->v_type == VBLK && (flags & FOF_OFFSET) != 0)
		return VOP_READ(vp, fp, uio, ioflags);

	vn_lock(vp);
	if ((flags & FOF_OFFSET) == 0)
		uio->uio_offset = fp->f_offset;

	error = VOP_READ(vp, fp, uio, ioflags);
	if (!error) {
		count = bytes - uio->uio_resid;
		if ((flags & FOF_OFFSET) == 0)
			fp->f_offset += count;
	}
	vn_unlock(vp);

	return error;
}


// The filesystem's write for this open file: vop_write_file if it has one,
// else the vnode-only vop_write.
static int write_file(struct vnode *vp, vfs_file *fp, struct uio *uio,
		      int ioflags)
{
	if (vp->v_op->vop_write_file)
		return vp->v_op->vop_write_file(vp, fp, uio, ioflags);
	return VOP_WRITE(vp, uio, ioflags);
}

int vfs_file::write(struct uio *uio, int flags)
{
	auto fp = this;
	struct vnode *vp = fp->f_dentry->d_vnode;
	int ioflags = (fp->f_flags & O_NONBLOCK) ? IO_NONBLOCK : 0;
	int error;
	ssize_t bytes;

	bytes = uio->uio_resid;

	/*
	 * See vfs_file::read: a pwrite to a block device supplies its own offset
	 * and the block layer is thread-safe, so drop the per-vnode mutex that
	 * would otherwise serialize concurrent pwrites and cap queue depth at 1.
	 * O_APPEND cannot apply to a block device, so the ioflags computed below
	 * are irrelevant here.
	 */
	if (vp->v_type == VBLK && (flags & FOF_OFFSET) != 0) {
		if (fp->f_flags & (O_DSYNC|O_SYNC))
			ioflags |= IO_SYNC;
		return write_file(vp, fp, uio, ioflags);
	}

	vn_lock(vp);

	if (fp->f_flags & O_APPEND)
		ioflags |= IO_APPEND;
	if (fp->f_flags & (O_DSYNC|O_SYNC))
		ioflags |= IO_SYNC;

	if ((flags & FOF_OFFSET) == 0)
	        uio->uio_offset = fp->f_offset;

	error = write_file(vp, fp, uio, ioflags);
	if (!error && (flags & FOF_OFFSET) == 0) {
		/*
		 * With O_APPEND a filesystem writes at the end of the file, not
		 * at f_offset, and leaves uio_offset after the data it wrote,
		 * where the file offset must be, as on Linux. A device ignores
		 * O_APPEND: uio_offset is where its write ended, or where it
		 * started for a device that does not move it (/dev/null).
		 */
		if (ioflags & IO_APPEND)
			fp->f_offset = uio->uio_offset;
		else
			fp->f_offset += bytes - uio->uio_resid;
	}

	vn_unlock(vp);
	return error;
}

int vfs_file::ioctl(u_long com, void *data)
{
	auto fp = this;
	struct vnode *vp = fp->f_dentry->d_vnode;
	int error;

	vn_lock(vp);
	error = VOP_IOCTL(vp, fp, com, data);
	vn_unlock(vp);

	return error;
}

int vfs_file::stat(struct stat *st)
{
	auto fp = this;
	struct vnode *vp = fp->f_dentry->d_vnode;
	int error;

	vn_lock(vp);
	error = vn_stat(vp, st);
	vn_unlock(vp);

	return error;
}

int vfs_file::poll(int events)
{
	return poll_no_poll(events);
}

int vfs_file::truncate(off_t len)
{
	// somehow this is handled outside file ops
	abort();
}

int vfs_file::chmod(mode_t mode)
{
	// somehow this is handled outside file ops
	abort();
}

bool vfs_file::map_page(uintptr_t off, mmu::hw_ptep<0> ptep, mmu::pt_element<0> pte, bool write, bool shared)
{
    return pagecache::get(this, off, ptep, pte, write, shared);
}

bool vfs_file::put_page(void *addr, uintptr_t off, mmu::hw_ptep<0> ptep)
{
    return pagecache::release(this, addr, off, ptep);
}

void vfs_file::sync(off_t start, off_t end)
{
    // pagecache::sync() now reports writeback errors by return value rather
    // than throwing; the munmap/msync path (mmu::file_vma::sync) surfaces any
    // error via its own sys_fsync() tail, so no caller depends on a throw here.
    (void) pagecache::sync(this, start, end);
}

// Locking: VOP_CACHE will call into the filesystem, and that can trigger an
// eviction that will hold the mmu-side lock that protects the mappings
// Always follow that order. We however can't just get rid of the mmu-side lock,
// because not all invalidations will be synchronous.
int vfs_file::read_page_from_cache(void* key, off_t offset)
{
    struct vnode *vp = f_dentry->d_vnode;

    iovec io[1];

    io[0].iov_base = key;
    uio data;
    data.uio_iov = io;
    data.uio_iovcnt = 1;
    data.uio_offset = offset;
    data.uio_resid = mmu::page_size;
    data.uio_rw = UIO_READ;

    vn_lock(vp);
    assert(VOP_CACHE(vp, this, &data) == 0);
    vn_unlock(vp);

    return (data.uio_resid != 0) ? -1 : 0;
}

std::unique_ptr<mmu::file_vma> vfs_file::mmap(addr_range range, unsigned flags, unsigned perm, off_t offset)
{
	auto fp = this;
	struct vnode *vp = fp->f_dentry->d_vnode;
	if (!vp->v_op->vop_cache || (vp->v_size < (off_t)mmu::page_size)) {
		return mmu::default_file_mmap(this, range, flags, perm, offset);
	}
	return mmu::map_file_mmap(this, range, flags, perm, offset);
}
