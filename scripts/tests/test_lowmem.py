# Copyright (C) 2026 Yutaka Matsubara
#
# This work is open source software, licensed under the terms of the
# BSD license as described in the LICENSE file in the top-level directory.

# Running low on memory must not abort the guest while a cache can still give
# memory back.  Each mode of misc-lowmem.so uses up the memory of a small guest
# in its own boot, because a failure ends the guest.  The "prefetched" mode
# needs a ZFS root; it reads a file that another boot created, so that the file
# is not cached.  The guests have 256 MiB, because an OpenZFS root does not boot
# with 128 MiB.

from tests.testing import *
import os

arch = os.uname().machine
def set_arch(_arch):
    global arch
    arch = _arch

def run_mode(mode, expected='lowmem: PASS', memory='256M'):
    run_args = ['-m', memory]
    if os.uname().machine != arch:
        run_args += ['--arch', arch]
    guest = Guest(['-e', '--power-off-on-abort /tests/misc-lowmem.so ' + mode],
                  run_py_args=run_args)
    wait_for_line(guest, expected)
    guest.join()

@test
def lowmem_late_waiter():
    run_mode('late-waiter')

@test
def lowmem_fragmented():
    run_mode('fragmented')

@test
def lowmem_zfs_prefetched():
    manifest = os.path.join(osv_base, 'build/last/usr.manifest')
    with open(manifest) as f:
        files = f.read()
    if '/tests/misc-zfs-arc-probe.so' not in files:
        print('SKIP (not a ZFS image)', end=' ')
        return
    if '/tests/tst-zfs-recordsize.so' in files:
        # OpenZFS does not read ahead far enough to use up the memory.
        print('SKIP (OpenZFS)', end=' ')
        return
    run_mode('create', 'lowmem: created')
    try:
        run_mode('prefetched', memory='128M')
    finally:
        run_mode('delete', 'lowmem: deleted')
