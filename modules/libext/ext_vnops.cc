/*
 * Copyright (C) 2024 Waldemar Kozaczuk
 *
 * This work is open source software, licensed under the terms of the
 * BSD license as described in the LICENSE file in the top-level directory.
 */

//Most of the code in this file is modeled after corresponding vnops
//implementation in ZFS, RoFS and RamFS filesystems but also loosely
//after the code in src/ext4.c from lwext4 library. The internal functions
//ext_internal_read() and ext_internal_write() on other hand are almost verbatim
//taken from ext4_read() and ext4_write() from the same file and slighly
//adjusted to C++.
//
//In effect, this vnops implementation bypasses the ext4.c layer of the lwext4
//library and interacts with lower-layer functions like ext4_block_*(), ext4_dir_*(),
//ext4_fs_*() and ext4_inode_*() in a similar way the original ext4.c does.
//
//The libext does not implement journal (we can integrate it later and make it optional)
//nor xattr which is not even supported by OSv VFS layer.

// The libext module is built with -fno-rtti, but <osv/pagecache.hh> pulls in
// <osv/mmu.hh> -> <osv/trace.hh> which uses typeid.  We only need a couple of
// symbols from the page cache to warm it in ext_map_cached_page(), so declare
// them minimally here instead of including the heavy headers.  The uio carries
// the pagecache hashkey opaquely, so we never need its layout.
#include <osv/pagealloc.hh>   // memory::alloc_page / free_page (light header)
namespace pagecache {
    struct hashkey;
    bool map_owned_read_cached_page(hashkey *key, void *page);
}
static const unsigned long EXT_PAGE_SIZE = 4096;

extern "C" {
#define USE_C_INTERFACE 1
#include <osv/device.h>
#include <osv/prex.h>
#include <osv/vnode.h>
#include <osv/mount.h>
#include <osv/debug.h>
#include <osv/file.h>
#include <osv/vnode_attr.h>
#include <osv/mutex.h>

void* alloc_contiguous_aligned(size_t size, size_t align);
void free_contiguous_aligned(void* p);
}

#include <ext4_errno.h>
#include <ext4_dir.h>
#include <ext4_inode.h>
#include <ext4_fs.h>
#include <ext4_blockdev.h>
#include <ext4_dir_idx.h>
#include <ext4_trans.h>

#include <cstdlib>
#include <time.h>
#include <cstddef>
#include <cassert>

#include <algorithm>
#include <set>

//#define CONF_debug_ext 1
#if CONF_debug_ext
#define ext_debug(format,...) kprintf("[ext4] " format, ##__VA_ARGS__)
#else
#define ext_debug(...)
#endif

// Mark an inode as deleted before it is freed: a non-zero deletion time, so
// Linux e2fsck does not flag "deleted inode has zero dtime", and no links, so
// it does not take a freed directory, whose link count never drops below 2,
// for one still in use. lwext4's own ext4_dir_rm() does the same, with
// ext4_inode_set_del_time(inode, -1L), but that symbol is not exported from
// liblwext4.so, so set the field directly. 0xffffffff is byte-order invariant,
// so no to_le32() is needed.
static inline void ext_mark_inode_deleted(struct ext4_inode *inode)
{
    inode->deletion_time = 0xffffffff;
    ext4_inode_set_links_cnt(inode, 0);
}

//Simple RAII struct to automate release of i-node reference
//when it goes out of scope.
struct auto_inode_ref {
    struct ext4_inode_ref _ref;
    int _r;

    auto_inode_ref(struct ext4_fs *fs, uint32_t inode_no) {
        _r = ext4_fs_get_inode_ref(fs, inode_no, &_ref);
    }
    ~auto_inode_ref() {
        if (_r == EOK) {
            ext4_fs_put_inode_ref(&_ref);
        }
    }
};

struct ext_vdata {
    int ref_count;
    // The file's last link was removed, so its inode is freed when the vnode
    // is released (ext_inactive()).
    bool delete_on_inactive;

    // Sequential read-ahead cache. ext4_blocks_get_direct issues one
    // synchronous bio per read() with no prefetch, so many small sequential
    // reads can't keep the device busy (the seq-read gap vs Linux). When a
    // sequential pattern is detected we read a large window once and serve the
    // following reads from this buffer (a memcpy, no I/O). Guarded by ra_lock;
    // invalidated on any write to the file.
    mutex_t ra_lock;
    char *ra_buf;         // owned, alloc_contiguous_aligned; nullptr = empty
    uint64_t ra_start;    // file offset of ra_buf[0]
    size_t ra_len;        // valid bytes in ra_buf
    uint64_t ra_next;     // expected offset of the next sequential read

    ext_vdata() {
        ref_count = 0;
        delete_on_inactive = false;
        mutex_init(&ra_lock);
        ra_buf = nullptr;
        ra_start = 0;
        ra_len = 0;
        ra_next = 0;
    }

    ~ext_vdata() {
        if (ra_buf) {
            free_contiguous_aligned(ra_buf);
        }
    }
};

typedef	struct vnode vnode_t;
typedef	struct file file_t;
typedef struct uio uio_t;
typedef	off_t offset_t;
typedef	struct vattr vattr_t;

#define EXT4_EPOCH_BITS 2
#define EXT4_EPOCH_MASK ((1 << EXT4_EPOCH_BITS) - 1)
#define EXT4_NSEC_MASK (~0UL << EXT4_EPOCH_BITS)

#define set_inode_time(inode, time, type, extra_avail) { \
    ext4_inode_set_ ## type ## _time(inode, (int32_t)time.tv_sec); \
    if (extra_avail) { \
        uint32_t extra_time = ((time.tv_sec - (int32_t)time.tv_sec) >> 32) & EXT4_EPOCH_MASK; \
        ext4_inode_set_extra_ ## type ## _time(inode, extra_time | (time.tv_nsec << EXT4_EPOCH_BITS)); \
    } \
}

#define get_inode_time(inode, time, type, extra_avail) { \
    time.tv_sec = ext4_inode_get_ ## type ## _time(inode); \
    if (extra_avail) { \
        uint32_t extra_time = ext4_inode_get_extra_ ## type ## _time(inode); \
        time.tv_sec += (uint64_t)(extra_time & EXT4_EPOCH_MASK) << 32; \
        time.tv_nsec = (extra_time & EXT4_NSEC_MASK) >> EXT4_EPOCH_BITS; \
    } \
}

//TODO:
//Ops:
// - ext_ioctl
//
// Later:
// - ext_fallocate - Linux specific

static int
ext_open(struct file *fp)
{
    struct vnode *vp = file_dentry(fp)->d_vnode;
    ext_debug("open: i-node=%ld\n", vp->v_ino);
    if (!vp->v_data) {
        vp->v_data = new ext_vdata();
        ext_debug("open: i-node=%ld allocating v_data\n", vp->v_ino);
    }
    ext_vdata *vdata = (ext_vdata*) vp->v_data;
    vdata->ref_count++;
    return (EOK);
}

static mutex_t inodes_to_delete_mutex;
static std::set<uint64_t> inodes_to_delete;

static void
set_inode_to_be_deleted(uint64_t inode)
{
    mutex_lock(&inodes_to_delete_mutex);
    inodes_to_delete.emplace(inode);
    mutex_unlock(&inodes_to_delete_mutex);
}

// Returns whether the inode was there.
static bool
remove_inode_from_being_deleted(uint64_t inode)
{
    mutex_lock(&inodes_to_delete_mutex);
    bool erased = inodes_to_delete.erase(inode) != 0;
    mutex_unlock(&inodes_to_delete_mutex);
    return erased;
}

static int ext_trunc_inode(struct ext4_fs *fs, uint32_t index, uint64_t new_size, bool *update_cmtimes);

void ext_delete_outstanding_inodes(struct ext4_fs *fs)
{
    for (auto inode_no : inodes_to_delete) {
        auto_inode_ref inode(fs, inode_no);
        if (inode._r != EOK) {
            continue;
        }
        // A removed file's data is kept until its inode is freed.
        if (ext4_inode_type(&fs->sb, inode._ref.inode) != EXT4_INODE_MODE_DIRECTORY) {
            ext_trunc_inode(fs, inode_no, 0, nullptr);
        }
        // Set a non-zero deletion time before freeing so Linux e2fsck does not
        // flag "deleted inode has zero dtime" (lwext4's own delete path does the
        // same with -1L).
        ext_mark_inode_deleted(inode._ref.inode);
        ext4_fs_free_inode(&inode._ref);
        ext_debug("delete: i-node=%ld when unmounting\n", inode_no);
    }
    inodes_to_delete.clear();
}

static int
ext_close(vnode_t *vp, file_t *fp)
{
    ext_debug("close: i-node %ld\n", vp->v_ino);
    if (!vp->v_data) {
        ext_debug("close: i-node %ld that has not been opened!\n", vp->v_ino);
        return (EOK);
    }

    ext_vdata *vdata = (ext_vdata*) vp->v_data;
    vdata->ref_count--;
    return (EOK);
}

