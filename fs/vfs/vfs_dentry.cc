/*
 * Copyright (C) 2014 Cloudius Systems, Ltd.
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

#include <string.h>
#include <stdlib.h>
#include <sys/param.h>
#include <atomic>
#include <string>
#include <vector>
#include <memory>

#include <osv/dentry.h>
#include <osv/vnode.h>
#include <osv/rcu.hh>
#include <osv/fork_arena.hh>
#include "vfs.h"

#define DENTRY_BUCKETS 32

/*
 * The "fake" chain that dentry_remove() parks unlinked-but-still-referenced
 * dentries on is just one more chain, so give it a slot in the same array and
 * it gets a lock by the same rule as every other chain.
 */
#define DENTRY_FAKE_INDEX  DENTRY_BUCKETS
#define DENTRY_CHAINS      (DENTRY_BUCKETS + 1)

static LIST_HEAD(dentry_hash_head, dentry) dentry_hash_table[DENTRY_CHAINS];

/*
 * LOCK ORDERING RULE (whole VFS):
 *
 *     vnode lock (vn_lock)  ->  any dentry chain lock
 *
 * and NEVER the reverse.  namei() establishes this direction: it holds
 * vn_lock(dvp) across dentry_lookup()/dentry_alloc() (vfs_lookup.cc), both of
 * which take a chain lock inside.  Therefore no code may call anything that
 * takes a vnode lock while holding a chain lock.  Splitting one lock into
 * several does not change this: a per-chain lock inverts against vn_lock
 * exactly as the single global one did.
 *
 * Inverting it deadlocks: a namei() holding vn_lock and waiting for a chain
 * lock, against a thread holding that chain lock and waiting for vn_lock,
 * leaves neither able to proceed.  Reaching that state needs two distinct
 * dentries aliasing one vnode, which rename() can produce: sys_rename() holds
 * vn_lock(vp1) across the destination lookup and the following
 * dentry_move()/dentry_remove(), and vp1 may be any vnode type.
 *
 * A chain lock does not call into the vnode layer.  Keep it that way, and do
 * not allocate while holding one.  dentry_move() does nest dentry->d_lock
 * under the chain locks (via dentry_pin_descendants()); that direction is
 * consistent at every site, and d_lock is never held while taking a chain
 * lock.  dentry_move_lock (see its definition) comes between the vnode
 * locks and the chain locks.
 *
 * MULTI-CHAIN OPERATIONS.  Most sites touch exactly one chain, which is the
 * point of the split.  Two do not, and both are handled explicitly rather
 * than assumed independent:
 *
 *   - dentry_move() unlinks dp from the chain for its old path, re-inserts it
 *     on the chain for the new path, and moves every live descendant of dp
 *     from whatever chain it is on to the one for its new path.  It
 *     therefore takes ALL chain locks (dentry_lock_all), in ascending index
 *     order.
 *   - dentry_remove() moves a dentry from its hash chain to the fake chain,
 *     i.e. two chains, so it locks both, again in ascending index order.
 *
 * Ascending-index acquisition is what keeps chain-vs-chain lock order safe.
 * d_hash_index records which chain a dentry is currently on, so an unlink can
 * find the right lock without rehashing a d_path that a rename may already
 * have replaced.
 */
static mutex dentry_chain_lock[DENTRY_CHAINS];

static mutex *chain_mutex(unsigned index)
{
    return &dentry_chain_lock[index];
}

#ifdef DEBUG_VFS
/*
 * Teeth for the ordering rule above: vn_lock() asserts that the caller does not
 * already hold any dentry chain lock.  Note that DEBUG_VFS is not enabled in a
 * default build (see vfs.h), so this only has effect when it is turned on
 * deliberately.
 */
bool vfs_dentry_hash_lock_held(void)
{
    for (auto& m : dentry_chain_lock) {
        if (m.owned()) {
            return true;
        }
    }
    return false;
}
#endif

/*
 * Chain lock accessors, which keep the chain locks' acquisitions easy to find.
 * They don't check the ordering rule above; vn_lock() does, under DEBUG_VFS.
 */
static void dentry_lock(unsigned index)
{
    mutex_lock(chain_mutex(index));
}

