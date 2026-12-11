/*
 * Copyright (c) 2005-2008, Kohsuke Ohtani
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
 * vfs_vnode.c - vnode service
 */

#include <limits.h>
#include <unistd.h>
#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include <errno.h>
#include <sys/stat.h>
#include <unistd.h>

#include <osv/prex.h>
#include <osv/vnode.h>
#include <osv/export.h>
#include <osv/fork_arena.hh>
#include "vfs.h"

OSV_LIBSOLARIS_API
enum vtype iftovt_tab[16] = {
	VNON, VFIFO, VCHR, VNON, VDIR, VNON, VBLK, VNON,
	VREG, VNON, VLNK, VNON, VSOCK, VNON, VNON, VBAD,
};
OSV_LIBSOLARIS_API
int vttoif_tab[10] = {
	0, S_IFREG, S_IFDIR, S_IFBLK, S_IFCHR, S_IFLNK,
	S_IFSOCK, S_IFIFO, S_IFMT, S_IFMT
};

/*
 * Memo:
 *
 * Function   Ref count Lock
 * ---------- --------- ----------
 * vn_lock     *        Lock
 * vn_unlock   *        Unlock
 * vget        1        Lock
 * vput       -1        Unlock
 * vref       +1        *
 * vrele      -1        *
 */

#define VNODE_BUCKETS 32		/* size of vnode hash table */

/*
 * vnode table.
 * All active (opened) vnodes are stored on this hash table.
 * They can be accessed by its path name.
 */
static LIST_HEAD(vnode_hash_head, vnode) vnode_table[VNODE_BUCKETS];

/*
 * Global lock to access all vnodes and vnode table.
 * If a vnode is already locked, there is no need to
 * lock this global lock to access internal data.
 */
static mutex_t vnode_lock = MUTEX_INITIALIZER;
#define VNODE_LOCK()	mutex_lock(&vnode_lock)
#define VNODE_UNLOCK()	mutex_unlock(&vnode_lock)
#define VNODE_OWNED()	mutex_owned(&vnode_lock)

/*
 * Get the hash value from the mount point and path name.
 * XXX(hch): replace with a better hash for 64-bit pointers.
 */
static u_int
vn_hash(struct mount *mp, uint64_t ino)
{
	return (ino ^ (unsigned long)mp) & (VNODE_BUCKETS - 1);
}

/*
 * Returns the vnode for the specified mount point and inode with a new
 * reference, or nullptr. The vnode is NOT locked: the caller takes v_lock
 * after dropping VNODE_LOCK (see vget()).
 *
 * Locking: VNODE_LOCK must be held.
 */
struct vnode *
vn_lookup(struct mount *mp, uint64_t ino)
{
	struct vnode *vp;

	assert(VNODE_OWNED());
	LIST_FOREACH(vp, &vnode_table[vn_hash(mp, ino)], v_link) {
		if (vp->v_mount == mp && vp->v_ino == ino) {
			vp->v_refcnt++;
			return vp;
		}
	}
	return nullptr;		/* not found */
}

#ifdef DEBUG_VFS
static const char *
vn_path(struct vnode *vp)
{
	struct dentry *dp;

	if (LIST_EMPTY(&vp->v_names) == 1) {
		return (" ");
	}
	dp = LIST_FIRST(&vp->v_names);
	return (dp->d_path);
}
#endif

/*
 * Lock vnode
 */
void
vn_lock(struct vnode *vp)
{
	ASSERT(vp);
	ASSERT(vp->v_refcnt > 0);

#ifdef DEBUG_VFS
	/*
	 * Lock-order check with teeth (see the ordering note in vfs_dentry.cc):
	 * the VFS order is vnode lock -> dentry chain lock, never the reverse.
	 * Taking a vnode lock while already holding a chain lock is the
	 * AB-BA inversion that deadlocked drele() against namei().
	 */
	ASSERT(!vfs_dentry_hash_lock_held());
#endif

	mutex_lock(&vp->v_lock);
	vp->v_nrlocks++;
	DPRINTF(VFSDB_VNODE, ("vn_lock:   %s\n", vn_path(vp)));
}