// ext4_block_readbytes() and ext4_block_writebytes() handle a sector that the
// requested range only partly covers through a single buffer shared by the
// whole block device (bdev->bdif->ph_bbuf), and they don't lock it. The VFS
// only locks each vnode, so reads and writes of different files run
// concurrently and could overwrite each other's sector in that buffer: a read
// returned another file's data, and a write could write it to the disk.
// Serialize all calls to these two functions. They're only used for the
// partial first and last block of a range (the aligned middle goes through
// ext4_blocks_get_direct() and ext4_blocks_set_direct()) and for writing a
// long symlink's target, so this serializes little I/O.
// lwext4 also calls these two functions itself, without this mutex, for the
// superblock (ext4_sb_read() and ext4_sb_write(), at mount, at unmount and
// from the journal code), and in its MBR code. The superblock is 1024 bytes
// at offset 1024, whole 512-byte sectors, so it never goes through the shared
// buffer; and libext uses neither the journal nor the MBR code.
static mutex_t ext_partial_sector_mutex;

static int
ext_block_readbytes(struct ext4_blockdev *bdev, uint64_t off, void *buf, uint32_t len)
{
    mutex_lock(&ext_partial_sector_mutex);
    int r = ext4_block_readbytes(bdev, off, buf, len);
    mutex_unlock(&ext_partial_sector_mutex);
    return r;
}

static int
ext_block_writebytes(struct ext4_blockdev *bdev, uint64_t off, const void *buf, uint32_t len)
{
    mutex_lock(&ext_partial_sector_mutex);
    int r = ext4_block_writebytes(bdev, off, buf, len);
    mutex_unlock(&ext_partial_sector_mutex);
    return r;
}

static int
ext_internal_read(struct ext4_fs *fs, struct ext4_inode_ref *ref, uint64_t offset, void *buf, size_t size, size_t *rcnt)
{
    ext4_fsblk_t fblock;
    ext4_fsblk_t fblock_start;

    uint8_t *u8_buf = (uint8_t *)buf;
    int r;

    if (!size)
        return EOK;

    struct ext4_sblock *const sb = &fs->sb;

    if (rcnt)
        *rcnt = 0;

    /*Sync file size*/
    uint64_t fsize = ext4_inode_get_size(sb, ref->inode);

    uint32_t block_size = ext4_sb_get_block_size(sb);
    size = ((uint64_t)size > (fsize - offset))
        ? ((size_t)(fsize - offset)) : size;

    uint32_t iblock_idx = (uint32_t)((offset) / block_size);
    uint32_t iblock_last = (uint32_t)((offset + size) / block_size);
    uint32_t unalg = (offset) % block_size;

    uint32_t fblock_count = 0;
    if (unalg) {
        size_t len =  size;
        if (size > (block_size - unalg))
            len = block_size - unalg;

        r = ext4_fs_get_inode_dblk_idx(ref, iblock_idx, &fblock, true);
        if (r != EOK)
            goto Finish;

        /* Do we get an unwritten range? */
        if (fblock != 0) {
            uint64_t off = fblock * block_size + unalg;
            r = ext_block_readbytes(fs->bdev, off, u8_buf, len);
            if (r != EOK)
                goto Finish;

        } else {
            /* Yes, we do. */
            memset(u8_buf, 0, len);
        }

        u8_buf += len;
        size -= len;
        offset += len;

        if (rcnt)
            *rcnt += len;

        iblock_idx++;
    }

    fblock_start = 0;
    while (size >= block_size) {
        while (iblock_idx < iblock_last) {
            r = ext4_fs_get_inode_dblk_idx(ref, iblock_idx,
                               &fblock, true);
            if (r != EOK)
                goto Finish;

            iblock_idx++;

            if (!fblock_start)
                fblock_start = fblock;

            if ((fblock_start + fblock_count) != fblock)
                break;

            fblock_count++;
        }

        ext_debug("ext4_blocks_get_direct: block_start:%ld, block_count:%d\n", fblock_start, fblock_count);
        r = ext4_blocks_get_direct(fs->bdev, u8_buf, fblock_start,
                       fblock_count);
        if (r != EOK)
            goto Finish;

        size -= block_size * fblock_count;
        u8_buf += block_size * fblock_count;
        offset += block_size * fblock_count;

        if (rcnt)
            *rcnt += block_size * fblock_count;

        fblock_start = fblock;
        fblock_count = 1;
    }

    if (size) {
        r = ext4_fs_get_inode_dblk_idx(ref, iblock_idx, &fblock, true);
        if (r != EOK)
            goto Finish;

        uint64_t off = fblock * block_size;
        ext_debug("ext4_block_readbytes: off:%ld, size:%ld\n", off, size);
        r = ext_block_readbytes(fs->bdev, off, u8_buf, size);
        if (r != EOK)
            goto Finish;

        offset += size;

        if (rcnt)
            *rcnt += size;
    }

Finish:
    return r;
}

static int
ext_read(vnode_t *vp, struct file *fp, uio_t *uio, int ioflag)
{
    ext_debug("read: %ld bytes at offset:%ld from file i-node=%ld\n", uio->uio_resid, uio->uio_offset, vp->v_ino);

    /* Cant read directories */
    if (vp->v_type == VDIR)
        return EISDIR;

    /* Cant read anything but reg */
    if (vp->v_type != VREG)
        return EINVAL;

    /* Cant start reading before the first byte */
    if (uio->uio_offset < 0)
        return EINVAL;

    /* Need to read more than 1 byte */
    if (uio->uio_resid == 0)
        return 0;

    struct ext4_fs *fs = (struct ext4_fs *)vp->v_mount->m_data;
    auto_inode_ref inode_ref(fs, vp->v_ino);
    if (inode_ref._r != EOK) {
        return inode_ref._r;
    }

    // Total read amount is what they requested, or what is left
    uint64_t fsize = ext4_inode_get_size(&fs->sb, inode_ref._ref.inode);
    if ((uint64_t)uio->uio_offset >= fsize) {
        return 0;
    }
    uint64_t read_amt = std::min(fsize - uio->uio_offset, (uint64_t)uio->uio_resid);

    // Sequential read-ahead: for a single-iovec read smaller than the window,
    // consult (and populate) a per-vnode read-ahead buffer. On a sequential
    // access pattern this turns many small synchronous per-read() bios into one
    // large read plus cheap memcpys, which is the dominant cost for sequential
    // reads (a single small read() cannot keep the device pipeline busy).
    static const size_t RA_WINDOW = 1 << 20;   // 1 MiB read-ahead window
    ext_vdata *vdata = (ext_vdata *)vp->v_data;
    if (vdata && uio->uio_iovcnt == 1 && read_amt <= RA_WINDOW / 2) {
        uint64_t off = uio->uio_offset;
        mutex_lock(&vdata->ra_lock);
        // Serve from the cached window if the request lies fully inside it.
        if (vdata->ra_buf && off >= vdata->ra_start &&
            off + read_amt <= vdata->ra_start + vdata->ra_len) {
            memcpy(uio->uio_iov[0].iov_base,
                   vdata->ra_buf + (off - vdata->ra_start), read_amt);
            vdata->ra_next = off + read_amt;
            mutex_unlock(&vdata->ra_lock);
            uio->uio_iov[0].iov_base = (char *)uio->uio_iov[0].iov_base + read_amt;
            uio->uio_iov[0].iov_len -= read_amt;
            uio->uio_resid -= read_amt;
            uio->uio_offset += read_amt;
            return 0;
        }
        // Miss. If this looks sequential (or is the first read), fill the
        // window from disk once and serve from it.
        if (off == vdata->ra_next || vdata->ra_buf == nullptr) {
            size_t win = (size_t)std::min((uint64_t)RA_WINDOW, fsize - off);
            if (!vdata->ra_buf) {
                vdata->ra_buf = (char *)alloc_contiguous_aligned(
                    RA_WINDOW, alignof(std::max_align_t));
            }
            if (vdata->ra_buf) {
                size_t got = 0;
                int rr = ext_internal_read(fs, &inode_ref._ref, off,
                                           vdata->ra_buf, win, &got);
                if (rr == 0 && got >= read_amt) {
                    vdata->ra_start = off;
                    vdata->ra_len = got;
                    memcpy(uio->uio_iov[0].iov_base, vdata->ra_buf, read_amt);
                    vdata->ra_next = off + read_amt;
                    mutex_unlock(&vdata->ra_lock);
                    uio->uio_iov[0].iov_base = (char *)uio->uio_iov[0].iov_base + read_amt;
                    uio->uio_iov[0].iov_len -= read_amt;
                    uio->uio_resid -= read_amt;
                    uio->uio_offset += read_amt;
                    return 0;
                }
            }
        }
        vdata->ra_next = off + read_amt;   // track for next-time detection
        mutex_unlock(&vdata->ra_lock);
    }

    // Fast path: a single contiguous user iovec lets lwext4 read straight into
    // the caller's buffer, avoiding a full-size bounce allocation and the
    // extra uiomove() copy that dominated the old read path.
    if (uio->uio_iovcnt == 1 && uio->uio_iov[0].iov_len >= read_amt) {
        size_t read_count = 0;
        int ret = ext_internal_read(fs, &inode_ref._ref, uio->uio_offset,
                                    uio->uio_iov[0].iov_base, read_amt, &read_count);
        if (ret) {
            kprintf("[ext_read] Error reading data\n");
            return ret;
        }
        // Advance the uio to reflect what we consumed (mirrors uiomove).
        uio->uio_iov[0].iov_base = (char *)uio->uio_iov[0].iov_base + read_count;
        uio->uio_iov[0].iov_len -= read_count;
        uio->uio_resid -= read_count;
        uio->uio_offset += read_count;
        return 0;
    }

    // Slow path (scatter/gather or short iovec): bounce through a temp buffer.
    void *buf = alloc_contiguous_aligned(read_amt, alignof(std::max_align_t));

    size_t read_count = 0;
    int ret = ext_internal_read(fs, &inode_ref._ref, uio->uio_offset, buf, read_amt, &read_count);
    if (ret) {
        kprintf("[ext_read] Error reading data\n");
        free_contiguous_aligned(buf);
        return ret;
    }

    ret = uiomove(buf, read_count, uio);
    free_contiguous_aligned(buf);

    return ret;
}