static void dentry_unlock(unsigned index)
{
    mutex_unlock(chain_mutex(index));
}

/*
 * Lock every chain, ascending.  Used only by dentry_move(), which can touch an
 * unbounded set of chains (dp's old chain, its new chain, and one per live
 * descendant), and which every successful rename() calls.  Lock-all is the
 * coarse option.  If rename ever shows up hot, narrow it to the union of
 * chains actually touched, collected under d_lock first.
 */
static void dentry_lock_all(void)
{
    for (unsigned i = 0; i < DENTRY_CHAINS; i++) {
        dentry_lock(i);
    }
}

static void dentry_unlock_all(void)
{
    for (unsigned i = DENTRY_CHAINS; i > 0; i--) {
        dentry_unlock(i - 1);
    }
}

/*
 * Lock the chain a dentry is currently on, and return its index.
 *
 * d_hash_index must be read to know which lock to take, but it is itself only
 * stable under that lock, and dentry_move()/dentry_remove() can move a dentry
 * between chains.  So read, lock, then re-check: if the index changed while we
 * were acquiring, we locked the wrong chain -- drop it and retry.  Converges
 * because a dentry's chain only changes on rename/unlink, not in a loop.
 */
static unsigned dentry_lock_chain_of(struct dentry *dp)
{
    for (;;) {
        unsigned index = dp->d_hash_index;
        dentry_lock(index);
        if (dp->d_hash_index == index) {
            return index;
        }
        dentry_unlock(index);
    }
}

/*
 * Get the hash value from the mount point and path name.
 * XXX: replace with a better hash for 64-bit pointers.
 */
static u_int
dentry_hash(struct mount *mp, const char *path)
{
    u_int val = 0;

    if (path) {
        while (*path) {
            val = ((val << 5) + val) + *path++;
        }
    }
    return (val ^ (unsigned long) mp) & (DENTRY_BUCKETS - 1);
}


/*
 * Serializes dentry_move(), and with it every change of a d_path after
 * dentry_alloc(), and every change of a d_parent after dentry_alloc()
 * returns. A rename of a directory changes its descendants' paths too,
 * holding none of their vnode locks, so without it the renames of a
 * directory and of one of its descendants could change the same path at
 * once. With it held, d_path and d_parent can be read without a chain lock;
 * readers that hold neither copy d_path with dentry_path(). Lock order: the
 * vnode locks that sys_rename() and namei() hold, then dentry_move_lock,
 * then the chain locks. Nothing that takes a vnode lock, such as the last
 * drele() of a dentry, may run with it held.
 */
static mutex dentry_move_lock;

/*
 * dentry_move() increments this, with dentry_move_lock held, before it pins
 * the descendants of the renamed directory and again after it has given them
 * their new paths; so it is odd while a rename is between the two. The
 * pinning and the path changes are made with every chain lock held, so a
 * dentry_alloc() that holds one chain lock and sees the same even value that
 * it saw before it read the parent's path knows that no rename has changed
 * that path since, and that any later rename will find the new dentry on its
 * parent's children list.
 */
static std::atomic<unsigned> dentry_move_seq;

/* Whether path is parent_path followed by name. */
static bool dentry_is_child_path(const char *parent_path, const char *name,
                                 const char *path)
{
    if (strcmp(parent_path, "/")) {
        size_t len = strlen(parent_path);
        if (strncmp(path, parent_path, len) || path[len] != '/') {
            return false;
        }
        path += len + 1;
    } else if (*path++ != '/') {
        return false;
    }
    return !strcmp(path, name);
}

/*
 * With chain index, the chain of dp->d_path, locked: return a dentry that
 * already has dp's path, with a new reference, or else put dp on that chain
 * and on parent_dp's children list. The caller holds a reference to
 * parent_dp for dp.
 */