/*
 * Unlock vnode
 */
void
vn_unlock(struct vnode *vp)
{
	ASSERT(vp);
	ASSERT(vp->v_refcnt > 0);
	ASSERT(vp->v_nrlocks > 0);

	vp->v_nrlocks--;
	mutex_unlock(&vp->v_lock);
	DPRINTF(VFSDB_VNODE, ("vn_lock:   %s\n", vn_path(vp)));
}

/*
 * Allocate new vnode for specified path.
 * Increment its reference count and lock it.
 * Returns 1 if vnode was found in cache; otherwise returns 0.
 */
OSV_LIBSOLARIS_API int
vget(struct mount *mp, uint64_t ino, struct vnode **vpp)
{
	struct vnode *vp;
	int error;

	*vpp = nullptr;

	DPRINTF(VFSDB_VNODE, ("vget %LLu\n", ino));

	VNODE_LOCK();

	vp = vn_lookup(mp, ino);
	if (vp) {
		VNODE_UNLOCK();
		/*
		 * Lock it only after dropping VNODE_LOCK. vput() and other
		 * holders of v_lock take VNODE_LOCK, so sleeping on v_lock
		 * with VNODE_LOCK held can deadlock. The reference taken in
		 * vn_lookup() keeps the vnode alive: a vnode is unhashed
		 * under VNODE_LOCK in the same step that drops its last
		 * reference, so a hashed vnode always has one.
		 */
		mutex_lock(&vp->v_lock);
		vp->v_nrlocks++;
		*vpp = vp;
		return 1;
	}

	// A vnode is shared filesystem cache infrastructure inherited across
	// fork().  If it lived in the COW fork arena, the child's first write to
	// it -- e.g. locking v_lock during a file read done while servicing a
	// demand fault -- would take a COW write fault nested inside the page-fault
	// handler (fatal).  Allocate it (and its fs-private v_data via VFS_VGET) on
	// the identity kernel heap so it is shared verbatim across address spaces.
#if CONF_fork
	fork_arena::kernel_heap_scope kh;
#endif
	if (!(vp = new vnode())) {
		VNODE_UNLOCK();
		return 0;
	}

	LIST_INIT(&vp->v_names);
	vp->v_ino = ino;
	vp->v_mount = mp;
	vp->v_refcnt = 1;
	vp->v_op = mp->m_op->vfs_vnops;
	vp->v_nrlocks = 0;
	vp->v_flags = 0;
	vp->v_data = nullptr;

	/*
	 * Request to allocate fs specific data for vnode.
	 */
	if ((error = VFS_VGET(mp, vp)) != 0) {
		VNODE_UNLOCK();
		delete vp;
		return error;
	}
	vfs_busy(vp->v_mount);
	mutex_lock(&vp->v_lock);
	vp->v_nrlocks++;

	LIST_INSERT_HEAD(&vnode_table[vn_hash(mp, ino)], vp, v_link);
	VNODE_UNLOCK();

	*vpp = vp;

	return 0;
}

/*
 * Unlock vnode and decrement its reference count.
 */
void
vput(struct vnode *vp)
{
	ASSERT(vp);
	ASSERT(vp->v_nrlocks > 0);
	ASSERT(vp->v_refcnt > 0);
	DPRINTF(VFSDB_VNODE, ("vput: ref=%d %s\n", vp->v_refcnt, vn_path(vp)));

	VNODE_LOCK();
	vp->v_refcnt--;
	if (vp->v_refcnt > 0) {
	    VNODE_UNLOCK();
		vn_unlock(vp);
		return;
	}
	LIST_REMOVE(vp, v_link);
	VNODE_UNLOCK();

	/*
	 * Deallocate fs specific vnode data
	 */
	if (vp->v_op->vop_inactive)
		VOP_INACTIVE(vp);
	vfs_unbusy(vp->v_mount);
	vp->v_nrlocks--;
	ASSERT(vp->v_nrlocks == 0);
	mutex_unlock(&vp->v_lock);
	delete vp;
}