static int
ext_internal_write(struct ext4_fs *fs, struct ext4_inode_ref *ref, uint64_t offset, void *buf, size_t size, size_t *wcnt)
{
    ext_debug("[ext4_internal_write] Writing %ld bytes at offset:%ld\n", size, offset);
    ext4_fsblk_t fblock;
    ext4_fsblk_t fblock_start = 0;

    uint8_t *u8_buf = (uint8_t *)buf;
    int r, rr = EOK;

    if (!size)
        return EOK;

    struct ext4_sblock *const sb = &fs->sb;

    if (wcnt)
        *wcnt = 0;

    /*Sync file size*/
    uint64_t fsize = ext4_inode_get_size(sb, ref->inode);
    uint32_t block_size = ext4_sb_get_block_size(sb);

    uint32_t iblock_last = (uint32_t)((offset + size) / block_size);
    uint32_t iblk_idx = (uint32_t)(offset / block_size);
    uint32_t ifile_blocks = (uint32_t)((fsize + block_size - 1) / block_size);

    uint32_t unalg = (offset) % block_size;

    uint32_t fblock_count = 0;

    if (unalg) {
        size_t len = size;
        uint64_t off;
        if (size > (block_size - unalg))
            len = block_size - unalg;

        if (iblk_idx < ifile_blocks) {
            r = ext4_fs_init_inode_dblk_idx(ref, iblk_idx, &fblock);
        }
        else {
            r = ext4_fs_append_inode_dblk(ref, &fblock, &iblk_idx);
            ext_debug("[ext_internal_write] Appended block=%d, phys:%ld\n", iblk_idx, fblock);
            ifile_blocks++;
        }
        if (r != EOK)
            goto Finish;

        off = fblock * block_size + unalg;
        r = ext_block_writebytes(fs->bdev, off, u8_buf, len);
        ext_debug("[ext_internal_write] Wrote unaligned %ld bytes at %ld\n", len, off);
        if (r != EOK)
            goto Finish;

        u8_buf += len;
        size -= len;
        offset += len;

        if (wcnt)
            *wcnt += len;

        iblk_idx++;
    }

    //Sometimes file size is less than caller what to start writing at
    //For example, it is valid to lseek() with SEEK_END with offset to position
    //file for writing beyond its size.
    //On Linux, the ext4 supports it as a sparse file but our lwext4-based
    //implementation does not support sparse files really. So in such case,
    //we simply append as many missing blocks as needed to close the gap
    while (ifile_blocks < iblk_idx) {
        uint32_t iblk_idx2;
        auto res = ext4_fs_append_inode_dblk(ref, nullptr, &iblk_idx2);
        if (res != EOK) {
            offset = ifile_blocks * block_size;
            goto out_fsize;
        }
        ext_debug("[ext_internal_write] Appended (2) block=%d\n", iblk_idx2);
        ifile_blocks++;
    }

    while (size >= block_size) {

        while (iblk_idx < iblock_last) {
            if (iblk_idx < ifile_blocks) {
                r = ext4_fs_init_inode_dblk_idx(ref, iblk_idx,
                                &fblock);
                if (r != EOK)
                    goto Finish;
            } else {
                rr = ext4_fs_append_inode_dblk(ref, &fblock,
                                   &iblk_idx);
                ext_debug("[ext_internal_write] Appended (3) block=%d, phys:%ld\n", iblk_idx, fblock);
                if (rr != EOK) {
                    /* Unable to append more blocks. But
                     * some block might be allocated already
                     * */
                    break;
                }
            }

            iblk_idx++;

            if (!fblock_start) {
                fblock_start = fblock;
            }

            if ((fblock_start + fblock_count) != fblock)
                break;

            fblock_count++;
        }

        r = ext4_blocks_set_direct(fs->bdev, u8_buf, fblock_start,
                       fblock_count);
        ext_debug("[ext_internal_write] Wrote direct %d blocks at block %ld\n", fblock_count, fblock_start);
        if (r != EOK)
            break;

        size -= block_size * fblock_count;
        u8_buf += block_size * fblock_count;
        offset += block_size * fblock_count;

        if (wcnt)
            *wcnt += block_size * fblock_count;

        fblock_start = fblock;
        fblock_count = 1;

        if (rr != EOK) {
            /*ext4_fs_append_inode_block has failed and no
             * more blocks might be written. But node size
             * should be updated.*/
            r = rr;
            goto out_fsize;
        }
    }

    if (r != EOK)
        goto Finish;

    if (size) {
        uint64_t off;
        if (iblk_idx < ifile_blocks) {
            r = ext4_fs_init_inode_dblk_idx(ref, iblk_idx, &fblock);
            if (r != EOK)
                goto Finish;
        } else {
            r = ext4_fs_append_inode_dblk(ref, &fblock, &iblk_idx);
            ext_debug("[ext_internal_write] Appended (4) block=%d, phys:%ld\n", iblk_idx, fblock);
            if (r != EOK)
                /*Node size sholud be updated.*/
                goto out_fsize;
        }

        off = fblock * block_size;
        r = ext_block_writebytes(fs->bdev, off, u8_buf, size);
        ext_debug("[ext_internal_write] Wrote remaining %ld bytes at %ld\n", size, off);
        if (r != EOK)
            goto Finish;

        offset += size;

        if (wcnt)
            *wcnt += size;
    }

out_fsize:
    if (offset > fsize) {
        ext4_inode_set_size(ref->inode, offset);
        ref->dirty = true;
    }

Finish:
    struct timespec now;
    clock_gettime(CLOCK_REALTIME, &now);
    bool extra_avail = ext4_get16(sb, inode_size) > EXT4_GOOD_OLD_INODE_SIZE;
    set_inode_time(ref->inode, now, change_inode, extra_avail);
    set_inode_time(ref->inode, now, modif, extra_avail);
    ref->dirty = true;

    return r;
}