static struct dentry *dentry_insert_child(struct dentry *dp,
    struct dentry *parent_dp, unsigned index)
{
    struct dentry *e;
    LIST_FOREACH(e, &dentry_hash_table[index], d_link) {
        if (e->d_mount == dp->d_mount && !strncmp(e->d_path, dp->d_path, PATH_MAX)) {
            e->d_refcnt++;
            return e;
        }
    }
    dp->d_hash_index = index;
    LIST_INSERT_HEAD(&dentry_hash_table[index], dp, d_link);
    WITH_LOCK(parent_dp->d_lock) {
        // Insert dp into its parent's children list.
        LIST_INSERT_HEAD(&parent_dp->d_children, dp, d_children_link);
    }
    dp->d_parent = parent_dp;
    return nullptr;
}

struct dentry *
dentry_alloc(struct dentry *parent_dp, struct vnode *vp, const char *path)
{
    struct mount *mp = vp->v_mount;
    // A dentry is shared filesystem cache infrastructure inherited across
    // fork(); keep it off the COW fork arena (see the note in vget) so the
    // child never COW-faults on it while servicing a demand fault.
#if CONF_fork
    fork_arena::kernel_heap_scope kh;
#endif
    struct dentry *dp = (dentry*)calloc(sizeof(*dp), 1);

    if (!dp) {
        return nullptr;
    }

    vref(vp);

    dp->d_refcnt = 1;
    dp->d_vnode = vp;
    dp->d_mount = mp;
    dp->d_path = strdup(path);
    LIST_INIT(&dp->d_children);

    // Outside dentry_move_lock and the chain locks, as it takes the vnode
    // lock.
    vn_add_name(vp, dp);

    if (!parent_dp) {
        unsigned index = dentry_hash(mp, dp->d_path);
        dentry_lock(index);
        dp->d_hash_index = index;
        LIST_INSERT_HEAD(&dentry_hash_table[index], dp, d_link);
        dentry_unlock(index);
        return dp;
    }

    // dp's path must be its parent's path followed by the last component of
    // path, and dp must be on the parent's children list before a rename
    // changes the parent's path. Otherwise that rename leaves dp with a path
    // under the old name: a namei() that raced the rename of a directory
    // above parent_dp built path from the name that directory had before.
    // Such a namei() also looked up the old path, and could miss a dentry
    // that already has the new one; return that one instead of making a
    // second dentry for the same name.
    //
    // Usually path is right and no rename is running: then hold just the
    // chain lock of path, and check with dentry_move_seq that no rename
    // overlapped. Otherwise build the path again, with dentry_move_lock held.
    const char *name = strrchr(path, '/');
    name = name ? name + 1 : path;
    // Here, and not with a chain lock held, as it takes the parent's chain
    // lock. The caller's reference keeps parent_dp alive.
    dref(parent_dp);
    struct dentry *existing = nullptr;
    bool inserted = false;
    unsigned seq = dentry_move_seq.load(std::memory_order_acquire);
    if (!(seq & 1)) {
        bool same;
        WITH_LOCK(osv::rcu_read_lock) {
            same = dentry_is_child_path(
                __atomic_load_n(&parent_dp->d_path, __ATOMIC_ACQUIRE), name, dp->d_path);
        }
        if (same) {
            unsigned index = dentry_hash(mp, dp->d_path);
            dentry_lock(index);
            if (dentry_move_seq.load(std::memory_order_relaxed) == seq) {
                existing = dentry_insert_child(dp, parent_dp, index);
                inserted = true;
            }
            dentry_unlock(index);
        }
    }
    char *old_path = nullptr;
    if (!inserted) {
        WITH_LOCK(dentry_move_lock) {
            if (!dentry_is_child_path(parent_dp->d_path, name, dp->d_path)) {
                std::string full = strcmp(parent_dp->d_path, "/") ?
                    std::string(parent_dp->d_path) + "/" + name : std::string("/") + name;
                // dp is already on the vnode's list of names, so readers
                // can see its path.
                old_path = dp->d_path;
                __atomic_store_n(&dp->d_path, strdup(full.c_str()), __ATOMIC_RELEASE);
            }
            unsigned index = dentry_hash(mp, dp->d_path);
            dentry_lock(index);
            existing = dentry_insert_child(dp, parent_dp, index);
            dentry_unlock(index);
        }
    }
    if (old_path) {
        osv::rcu_dispose(static_cast<void*>(old_path));
    }
    if (existing) {
        drele(parent_dp);
        vn_del_name(vp, dp);
        vrele(vp);
        osv::rcu_dispose(static_cast<void*>(dp->d_path));
        free(dp);
        return existing;
    }
    return dp;
};

