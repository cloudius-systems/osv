/*
 * Copyright (C) 2014 Cloudius Systems, Ltd.
 *
 * This work is open source software, licensed under the terms of the
 * BSD license as described in the LICENSE file in the top-level directory.
 */

#ifndef _OSV_DENTRY_H
#define _OSV_DENTRY_H 1

#include <osv/mutex.h>
#include <bsd/sys/sys/queue.h>

struct vnode;

struct dentry {
	LIST_ENTRY(dentry) d_link;	/* link for hash list */
	int		d_refcnt;	/* reference count */
	char		*d_path;	/* pointer to path in fs */
	struct vnode	*d_vnode;
	struct mount	*d_mount;
	struct dentry   *d_parent; /* pointer to parent */
	LIST_ENTRY(dentry) d_names_link; /* link fo vnode::d_names */
	mutex_t		d_lock;
	LIST_HEAD(, dentry) d_children;
	LIST_ENTRY(dentry) d_children_link;
	/*
	 * Index of the hash chain d_link currently sits on, so a dentry can be
	 * unlinked under the correct per-chain lock without recomputing a hash
	 * from d_path (which may already have been replaced by a rename).
	 * Maintained by fs/vfs/vfs_dentry.cc; see the locking note there.
	 */
	unsigned	d_hash_index;
};

#if defined(__cplusplus) && !defined(USE_C_INTERFACE)

#include <boost/intrusive_ptr.hpp>
#include <string>

using dentry_ref = boost::intrusive_ptr<dentry>;

// Returns a copy of dp's d_path.  A rename replaces d_path and frees the old
// string only after the RCU readers that may still see it are done, so code
// that holds a reference to dp, but not the vnode lock of the rename that may
// be replacing its path, must read d_path only through this function.
std::string dentry_path(struct dentry *dp);

extern "C" {
    void dref(struct dentry* dp);
    void drele(struct dentry* dp);
};

inline void intrusive_ptr_add_ref(dentry* dp) { dref(dp); }
inline void intrusive_ptr_release(dentry* dp) { drele(dp); }

#endif

#endif /* _OSV_DENTRY_H */