static int
ext_write(vnode_t *vp, uio_t *uio, int ioflag)
{
    /* Cant write directories */
    if (vp->v_type == VDIR)
        return EISDIR;

    /* Cant write anything but reg */
    if (vp->v_type != VREG)
        return EINVAL;

    /* Cant start writing before the first byte */
    if (uio->uio_offset < 0)
        return EINVAL;

    if (uio->uio_offset >= LONG_MAX)
        return EFBIG;

    /* Need to write more than 1 byte */
    if (uio->uio_resid == 0)
        return 0;

    struct ext4_fs *fs = (struct ext4_fs *)vp->v_mount->m_data;
    auto_inode_ref inode_ref(fs, vp->v_ino);
    if (inode_ref._r != EOK) {
        return inode_ref._r;
    }

    // A write invalidates any cached read-ahead window for this file.
    {
        ext_vdata *vdata = (ext_vdata *)vp->v_data;
        if (vdata) {
            mutex_lock(&vdata->ra_lock);
            vdata->ra_len = 0;
            vdata->ra_next = 0;
            mutex_unlock(&vdata->ra_lock);
        }
    }

    if (ioflag & IO_APPEND) {
        uio->uio_offset = ext4_inode_get_size(&fs->sb, inode_ref._ref.inode);
    }

    ext_debug("write: %ld bytes at offset:%ld to file i-node=%ld\n", uio->uio_resid, uio->uio_offset, vp->v_ino);

    // Fast path: a single contiguous user iovec lets lwext4 write straight from
    // the caller's buffer, avoiding a full-size bounce allocation and the extra
    // uiomove() copy.
    if (uio->uio_iovcnt == 1 && (size_t)uio->uio_iov[0].iov_len >= (size_t)uio->uio_resid) {
        size_t want = uio->uio_resid;
        size_t write_count = 0;
        int ret = ext_internal_write(fs, &inode_ref._ref, uio->uio_offset,
                                     uio->uio_iov[0].iov_base, want, &write_count);
        uio->uio_iov[0].iov_base = (char *)uio->uio_iov[0].iov_base + write_count;
        uio->uio_iov[0].iov_len -= write_count;
        uio->uio_resid -= write_count;
        uio->uio_offset += write_count;
        vp->v_size = ext4_inode_get_size(&fs->sb, inode_ref._ref.inode);
        return ret;
    }

    uio_t uio_copy = *uio;
    void *buf = alloc_contiguous_aligned(uio->uio_resid, alignof(std::max_align_t));
    int ret = uiomove(buf, uio->uio_resid, &uio_copy);
    if (ret) {
        kprintf("[ext_write] Error copying data\n");
        free_contiguous_aligned(buf);
        return ret;
    }

    size_t write_count = 0;
    ret = ext_internal_write(fs, &inode_ref._ref, uio->uio_offset, buf, uio->uio_resid, &write_count);

    uio->uio_resid -= write_count;
    free_contiguous_aligned(buf);

    vp->v_size = ext4_inode_get_size(&fs->sb, inode_ref._ref.inode);

    return ret;
}

static int
ext_ioctl(vnode_t *vp, file_t *fp, u_long com, void *data)
{
    ext_debug("ioctl\n");
    return (EINVAL);
}

static int
ext_fsync(struct vnode *vp, struct file *fp)
{
    // lwext4 mounts with block-cache write-back enabled (ext_vfsops.cc), so a
    // write only reaches the disk when the block cache is flushed.  fsync(2)/
    // fdatasync(2) must make the file's data durable, so flush the device's
    // block cache here (the cache is shared per device, so this persists this
    // file's dirty buffers along with any others -- correct, if slightly more
    // than the minimum a per-inode flush would do).
    struct ext4_fs *fs = (struct ext4_fs *)vp->v_mount->m_data;
    fs->bcache_lock();
    int r = ext4_block_cache_flush(fs->bdev);
    fs->bcache_unlock();
    return r;
}

static int
ext_readdir(struct vnode *dvp, struct file *fp, struct dirent *dir)
{
#define EXT4_DIR_ENTRY_OFFSET_TERM (uint64_t)(-1)
    struct ext4_fs *fs = (struct ext4_fs *)dvp->v_mount->m_data;
    struct ext4_inode_ref inode_ref;

    if (file_offset(fp) == 1) {//EXT4_DIR_ENTRY_OFFSET_TERM) {
        return ENOENT;
    }

    int r = ext4_fs_get_inode_ref(fs, dvp->v_ino, &inode_ref);
    if (r != EOK) {
        return r;
    }

    /* Check if node is directory */
    if (!ext4_inode_is_type(&fs->sb, inode_ref.inode, EXT4_INODE_MODE_DIRECTORY)) {
        ext4_fs_put_inode_ref(&inode_ref);
        ext_debug("readdir: i-node %li not a directory\n", dvp->v_ino);
        return ENOTDIR;
    }

    ext_debug("readdir directory with i-node=%ld at offset:%ld\n", dvp->v_ino, file_offset(fp));
    struct ext4_dir_iter it;
    int rc = ext4_dir_iterator_init(&it, &inode_ref, file_offset(fp));
    if (rc != EOK) {
        kprintf("[ext4] Reading directory with i-node=%ld at offset:%ld -> FAILED to init iterator\n", dvp->v_ino, file_offset(fp));
        ext4_fs_put_inode_ref(&inode_ref);
        return rc;
    }

    /* Test for non-empty directory entry */
    if (it.curr != NULL) {
        if (ext4_dir_en_get_inode(it.curr) != 0) {
            memset(dir->d_name, 0, sizeof(dir->d_name));
            uint16_t name_length = ext4_dir_en_get_name_len(&fs->sb, it.curr);
            // On an old-rev (rev0, minor<5) image ext4_dir_en_get_name_len can
            // fold in name_length_high and return up to block_size-8 (~4 KiB),
            // while d_name is only sizeof(dir->d_name) (256).  Clamp so a
            // crafted directory entry cannot overflow the fixed d_name buffer.
            if (name_length >= sizeof(dir->d_name)) {
                name_length = sizeof(dir->d_name) - 1;
            }
            memcpy(dir->d_name, it.curr->name, name_length);
            ext_debug("readdir directory with i-node=%ld at offset:%ld => entry name:%s\n", dvp->v_ino, file_offset(fp), dir->d_name);

            dir->d_ino = ext4_dir_en_get_inode(it.curr);

            uint8_t i_type = ext4_dir_en_get_inode_type(&fs->sb, it.curr);
            if (i_type == EXT4_DE_DIR) {
                dir->d_type = DT_DIR;
            } else if (i_type == EXT4_DE_REG_FILE) {
                dir->d_type = DT_REG;
            } else if (i_type == EXT4_DE_SYMLINK) {
                dir->d_type = DT_LNK;
            }

            ext4_dir_iterator_next(&it);

            off_t f_offset = file_offset(fp);
            dir->d_fileno = f_offset;
            dir->d_off = f_offset + 1;
            file_setoffset(fp, it.curr ? it.curr_off : EXT4_DIR_ENTRY_OFFSET_TERM);
        } else {
            ext_debug("readdir directory with i-node=%ld at offset:%ld -> cos ni tak\n", dvp->v_ino, file_offset(fp));
        }
    } else {
        ext4_dir_iterator_fini(&it);
        ext4_fs_put_inode_ref(&inode_ref);
        ext_debug("readdir directory with i-node=%ld at offset:%ld -> ENOENT\n", dvp->v_ino, file_offset(fp));
        return ENOENT;
    }

    rc = ext4_dir_iterator_fini(&it);
    ext4_fs_put_inode_ref(&inode_ref);
    if (rc != EOK)
        return rc;

    return EOK;
}

static int
ext_lookup(struct vnode *dvp, char *nm, struct vnode **vpp)
{
    ext_debug("lookup %s in directory with i-node=%ld\n", nm, dvp->v_ino);
    *vpp = nullptr;
    struct ext4_fs *fs = (struct ext4_fs *)dvp->v_mount->m_data;

    auto_inode_ref inode_ref(fs, dvp->v_ino);
    if (inode_ref._r != EOK) {
        return inode_ref._r;
    }

    /* Check if node is directory */
    if (!ext4_inode_is_type(&fs->sb, inode_ref._ref.inode, EXT4_INODE_MODE_DIRECTORY)) {
        ext_debug("lookup: i-node %li not a directory\n", dvp->v_ino);
        return ENOTDIR;
    }

    struct ext4_dir_search_result result;
    int r = ext4_dir_find_entry(&result, &inode_ref._ref, nm, strlen(nm));
    if (r == EOK) {
        uint32_t inode_no = ext4_dir_en_get_inode(result.dentry);
        struct vnode *vp;
        if (vget(dvp->v_mount, inode_no, &vp)) {
            ext_debug("lookup: i-node %i found in cache\n", inode_no);
            *vpp = vp;
            return EOK;
        }

        auto_inode_ref inode_ref2(fs, inode_no);
        if (inode_ref2._r != EOK) {
            return inode_ref2._r;
        }

        uint32_t i_type = ext4_inode_type(&fs->sb, inode_ref2._ref.inode);
        if (i_type == EXT4_INODE_MODE_DIRECTORY) {
            vp->v_type = VDIR;
        } else if (i_type == EXT4_INODE_MODE_FILE) {
            vp->v_type = VREG;
            vp->v_size = ext4_inode_get_size(&fs->sb, inode_ref2._ref.inode);
        } else if (i_type == EXT4_INODE_MODE_SOFTLINK) {
            vp->v_type = VLNK;
        }

        vp->v_mode = ext4_inode_get_mode(&fs->sb, inode_ref2._ref.inode);
        vp->v_data = new ext_vdata();

        ext_debug("lookup: found %s %s in directory with i-node=%ld as i-node=%d with size:%ld\n",
            vp->v_type == VDIR ? "DIR" : (vp->v_type == VREG ? "FILE" : "SYMLINK"),
            nm, dvp->v_ino, inode_no, vp->v_size);
        *vpp = vp;
    } else {
        r = ENOENT;
    }

    ext4_dir_destroy_result(&inode_ref._ref, &result);

    return r;
}