struct dentry *
dentry_lookup(struct mount *mp, const char *path)
{
    struct dentry *dp;

    unsigned index = dentry_hash(mp, path);
    dentry_lock(index);
    LIST_FOREACH(dp, &dentry_hash_table[index], d_link) {
        if (dp->d_mount == mp && !strncmp(dp->d_path, path, PATH_MAX)) {
            dp->d_refcnt++;
            dentry_unlock(index);
            return dp;
        }
    }
    dentry_unlock(index);
    return nullptr;                /* not found */
}

/*
 * Pin dp's live descendants, in breadth-first order, as many as fit in the
 * capacity of descendants (it never reallocates, so this doesn't allocate),
 * and return how many there are. Children of a descendant that didn't fit
 * aren't counted. Called with every chain lock held: d_refcnt needs the lock
 * of its dentry's chain.
 */
static size_t dentry_pin_descendants(struct dentry *dp,
    std::vector<struct dentry*>& descendants)
{
    size_t found = 0;
    for (size_t i = 0; ; i++) {
        struct dentry *d = i == 0 ? dp : descendants[i - 1];
        WITH_LOCK(d->d_lock) {
            struct dentry *c;
            LIST_FOREACH(c, &d->d_children, d_children_link) {
                // A count of 0 means that drele() is freeing c, and has
                // already taken it off the hash table.
                if (c->d_refcnt == 0) {
                    continue;
                }
                found++;
                if (descendants.size() < descendants.capacity()) {
                    c->d_refcnt++;
                    descendants.push_back(c);
                }
            }
        }
        if (i == descendants.size()) {
            return found;
        }
    }
}

/*
 * Whether dp, which is pinned, is on a hash chain (and not on the fake
 * chain). Called with dp's chain lock held.
 */
static bool dentry_hashed(struct dentry *dp)
{
    return dp->d_hash_index != DENTRY_FAKE_INDEX;
}

/*
 * The part of dentry_move() that runs with dentry_move_lock held, once dp's
 * live descendants are pinned. Adds the paths it replaces to old_paths, for
 * the caller to free, and returns dp's old parent, whose reference the
 * caller drops.
 */