/*
 * Increment the reference count on an active vnode.
 */
void
vref(struct vnode *vp)
{
	ASSERT(vp);
	ASSERT(vp->v_refcnt > 0);	/* Need vget */

	VNODE_LOCK();
	DPRINTF(VFSDB_VNODE, ("vref: ref=%d\n", vp->v_refcnt));
	vp->v_refcnt++;
	VNODE_UNLOCK();
}

/*
 * Decrement the reference count of the vnode.
 * Any code in the system which is using vnode should call vrele()
 * when it is finished with the vnode.
 * If count drops to zero, call inactive routine and return to freelist.
 */
OSV_LIBSOLARIS_API void
vrele(struct vnode *vp)
{
	ASSERT(vp);
	ASSERT(vp->v_refcnt > 0);

	VNODE_LOCK();
	DPRINTF(VFSDB_VNODE, ("vrele: ref=%d\n", vp->v_refcnt));
	vp->v_refcnt--;
	if (vp->v_refcnt > 0) {
		VNODE_UNLOCK();
		return;
	}
	LIST_REMOVE(vp, v_link);
	VNODE_UNLOCK();

	/*
	 * Deallocate fs specific vnode data
	 */
	if (vp->v_op && vp->v_op->vop_inactive)
		VOP_INACTIVE(vp);
	vfs_unbusy(vp->v_mount);
	delete vp;
}

/*
 * Remove all vnode in the vnode table for unmount.
 */
void
vflush(struct mount *mp)
{
}

int
vn_stat(struct vnode *vp, struct stat *st)
{
	struct vattr vattr;
	struct vattr *vap;
	mode_t mode;
	int error;

	vap = &vattr;

	memset(st, 0, sizeof(struct stat));

	memset(vap, 0, sizeof(struct vattr));

	error = VOP_GETATTR(vp, vap);
	if (error)
		return error;

	st->st_ino = (ino_t)vap->va_nodeid;
	st->st_size = vap->va_size;
	mode = vap->va_mode;
	switch (vp->v_type) {
	case VREG:
		mode |= S_IFREG;
		break;
	case VDIR:
		mode |= S_IFDIR;
		break;
	case VBLK:
		mode |= S_IFBLK;
		break;
	case VCHR:
		mode |= S_IFCHR;
		break;
	case VLNK:
		mode |= S_IFLNK;
		break;
	case VSOCK:
		mode |= S_IFSOCK;
		break;
	case VFIFO:
		mode |= S_IFIFO;
		break;
	default:
		return EBADF;
	};
	st->st_mode = mode;
	st->st_nlink = vap->va_nlink;
	st->st_blksize = BSIZE;
	/* Sparse files: use the filesystem's count when it gives one. */
	st->st_blocks = (vap->va_mask & AT_NBLOCKS) ? vap->va_nblocks :
	    vap->va_size / S_BLKSIZE;
	/*
	 * Applications run as one user, and every file is created owned by
	 * uid 0, so a file owned by uid 0 belongs to that user (see --uid).
	 * A file with another stored owner keeps it.
	 */
	st->st_uid = vap->va_uid ? vap->va_uid : getuid();
	st->st_gid = vap->va_gid;
	st->st_dev = vap->va_fsid;
	if (vp->v_type == VCHR || vp->v_type == VBLK)
		st->st_rdev = vap->va_rdev;

	st->st_atim = vap->va_atime;
	st->st_mtim = vap->va_mtime;
	st->st_ctim = vap->va_ctime;

	return 0;
}

/*
 * Set access and modification times of the vnode
 */