static int
ext_dir_initialize(ext4_inode_ref *parent, ext4_inode_ref *child, bool dir_index_on)
{
    int r;
#if CONFIG_DIR_INDEX_ENABLE
    /* Initialize directory index if supported */
    if (dir_index_on) {
        ext_debug("dir_initialize: DIR_INDEX on initializing directory with inode no:%d\n", child->index);
        r = ext4_dir_dx_init(child, parent);
        if (r != EOK)
            return r;

        ext4_inode_set_flag(child->inode, EXT4_INODE_FLAG_INDEX);
    } else
#endif
    {
        r = ext4_dir_add_entry(child, ".", strlen("."), child);
        if (r != EOK) {
            return r;
        }

        r = ext4_dir_add_entry(child, "..", strlen(".."), parent);
        if (r != EOK) {
            ext4_dir_remove_entry(child, ".", strlen("."));
            return r;
        }
    }

    /*New empty directory. Two links (. and ..) */
    ext4_inode_set_links_cnt(child->inode, 2);
    ext4_fs_inode_links_count_inc(parent);
    parent->dirty = true;
    child->dirty = true;

    return r;
}

static int
ext_dir_link(struct vnode *dvp, char *name, int file_type, mode_t mode, uint32_t *inode_no, uint32_t *inode_no_created)
{
    struct ext4_fs *fs = (struct ext4_fs *)dvp->v_mount->m_data;
    auto_inode_ref inode_ref(fs, dvp->v_ino);
    if (inode_ref._r != EOK) {
        return inode_ref._r;
    }

    /* Check if node is directory */
    if (!ext4_inode_is_type(&fs->sb, inode_ref._ref.inode, EXT4_INODE_MODE_DIRECTORY)) {
        ext_debug("dir_link: i-node=%li not a directory\n", dvp->v_ino);
        return ENOTDIR;
    }

    struct ext4_dir_search_result result;
    int r = ext4_dir_find_entry(&result, &inode_ref._ref, name, strlen(name));
    ext4_dir_destroy_result(&inode_ref._ref, &result);
    if (r == EOK) {
        ext_debug("dir_link: %s already exists under i-node=%li\n", name, dvp->v_ino);
        return EEXIST;
    }

    struct ext4_inode_ref child_ref;
    if (inode_no) {
        r = ext4_fs_get_inode_ref(fs, *inode_no, &child_ref);
    } else {
        r = ext4_fs_alloc_inode(fs, &child_ref, file_type);
    }
    if (r != EOK) {
        return r;
    }

    if (!inode_no ) {
        ext_debug("dir_link: i-node type for %s is %x\n", name, ext4_inode_type(&fs->sb, child_ref.inode));
        ext4_fs_inode_blocks_init(fs, &child_ref);
    }

    r = ext4_dir_add_entry(&inode_ref._ref, name, strlen(name), &child_ref);
    if (r == EOK) {
        bool is_dir = ext4_inode_is_type(&fs->sb, child_ref.inode, EXT4_INODE_MODE_DIRECTORY);
        if (is_dir && inode_no) {
            r = EPERM; //Cannot create hard links for directories
        } else if (is_dir) {
#if CONFIG_DIR_INDEX_ENABLE
            bool dir_index_on = ext4_sb_feature_com(&fs->sb, EXT4_FCOM_DIR_INDEX);
#else
            bool dir_index_on = false;
#endif
            ext_debug("dir_link: initializing directory %s with i-node=%d\n", name, child_ref.index);
            r = ext_dir_initialize(&inode_ref._ref, &child_ref, dir_index_on);
            if (r != EOK) {
                ext4_dir_remove_entry(&inode_ref._ref, name, strlen(name));
            }
        } else {
            ext4_fs_inode_links_count_inc(&child_ref);
        }
    }

    if (r == EOK) {
        struct timespec now;
        clock_gettime(CLOCK_REALTIME, &now);
        bool extra_avail = ext4_get16(&fs->sb, inode_size) > EXT4_GOOD_OLD_INODE_SIZE;
        set_inode_time(child_ref.inode, now, change_inode, extra_avail);
        if (!inode_no) {
            set_inode_time(child_ref.inode, now, access, extra_avail);
            set_inode_time(child_ref.inode, now, modif, extra_avail);

            if (mode) {
                uint32_t current_mode = ext4_inode_get_mode(&fs->sb, child_ref.inode);
                uint32_t inode_type = current_mode & EXT4_INODE_MODE_TYPE_MASK;
                uint32_t mode_to_set = (mode & ~EXT4_INODE_MODE_TYPE_MASK) | inode_type;
                ext_debug("dir_link: set mode of %s to:%x\n", name, mode_to_set);
                ext4_inode_set_mode(&fs->sb, child_ref.inode, mode_to_set);
            }
        }

        set_inode_time(inode_ref._ref.inode, now, change_inode, extra_avail);
        set_inode_time(inode_ref._ref.inode, now, modif, extra_avail);

        inode_ref._ref.dirty = true;
        child_ref.dirty = true;
        if (inode_no_created) {
            *inode_no_created = child_ref.index;
        }
        ext_debug("dir_link: created %s under i-node=%li with filetype:%d\n", name, dvp->v_ino, file_type);
    } else {
        if (!inode_no) {
            ext_mark_inode_deleted(child_ref.inode);
            ext4_fs_free_inode(&child_ref);
        }
        //We do not want to write new inode. But block has to be released.
        kprintf("[ext4] dir_link: failed to create %s under i-node=%li due to error:%d!\n", name, dvp->v_ino, r);
        child_ref.dirty = false;
    }

    ext4_fs_put_inode_ref(&child_ref);

    return r;
}

static int
ext_create(struct vnode *dvp, char *name, mode_t mode)
{
    ext_debug("create %s under i-node=%li\n", name, dvp->v_ino);

    uint32_t len = strlen(name);
    if (len > NAME_MAX || len > EXT4_DIRECTORY_FILENAME_LEN) {
        return ENAMETOOLONG;
    }

    if (!S_ISREG(mode))
        return EINVAL;

    return ext_dir_link(dvp, name, EXT4_DE_REG_FILE, mode, nullptr, nullptr);
}

static int
ext_trunc_inode(struct ext4_fs *fs, uint32_t index, uint64_t new_size, bool *update_cmtimes)
{
    struct ext4_inode_ref inode_ref;
    int r = ext4_fs_get_inode_ref(fs, index, &inode_ref);
    if (r != EOK)
        return r;

    uint64_t inode_size = ext4_inode_get_size(&fs->sb, inode_ref.inode);
    ext4_fs_put_inode_ref(&inode_ref);

    if (new_size > inode_size) {
        //Expand size
        //TODO: This is rather very naive implementation which eagerly allocates
        //needed blocks and fills them with zero-es even if they may never be
        //written to by the client. Ideally we could either support sparse files
        //or implement some other trick when we reserve number of blocks and then
        //read zeros if user reads relevant area of the file
        size_t extra_size = new_size - inode_size;
        void *buf = alloc_contiguous_aligned(extra_size, alignof(std::max_align_t));
        memset(buf, 0, extra_size);
        size_t write_count = 0;

        auto_inode_ref inode_ref2(fs, index);
        if (inode_ref2._r != EOK) {
            return inode_ref2._r;
        }

        ext_debug("trunc_inode: expanding size of the node %d by %ld bytes\n", index, extra_size);
        r = ext_internal_write(fs, &inode_ref2._ref, inode_size, buf, extra_size, &write_count);
        free_contiguous_aligned(buf);
        return r;
    }

    bool truncated = false;
    while (inode_size > new_size + CONFIG_MAX_TRUNCATE_SIZE) {
        inode_size -= CONFIG_MAX_TRUNCATE_SIZE;

        r = ext4_fs_get_inode_ref(fs, index, &inode_ref);
        if (r != EOK) {
            break;
        }
        r = ext4_fs_truncate_inode(&inode_ref, inode_size);
        if (r != EOK)
            ext4_fs_put_inode_ref(&inode_ref);
        else
            r = ext4_fs_put_inode_ref(&inode_ref);

        if (r != EOK) {
            goto Finish;
        }
        truncated = true;
    }

    if (inode_size > new_size) {
        inode_size = new_size;

        r = ext4_fs_get_inode_ref(fs, index, &inode_ref);
        if (r != EOK) {
            goto Finish;
        }
        r = ext4_fs_truncate_inode(&inode_ref, inode_size);
        if (r != EOK)
            ext4_fs_put_inode_ref(&inode_ref);
        else {
            r = ext4_fs_put_inode_ref(&inode_ref);
            truncated = true;
        }
    }

Finish:
    if (update_cmtimes) {
        *update_cmtimes = truncated;
    }
    return r;
}