static struct dentry *dentry_move_locked(struct dentry *dp,
    struct dentry *parent_dp, const char *name,
    const std::vector<struct dentry*>& descendants,
    std::vector<char*>& old_paths)
{
    // Like dentry_alloc, the new paths of dp and its descendants are shared
    // dentry-cache infrastructure inherited across fork(); keep them off the
    // COW fork arena so any address space can free them.  A rename from a
    // forked process (e.g. PG WAL-segment recycling during a checkpoint)
    // must not leave a d_path in that process's COW-private arena: the last
    // drele() of the dentry may run in AS0 or in another process, and the
    // RCU-deferred free of a path that a later rename replaces runs in a
    // kernel thread.
#if CONF_fork
    fork_arena::kernel_heap_scope kh;
#endif
    struct dentry *old_pdp = dp->d_parent;
    char *old_path = dp->d_path;

    if (old_pdp) {
        WITH_LOCK(old_pdp->d_lock) {
            // Remove dp from its old parent's children list.
            LIST_REMOVE(dp, d_children_link);
        }
    }

    if (parent_dp) {
        dref(parent_dp);
        WITH_LOCK(parent_dp->d_lock) {
            // Insert dp into its new parent's children list.
            LIST_INSERT_HEAD(&parent_dp->d_children, dp, d_children_link);
        }
    }

    // d_path is the full path from the root of the mount, so the new one is
    // the new parent's path followed by the new name. The root of the mount
    // has the path "/". A descendant's new path is dp's new path followed by
    // the rest of its old one. Allocate them all before taking the chain
    // locks: strdup() can block in the page allocator, and dentry_move()
    // takes every chain lock, which serialises every name lookup in the
    // system; sleeping under them stalls all VFS name resolution for the
    // duration.
    std::string path = (parent_dp && strcmp(parent_dp->d_path, "/")) ?
        std::string(parent_dp->d_path) + "/" + name : std::string("/") + name;
    char *new_path = strdup(path.c_str());
    size_t old_len = strlen(old_path);
    std::vector<char*> new_paths;
    new_paths.reserve(descendants.size());
    for (auto d : descendants) {
        // dentry_alloc() builds every path from the parent's, so a
        // descendant's path starts with dp's.
        ASSERT(!strncmp(d->d_path, old_path, old_len) && d->d_path[old_len] == '/');
        new_paths.push_back(strdup((path + (d->d_path + old_len)).c_str()));
    }
    old_paths.reserve(old_paths.size() + descendants.size() + 1);
    old_paths.push_back(old_path);

    // dentry_move() touches dp's old and new chains and those of its
    // descendants, so it takes them all (ascending; see the note above).
    dentry_lock_all();
    // Remove dp with outdated hash info from the hashtable.
    LIST_REMOVE(dp, d_link);
    // Update dp with the path duplicated above, outside the lock.  The
    // release store pairs with dentry_path(), which reads d_path without
    // these locks.
    __atomic_store_n(&dp->d_path, new_path, __ATOMIC_RELEASE);
    dp->d_parent = parent_dp;
    // Insert dp updated hash info into the hashtable.
    unsigned index = dentry_hash(dp->d_mount, dp->d_path);
    dp->d_hash_index = index;
    LIST_INSERT_HEAD(&dentry_hash_table[index], dp, d_link);
    // Likewise each descendant, if it is on a hash chain: a removed one (on
    // the fake chain) only gets its new path.
    for (size_t i = 0; i < descendants.size(); i++) {
        struct dentry *d = descendants[i];
        bool hashed = dentry_hashed(d);
        if (hashed) {
            LIST_REMOVE(d, d_link);
        }
        old_paths.push_back(d->d_path);
        __atomic_store_n(&d->d_path, new_paths[i], __ATOMIC_RELEASE);
        if (hashed) {
            index = dentry_hash(d->d_mount, d->d_path);
            d->d_hash_index = index;
            LIST_INSERT_HEAD(&dentry_hash_table[index], d, d_link);
        }
    }
    dentry_unlock_all();
    return old_pdp;
}

void
dentry_move(struct dentry *dp, struct dentry *parent_dp, const char *name)
{
    // Every dentry under dp has a full path that starts with dp's, so the
    // live ones need new paths too. Otherwise a descriptor open on one of
    // them resolves against its old path, and a lookup of the old path can
    // find it. Pin them, so that they stay alive, and do it with
    // dentry_move_lock held, so that no other rename changes their paths or
    // moves a dentry into or out of dp before they get their new paths.
    // Pinning needs the chain locks and so can't allocate: when it finds
    // more descendants than fit, unpin them (outside dentry_move_lock, as a
    // last drele() takes a vnode lock), make room and start over.
    std::vector<struct dentry*> descendants;
    std::vector<char*> old_paths;
    struct dentry *old_pdp = nullptr;
    for (size_t want = 16; ; ) {
        descendants.reserve(want);
        bool moved = false;
        size_t found;
        WITH_LOCK(dentry_move_lock) {
            dentry_move_seq.fetch_add(1, std::memory_order_relaxed);
            dentry_lock_all();
            found = dentry_pin_descendants(dp, descendants);
            dentry_unlock_all();
            if (found == descendants.size()) {
                old_pdp = dentry_move_locked(dp, parent_dp, name, descendants,
                    old_paths);
                moved = true;
            }
            dentry_move_seq.fetch_add(1, std::memory_order_release);
        }
        if (moved) {
            break;
        }
        for (auto d : descendants) {
            drele(d);
        }
        descendants.clear();
        want = found * 2;
    }

    for (auto d : descendants) {
        drele(d);
    }
    if (old_pdp) {
        drele(old_pdp);
    }
    // dentry_path() may still be copying the old paths.
    for (auto p : old_paths) {
        osv::rcu_dispose(static_cast<void*>(p));
    }
}

/*
 * True if a is b or an ancestor of b in the dentry tree. dentry_move_lock
 * keeps every d_parent on the way from changing, and with it every dentry on
 * the way alive, as each holds a reference to its parent. Without it, the
 * rename of a directory above b could move that directory and drop the last
 * reference to its old parent while the walk was there.
 */