int
vn_settimes(struct vnode *vp, struct timespec times[2])
{
    struct vattr vattr;
    struct vattr *vap;
    int error;

    vap = &vattr;
    memset(vap, 0, sizeof(struct vattr));

    vap->va_atime = times[0];
    vap->va_mtime = times[1];
    vap->va_mask = ((times[0].tv_nsec == UTIME_OMIT) ? 0 : AT_ATIME)
                    | ((times[1].tv_nsec == UTIME_OMIT) ? 0 : AT_MTIME);
    vn_lock(vp);
    error = VOP_SETATTR(vp, vap);
    vn_unlock(vp);

    return error;
}

/*
 * Set chmod permissions on the vnode.
 */
int
vn_setmode(struct vnode *vp, mode_t new_mode)
{
    struct vattr vattr;
    memset(&vattr, 0, sizeof(vattr));
    vattr.va_mode = new_mode;
    vattr.va_mask = AT_MODE;
    vn_lock(vp);
    int error = VOP_SETATTR(vp, &vattr);
    if (!error)
        vp->v_mode = new_mode;
    vn_unlock(vp);
    return error;
}

/*
 * Check permission on vnode pointer.
 */
int
vn_access(struct vnode *vp, int flags)
{
	int error = 0;

	if (vp->v_op->vop_access) {
		if ((flags & VWRITE) && (vp->v_mount->m_flags & MNT_RDONLY))
			return EROFS;
		return vp->v_op->vop_access(vp, flags);
	}
	/*
	 * Everything in OSv has the superuser's access to files, whatever user
	 * id --uid made applications see: it may read and write a file whatever
	 * its mode bits, but may execute it only if some execute bit is set.
	 */
	if ((flags & VEXEC) && (vp->v_mode & 0111) == 0) {
		error = EACCES;
		goto out;
	}
	if (flags & VWRITE) {
		if (vp->v_mount->m_flags & MNT_RDONLY) {
			error = EROFS;
			goto out;
		}
	}
 out:
	return error;
}

#ifdef DEBUG_VFS
/*
 * Dump all all vnode.
 */
void
vnode_dump(void)
{
	int i;
	struct vnode *vp;
	struct mount *mp;
	char type[][6] = { "VNON ", "VREG ", "VDIR ", "VBLK ", "VCHR ",
			   "VLNK ", "VSOCK", "VFIFO" };

	VNODE_LOCK();
	kprintf("Dump vnode\n");
	kprintf(" vnode    mount    type  refcnt blkno    path\n");
	kprintf(" -------- -------- ----- ------ -------- ------------------------------\n");

	for (i = 0; i < VNODE_BUCKETS; i++) {
	        LIST_FOREACH(vp, &vnode_table[i], v_link) {
			mp = vp->v_mount;

			kprintf(" %08x %08x %s %6d %8d %s%s\n", (u_long)vp,
				(u_long)mp, type[vp->v_type], vp->v_refcnt,
				(strlen(mp->m_path) == 1) ? "\0" : mp->m_path,
				vn_path(vp));
		}
	}
	kprintf("\n");
	VNODE_UNLOCK();
}
#endif

int
vop_nullop(void)
{
	return 0;
}

int
vop_einval(void)
{
	return EINVAL;
}

int
vop_eperm(void)
{
	return EPERM;
}

int
vop_erofs(void)
{
	return EROFS;
}

/*
 * vnode_init() is called once (from vfs_init)
 * in initialization.
 */
void
vnode_init(void)
{
	int i;

	for (i = 0; i < VNODE_BUCKETS; i++)
		LIST_INIT(&vnode_table[i]);
}

void vn_add_name(struct vnode *vp, struct dentry *dp)
{
	vn_lock(vp);
	LIST_INSERT_HEAD(&vp->v_names, dp, d_names_link);
	vn_unlock(vp);
}

void vn_del_name(struct vnode *vp, struct dentry *dp)
{
	vn_lock(vp);
	LIST_REMOVE(dp, d_names_link);
	vn_unlock(vp);
}