static int
ext_dir_trunc(struct ext4_fs *fs, struct ext4_inode_ref *parent, struct ext4_inode_ref *dir)
{
    int r = EOK;
    uint32_t block_size = ext4_sb_get_block_size(&fs->sb);

#if CONFIG_DIR_INDEX_ENABLE
    /* Initialize directory index if supported */
    if (ext4_sb_feature_com(&fs->sb, EXT4_FCOM_DIR_INDEX)) {
        r = ext4_dir_dx_init(dir, parent);
        if (r != EOK)
            return r;

        r = ext_trunc_inode(fs, dir->index, EXT4_DIR_DX_INIT_BCNT * block_size, nullptr);
        if (r != EOK)
            return r;
    } else
#endif
    {
        r = ext_trunc_inode(fs, dir->index, block_size, nullptr);
        if (r != EOK)
            return r;
    }

    return ext4_fs_truncate_inode(dir, 0);
}

// Drops the link that a removed directory entry, in parent, held on vp's
// inode (child): a file loses one link, a directory its ".." link to the
// parent. On the last link, the inode is freed when vp is released.
static void
ext_release_unlinked(struct ext4_fs *fs, struct ext4_inode_ref *parent, struct vnode *vp,
                     struct ext4_inode_ref *child)
{
    uint32_t inode_type = ext4_inode_type(&fs->sb, child->inode);

    // A directory's ".." entry was a link to the parent (see ext_dir_link()).
    if (inode_type == EXT4_INODE_MODE_DIRECTORY) {
        ext4_fs_inode_links_count_dec(parent);
        parent->dirty = true;
    }

    // Don't free the inode, or a file's data, until its vnode is released
    // (ext_inactive()). A file removed while open must keep its data until
    // it is closed. And while any vnode for the inode exists, a new file must
    // not get the inode's number: vget() would return the old vnode for it,
    // with the old file's type and size.
    ext_vdata *vdata = (ext_vdata*) vp->v_data;
    assert(vdata);
    bool last_link = true;
    if (inode_type != EXT4_INODE_MODE_DIRECTORY) {
        int links_cnt = ext4_inode_get_links_cnt(child->inode);
        if (links_cnt) {
            ext4_fs_inode_links_count_dec(child);
            child->dirty = true;
        }
        last_link = links_cnt <= 1;
    }
    if (last_link) {
        ext_debug("release_unlinked: will remove i-node=%ld when its vnode is released\n", vp->v_ino);
        vdata->delete_on_inactive = true;
        set_inode_to_be_deleted(vp->v_ino);
    }

    struct timespec now;
    clock_gettime(CLOCK_REALTIME, &now);
    bool extra_avail = ext4_get16(&fs->sb, inode_size) > EXT4_GOOD_OLD_INODE_SIZE;
    set_inode_time(parent->inode, now, change_inode, extra_avail);
    set_inode_time(parent->inode, now, modif, extra_avail);
    parent->dirty = true;
}

static int
ext_dir_remove_entry(struct vnode *dvp, struct vnode *vp, char *name)
{
    struct ext4_fs *fs = (struct ext4_fs *)dvp->v_mount->m_data;
    auto_inode_ref parent(fs, dvp->v_ino);
    if (parent._r != EOK) {
        return parent._r;
    }

    auto_inode_ref child(fs, vp->v_ino);
    if (child._r != EOK) {
        return child._r;
    }

    ext_debug("dir_remove_entry: removing %s\n", name);

    int r = EOK;
    uint32_t inode_type = ext4_inode_type(&fs->sb, child._ref.inode);
    if (inode_type == EXT4_INODE_MODE_DIRECTORY) {
        r = ext_dir_trunc(fs, &parent._ref, &child._ref);
        if (r != EOK) {
            return r;
        }
    }

    /* Remove entry from parent directory */
    r = ext4_dir_remove_entry(&parent._ref, name, strlen(name));
    if (r != EOK) {
        return r;
    }

    ext_release_unlinked(fs, &parent._ref, vp, &child._ref);
    return r;
}

static int
ext_remove(struct vnode *dvp, struct vnode *vp, char *name)
{
    ext_debug("remove\n");
    return ext_dir_remove_entry(dvp, vp, name);
}

// The directory entry type of an i-node, as lwext4's ext4_dir_write_entry()
// sets it for a new entry.
static uint8_t
ext_dir_entry_type(struct ext4_sblock *sb, struct ext4_inode *inode)
{
    switch (ext4_inode_type(sb, inode)) {
    case EXT4_INODE_MODE_DIRECTORY:
        return EXT4_DE_DIR;
    case EXT4_INODE_MODE_FILE:
        return EXT4_DE_REG_FILE;
    case EXT4_INODE_MODE_SOFTLINK:
        return EXT4_DE_SYMLINK;
    case EXT4_INODE_MODE_CHARDEV:
        return EXT4_DE_CHRDEV;
    case EXT4_INODE_MODE_BLOCKDEV:
        return EXT4_DE_BLKDEV;
    case EXT4_INODE_MODE_FIFO:
        return EXT4_DE_FIFO;
    case EXT4_INODE_MODE_SOCKET:
        return EXT4_DE_SOCK;
    default:
        return EXT4_DE_UNKNOWN;
    }
}

// Makes name, in the directory parent, refer to child, for rename().
// A new name is added. An existing one, for the file or empty directory
// tvp, is pointed at child in place, as Linux's ext4_rename() does with
// ext4_setent(): that needs no new directory space, so a failure leaves the
// target as it was, and once the entry is rewritten the rename has
// happened. tvp then loses that link as unlink() or rmdir() would take it:
// its inode and blocks are freed when its vnode is released
// (ext_inactive()), not now, in case it is still open.
static int
ext_dir_put_entry(struct ext4_inode_ref *parent, char *name, struct ext4_inode_ref *child,
                  struct vnode *tvp)
{
    struct ext4_fs *fs = parent->fs;
    int r;

    if (!tvp) {
        return ext4_dir_add_entry(parent, name, strlen(name), child);
    }

    auto_inode_ref replaced(fs, tvp->v_ino);
    if (replaced._r != EOK) {
        return replaced._r;
    }
    struct ext4_dir_search_result res;
    r = ext4_dir_find_entry(&res, parent, name, strlen(name));
    if (r != EOK) {
        return r;
    }
    ext_debug("rename: pointing %s at i-node=%u in place of i-node=%ld\n", name, child->index, tvp->v_ino);
    ext4_dir_en_set_inode(res.dentry, child->index);
    ext4_dir_en_set_inode_type(&fs->sb, res.dentry, ext_dir_entry_type(&fs->sb, child->inode));
    ext4_trans_set_block_dirty(res.block.buf);
    // The block is dirty, so the rename has happened even if putting it
    // back fails: go on, so the replaced inode is released.
    r = ext4_dir_destroy_result(parent, &res);
    if (r != EOK) {
        kprintf("[ext4] rename: failed to release the block of %s: %d\n", name, r);
    }

    if (ext4_inode_is_type(&fs->sb, replaced._ref.inode, EXT4_INODE_MODE_DIRECTORY)) {
        // The rename has happened, so it succeeds; if the replaced
        // directory's blocks cannot be given back, they leak.
        int tr = ext_dir_trunc(fs, parent, &replaced._ref);
        if (tr != EOK) {
            kprintf("[ext4] rename: failed to truncate the replaced directory i-node=%ld: %d\n",
                    tvp->v_ino, tr);
        }
    }
    ext_release_unlinked(fs, parent, tvp, &replaced._ref);
    return EOK;
}

static int
ext_rename(struct vnode *sdvp, struct vnode *svp, char *snm,
           struct vnode *tdvp, struct vnode *tvp, char *tnm)
{
    ext_debug("rename\n");
    struct ext4_fs *fs = (struct ext4_fs *)sdvp->v_mount->m_data;

    // Both names are one file: two hard links, or one entry reached through
    // two paths. rename() then does nothing, as POSIX says; rewriting the
    // entry in place would release the file that the entry keeps.
    if (svp == tvp) {
        return EOK;
    }

    int r = EOK;
    // lwext4 doesn't export the function that updates a directory block's
    // checksum, so with metadata checksums ext_dir_put_entry() cannot
    // rewrite the target's entry. Remove it first instead; a failure to add
    // the new entry then loses the target.
    if (tvp && ext4_sb_feature_ro_com(&fs->sb, EXT4_FRO_COM_METADATA_CSUM)) {
        r = ext_dir_remove_entry(tdvp, tvp, tnm);
        if (r != EOK) {
            return r;
        }
        tvp = nullptr;
    }

    auto_inode_ref src_dir(fs, sdvp->v_ino);
    if (src_dir._r != EOK) {
        return src_dir._r;
    }

    auto_inode_ref src_entry(fs, svp->v_ino);
    if (src_entry._r != EOK) {
        return src_entry._r;
    }