bool dentry_is_ancestor(struct dentry *a, struct dentry *b)
{
    SCOPE_LOCK(dentry_move_lock);
    for (; b; b = b->d_parent) {
        if (a == b) {
            return true;
        }
    }
    return false;
}

std::string dentry_path(struct dentry *dp)
{
    // Allocate outside the RCU read lock, which disables preemption.
    std::unique_ptr<char[]> buf(new char[PATH_MAX]);
    WITH_LOCK(osv::rcu_read_lock) {
        strlcpy(buf.get(), __atomic_load_n(&dp->d_path, __ATOMIC_ACQUIRE), PATH_MAX);
    }
    return std::string(buf.get());
}

void
dentry_remove(struct dentry *dp)
{
    // Two chains: the one dp is on, and the fake chain it moves to.  Lock the
    // current chain first (re-checking the index), then the fake chain if it
    // is a different one, keeping ascending order.
    unsigned index = dentry_lock_chain_of(dp);
    bool need_fake = index != DENTRY_FAKE_INDEX;
    if (need_fake) {
        // DENTRY_FAKE_INDEX is the highest index, so taking it second is
        // already ascending order.
        dentry_lock(DENTRY_FAKE_INDEX);
    }
    LIST_REMOVE(dp, d_link);
    /* put it on a fake list for drele() to work*/
    LIST_INSERT_HEAD(&dentry_hash_table[DENTRY_FAKE_INDEX], dp, d_link);
    dp->d_hash_index = DENTRY_FAKE_INDEX;
    if (need_fake) {
        dentry_unlock(DENTRY_FAKE_INDEX);
    }
    dentry_unlock(index);
}

void
dref(struct dentry *dp)
{
    ASSERT(dp);
    ASSERT(dp->d_refcnt > 0);

    unsigned index = dentry_lock_chain_of(dp);
    dp->d_refcnt++;
    dentry_unlock(index);
}

void
drele(struct dentry *dp)
{
    ASSERT(dp);
    ASSERT(dp->d_refcnt > 0);

    unsigned index = dentry_lock_chain_of(dp);
    if (--dp->d_refcnt) {
        dentry_unlock(index);
        return;
    }
    /*
     * Last reference.  Unlink from the hash chain while still holding the
     * lock -- that is what makes the drop below safe: once dp is off the
     * chain, dentry_lookup() can no longer find it, so no other thread can
     * resurrect it by taking a new reference.  This thread is the sole owner
     * of dp from here on, and d_refcnt is 0 and stays 0.
     *
     * vn_del_name() must NOT be called under a chain lock: it takes the vnode
     * lock, which inverts the vn_lock -> chain lock order that namei()
     * establishes (see the ordering note at the top of this file).  Release
     * first, then touch the vnode.
     */
    LIST_REMOVE(dp, d_link);
    dentry_unlock(index);

    vn_del_name(dp->d_vnode, dp);

    if (dp->d_parent) {
        WITH_LOCK(dp->d_parent->d_lock) {
            // Remove dp from its parent's children list.
            LIST_REMOVE(dp, d_children_link);
        }
    }

    // Release the vnode before the parent: the parent chain is what keeps
    // the mount from being unmounted (see sys_umount2()), and vrele() still
    // uses the mount.
    vrele(dp->d_vnode);

    if (dp->d_parent) {
        drele(dp->d_parent);
    }

    free(dp->d_path);
    free(dp);
}

int
dentry_refcnt(struct dentry *dp)
{
    // d_refcnt is a plain int written under the dentry chain lock (dref(),
    // drele(), dentry_lookup()), so the chain lock only makes this read
    // coherent.  sys_umount2() relies on mount_lock and m_lookups to keep the
    // value from rising afterwards, not on this lock.
    unsigned index = dentry_lock_chain_of(dp);
    int refcnt = dp->d_refcnt;
    dentry_unlock(index);
    return refcnt;
}

void
dentry_init(void)
{
    int i;

    for (i = 0; i < DENTRY_CHAINS; i++) {
        LIST_INIT(&dentry_hash_table[i]);
    }
}