    /* Same directory ? */
    if (sdvp == tdvp) {
        r = ext_dir_put_entry(&src_dir._ref, tnm, &src_entry._ref, tvp);
        if (r != EOK) {
            return r;
        }
    } else {
        auto_inode_ref dest_dir(fs, tdvp->v_ino);
        if (dest_dir._r != EOK) {
            return dest_dir._r;
        }

        r = ext_dir_put_entry(&dest_dir._ref, tnm, &src_entry._ref, tvp);
        if (r != EOK) {
            return r;
        }
    }

    // If directory need to reposition '..' to different parent - target directory
    if (ext4_inode_is_type(&fs->sb, src_entry._ref.inode, EXT4_INODE_MODE_DIRECTORY)) {
        auto_inode_ref dest_dir(fs, tdvp->v_ino);
        if (dest_dir._r != EOK) {
            return dest_dir._r;
        }

        bool idx;
        idx = ext4_inode_has_flag(src_entry._ref.inode, EXT4_INODE_FLAG_INDEX);
        struct ext4_dir_search_result res;
        if (!idx) {
            r = ext4_dir_find_entry(&res, &src_entry._ref, "..", strlen(".."));
            if (r != EOK)
                return EIO;

            ext4_dir_en_set_inode(res.dentry, dest_dir._ref.index);
            ext4_trans_set_block_dirty(res.block.buf);
            r = ext4_dir_destroy_result(&src_entry._ref, &res);
            if (r != EOK)
                return r;

        } else {
#if CONFIG_DIR_INDEX_ENABLE
            r = ext4_dir_dx_reset_parent_inode(&src_entry._ref, dest_dir._ref.index);
            if (r != EOK)
                return r;

#endif
        }

        // The directory's ".." link moves from the old parent to the new
        // one. Within the same directory, the parent's link count stays.
        if (sdvp != tdvp) {
            ext4_fs_inode_links_count_inc(&dest_dir._ref);
            dest_dir._ref.dirty = true;
            ext4_fs_inode_links_count_dec(&src_dir._ref);
            src_dir._ref.dirty = true;
        }
    }

    /* Remove old entry from the source directory */
    r = ext4_dir_remove_entry(&src_dir._ref, snm, strlen(snm));
    if (r != EOK) {
        return r;
    }

    return r;
}

static int
ext_mkdir(struct vnode *dvp, char *dirname, mode_t mode)
{
    ext_debug("mkdir %s under i-node=%li\n", dirname, dvp->v_ino);

    uint32_t len = strlen(dirname);
    if (len > NAME_MAX || len > EXT4_DIRECTORY_FILENAME_LEN) {
        return ENAMETOOLONG;
    }

    if (!S_ISDIR(mode))
        return EINVAL;

    return ext_dir_link(dvp, dirname, EXT4_DE_DIR, mode, nullptr, nullptr);
}

static int
ext_rmdir(vnode_t *dvp, vnode_t *vp, char *name)
{
    ext_debug("rmdir %s\n", name);
    return ext_dir_remove_entry(dvp, vp, name);
}

static int
ext_getattr(vnode_t *vp, vattr_t *vap)
{
    struct ext4_fs *fs = (struct ext4_fs *)vp->v_mount->m_data;

    auto_inode_ref inode_ref(fs, vp->v_ino);
    if (inode_ref._r != EOK) {
        return inode_ref._r;
    }

    vap->va_mode = ext4_inode_get_mode(&fs->sb, inode_ref._ref.inode) & ~EXT4_INODE_MODE_TYPE_MASK;

    uint32_t i_type = ext4_inode_type(&fs->sb, inode_ref._ref.inode);
    if (i_type == EXT4_INODE_MODE_DIRECTORY) {
       vap->va_type = VDIR;
    } else if (i_type == EXT4_INODE_MODE_FILE) {
        vap->va_type = VREG;
    } else if (i_type == EXT4_INODE_MODE_SOFTLINK) {
        vap->va_type = VLNK;
    }

    vap->va_nodeid = vp->v_ino;
    vap->va_size = ext4_inode_get_size(&fs->sb, inode_ref._ref.inode);
    vap->va_nlink = ext4_inode_get_links_cnt(inode_ref._ref.inode);
    ext_debug("getattr: i-node=%ld va_mode:%o, va_size:%ld\n", vp->v_ino, vap->va_mode, vap->va_size);

    bool extra_avail = ext4_get16(&fs->sb, inode_size) > EXT4_GOOD_OLD_INODE_SIZE;
    get_inode_time(inode_ref._ref.inode, vap->va_atime, access, extra_avail);
    get_inode_time(inode_ref._ref.inode, vap->va_mtime, modif, extra_avail);
    get_inode_time(inode_ref._ref.inode, vap->va_ctime, change_inode, extra_avail);

    //auto *fsid = &vnode->v_mount->m_fsid; //TODO
    //attr->va_fsid = ((uint32_t)fsid->__val[0]) | ((dev_t) ((uint32_t)fsid->__val[1]) << 32);

    return (EOK);
}

static int
ext_setattr(vnode_t *vp, vattr_t *vap)
{
    ext_debug("setattr: inode:%ld\n", vp->v_ino);
    struct ext4_fs *fs = (struct ext4_fs *)vp->v_mount->m_data;

    auto_inode_ref inode_ref(fs, vp->v_ino);
    if (inode_ref._r != EOK) {
        return inode_ref._r;
    }

    bool extra_avail = ext4_get16(&fs->sb, inode_size) > EXT4_GOOD_OLD_INODE_SIZE;
    if (vap->va_mask & AT_ATIME) {
        set_inode_time(inode_ref._ref.inode, vap->va_atime, access, extra_avail);
        inode_ref._ref.dirty = true;
    }

    if (vap->va_mask & AT_CTIME) {
        set_inode_time(inode_ref._ref.inode, vap->va_ctime, change_inode, extra_avail);
        inode_ref._ref.dirty = true;
    }

    if (vap->va_mask & AT_MTIME) {
        set_inode_time(inode_ref._ref.inode, vap->va_mtime, modif, extra_avail);
        inode_ref._ref.dirty = true;
    }

    if (vap->va_mask & AT_MODE) {
        uint32_t mode = ext4_inode_get_mode(&fs->sb, inode_ref._ref.inode);
        uint32_t inode_type = mode & EXT4_INODE_MODE_TYPE_MASK;
        uint32_t mode_to_set = (vap->va_mode & ~EXT4_INODE_MODE_TYPE_MASK) | inode_type;
        ext_debug("setattr: i-node=%ld AT_MODE, va_mode:%o, mode to set:%x\n", vp->v_ino, vap->va_mode, mode_to_set);
        ext4_inode_set_mode(&fs->sb, inode_ref._ref.inode, mode_to_set);
        inode_ref._ref.dirty = true;
    }

    return (EOK);
}

static int
ext_truncate(struct vnode *vp, off_t new_size)
{
    ext_debug("truncate i-node=%ld, new_size:%ld\n", vp->v_ino, new_size);
    struct ext4_fs *fs = (struct ext4_fs *)vp->v_mount->m_data;
    bool update_cmtimed = false;
    int r = ext_trunc_inode(fs, vp->v_ino, new_size, &update_cmtimed);
    if (update_cmtimed) {
        auto_inode_ref inode_ref(fs, vp->v_ino);
        if (inode_ref._r != EOK) {
            return inode_ref._r;
        }
        struct timespec now;
        clock_gettime(CLOCK_REALTIME, &now);
        bool extra_avail = ext4_get16(&fs->sb, inode_size) > EXT4_GOOD_OLD_INODE_SIZE;
        set_inode_time(inode_ref._ref.inode, now, change_inode, extra_avail);
        set_inode_time(inode_ref._ref.inode, now, modif, extra_avail);
        inode_ref._ref.dirty = true;
    }
    return r;
}

static int
ext_link(vnode_t *tdvp, vnode_t *svp, char *name)
{
    ext_debug("link: %s\n", name);
    uint32_t len = strlen(name);
    if (len > NAME_MAX || len > EXT4_DIRECTORY_FILENAME_LEN) {
        return ENAMETOOLONG;
    }

    uint32_t source_link_no = svp->v_ino;
    return ext_dir_link(tdvp, name, EXT4_DE_REG_FILE, 0, &source_link_no, nullptr);
}

static int
ext_fallocate(vnode_t *vp, int mode, loff_t offset, loff_t len)
{
    kprintf("[ext4] fallocate\n");
    return (EINVAL);
}

static int
ext_readlink(vnode_t *vp, uio_t *uio)
{
    ext_debug("readlink: i-node=%ld\n", vp->v_ino);
    if (vp->v_type != VLNK) {
        return EINVAL;
    }
    if (uio->uio_offset < 0) {
        return EINVAL;
    }
    if (uio->uio_resid == 0) {
        return 0;
    }

    struct ext4_fs *fs = (struct ext4_fs *)vp->v_mount->m_data;

    auto_inode_ref inode_ref(fs, vp->v_ino);
    if (inode_ref._r != EOK) {
        return inode_ref._r;
    }

    uint64_t fsize = ext4_inode_get_size(&fs->sb, inode_ref._ref.inode);
    if (fsize < sizeof(inode_ref._ref.inode->blocks)
             && !ext4_inode_get_blocks_count(&fs->sb, inode_ref._ref.inode)) {

        char *content = (char *)inode_ref._ref.inode->blocks;
        return uiomove(content, fsize, uio);
    } else {
        uint32_t block_size = ext4_sb_get_block_size(&fs->sb);
        // A symlink target is stored in at most one block (and is bounded by
        // PATH_MAX); a slow symlink never spans more.  The inode size is read
        // straight off disk and is fully attacker-controlled for a crafted
        // image, so clamp it to block_size before reading into the block_size
        // buffer -- otherwise ext_internal_read() would write @fsize bytes
        // (up to 2^64-1) into a block_size heap allocation (heap overflow).
        if (fsize > block_size) {
            return EINVAL;   // malformed symlink inode
        }
        // Also guard the read start: ext_internal_read subtracts offset from
        // fsize, so an offset past EOF would underflow the read length.
        if ((uint64_t)uio->uio_offset >= fsize) {
            return 0;
        }
        void *buf = malloc(block_size);
        if (!buf) {
            return ENOMEM;
        }
        size_t read_count = 0;
        int ret = ext_internal_read(fs, &inode_ref._ref, uio->uio_offset, buf, fsize, &read_count);
        if (ret) {
            kprintf("[ext_readlink] Error reading data\n");
            free(buf);
            return ret;
        }

        ret = uiomove(buf, read_count, uio);
        free(buf);
        return ret;
    }
}

static int
ext_fsymlink_set(struct ext4_fs *fs, uint32_t inode_no, const void *buf, uint32_t size)
{
    uint32_t block_size = ext4_sb_get_block_size(&fs->sb);
    if (size > block_size) {
        return EINVAL;
    }

    auto_inode_ref inode_ref(fs, inode_no);
    if (inode_ref._r != EOK) {
        return inode_ref._r;
    }

    /*If the size of symlink is smaller than 60 bytes*/
    if (size < sizeof(inode_ref._ref.inode->blocks)) {
        memset(inode_ref._ref.inode->blocks, 0, sizeof(inode_ref._ref.inode->blocks));
        memcpy(inode_ref._ref.inode->blocks, buf, size);
        ext4_inode_clear_flag(inode_ref._ref.inode, EXT4_INODE_FLAG_EXTENTS);
    } else {
        ext4_fs_inode_blocks_init(fs, &inode_ref._ref);

        uint32_t sblock;
        ext4_fsblk_t fblock;
        int r = ext4_fs_append_inode_dblk(&inode_ref._ref, &fblock, &sblock);
        if (r != EOK)
            return r;

        uint64_t off = fblock * block_size;
        r = ext_block_writebytes(fs->bdev, off, buf, size);
        if (r != EOK)
            return r;
    }

    ext4_inode_set_size(inode_ref._ref.inode, size);
    inode_ref._ref.dirty = true;

    return EOK;
}

static int
ext_symlink(vnode_t *dvp, char *name, char *link)
{
    ext_debug("symlink: name=%s, link:%s\n", name, link);
    uint32_t len = strlen(name);
    if (len > NAME_MAX || len > EXT4_DIRECTORY_FILENAME_LEN) {
        return ENAMETOOLONG;
    }
    struct ext4_fs *fs = (struct ext4_fs *)dvp->v_mount->m_data;
    uint32_t inode_no_created;
    int r = ext_dir_link(dvp, name, EXT4_DE_SYMLINK, 0, nullptr, &inode_no_created);
    if (r == EOK ) {
       return ext_fsymlink_set(fs, inode_no_created, link, strlen(link));
    }
    return r;
}

static int
ext_inactive(vnode_t *vp)
{
    if (vp->v_data) {
        ext_debug("inactive i-node=%ld with ref_count=%d\n", vp->v_ino, ((ext_vdata*)vp->v_data)->ref_count);
        // Free a removed file's inode, unless an unmount already did
        // (ext_delete_outstanding_inodes()).
        if (((ext_vdata*)vp->v_data)->delete_on_inactive && remove_inode_from_being_deleted(vp->v_ino)) {
            struct ext4_fs *fs = (struct ext4_fs *)vp->v_mount->m_data;
            if (vp->v_type != VDIR) {
                ext_trunc_inode(fs, vp->v_ino, 0, nullptr);
            }
            auto_inode_ref inode(fs, vp->v_ino);
            if (inode._r == EOK) {
                ext_mark_inode_deleted(inode._ref.inode);
                ext4_fs_free_inode(&inode._ref);
            }
        }
        delete (ext_vdata*)vp->v_data;
        vp->v_data = nullptr;
    } else {
        ext_debug("inactive i-node=%ld with NO v_data\n", vp->v_ino);
    }
    return EOK;
}

// vop_cache: warm the shared page cache with one page of file data so mmap
// faults (and readahead) on ext files can be served from the page cache like
// ROFS and ZFS, rather than each fault re-reading through the block layer.
//
// The uio's iov_base carries the pagecache hashkey; we read exactly one
// page-sized, page-aligned chunk at uio_offset into a freshly allocated page
// and hand it to pagecache::map_owned_read_cached_page().  Unlike ROFS/ZFS,
// whose vop_cache hands the cache a page it borrows from its own read-around
// cache or the ARC, ext allocates this page and has nowhere else to track it,
// so the OWNED variant transfers ownership to the page cache, which frees the
// page when the entry is evicted.  On a collision (another thread cached the
// same key first) the insert returns false, ownership stays with us, and we
// free our now-redundant copy.
//
// NOTE: allocate-and-copy from lwext4, not a zero-copy borrow-and-pin.
// lwext4's block cache buffers are not page-aligned/shareable the way ROFS's
// read-around cache is, so copying is the correct first step; a borrow-and-pin
// bridge like the ZFS ARC one can come later if it shows up hot.
static int
ext_map_cached_page(struct vnode *vp, struct file *fp, struct uio *uio)
{
    if (vp->v_type == VDIR)
        return EISDIR;
    if (vp->v_type != VREG)
        return EINVAL;
    if (uio->uio_offset < 0)
        return EINVAL;
    if (uio->uio_offset >= (off_t)vp->v_size)
        return 0;
    if (uio->uio_resid != EXT_PAGE_SIZE)
        return EINVAL;
    if (uio->uio_offset % EXT_PAGE_SIZE)
        return EINVAL;

    struct ext4_fs *fs = (struct ext4_fs *)vp->v_mount->m_data;
    auto_inode_ref inode_ref(fs, vp->v_ino);
    if (inode_ref._r != EOK) {
        return inode_ref._r;
    }

    void *page = memory::alloc_page();
    if (!page) {
        return ENOMEM;
    }
    // Read up to a page; if the file's last page is short, the tail stays zero
    // (alloc_page does not zero, so zero it first to avoid leaking stale data).
    memset(page, 0, EXT_PAGE_SIZE);
    uint64_t fsize = ext4_inode_get_size(&fs->sb, inode_ref._ref.inode);
    size_t want = std::min((uint64_t)EXT_PAGE_SIZE,
                           fsize - (uint64_t)uio->uio_offset);
    size_t got = 0;
    int ret = ext_internal_read(fs, &inode_ref._ref, uio->uio_offset, page,
                                want, &got);
    if (ret) {
        memory::free_page(page);
        return ret;
    }
    if (!pagecache::map_owned_read_cached_page(
            (pagecache::hashkey *)uio->uio_iov->iov_base, page)) {
        // Another thread cached the same key first; the insert did not take
        // ownership, so free our now-redundant copy to avoid a leak.
        memory::free_page(page);
    }
    uio->uio_resid = 0;
    return 0;
}

#define ext_seek        ((vnop_seek_t)vop_nullop)

struct vnops ext_vnops = {
    ext_open,       /* open */
    ext_close,      /* close */
    ext_read,       /* read */
    ext_write,      /* write */
    ext_seek,       /* seek */
    ext_ioctl,      /* ioctl */
    ext_fsync,      /* fsync */
    ext_readdir,    /* readdir */
    ext_lookup,     /* lookup */
    ext_create,     /* create */
    ext_remove,     /* remove */
    ext_rename,     /* rename */
    ext_mkdir,      /* mkdir */
    ext_rmdir,      /* rmdir */
    ext_getattr,    /* getattr */
    ext_setattr,    /* setattr */
    ext_inactive,   /* inactive */
    ext_truncate,   /* truncate */
    ext_link,       /* link */
    ext_map_cached_page, /* cache (vop_cache) */
    ext_fallocate,  /* fallocate */
    ext_readlink,   /* read link */
    ext_symlink,    /* symbolic link */
};

