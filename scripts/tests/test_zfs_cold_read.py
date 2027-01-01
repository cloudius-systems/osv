# Copyright (C) 2026 Greg Burd
#
# This work is open source software, licensed under the terms of the
# BSD license as described in the LICENSE file in the top-level directory.

# Sequential readers must not run a small guest with OpenZFS out of memory.
# One boot writes 4 files of 48 MiB on the ZFS root, which fit in an image of
# the default size.  A fresh boot with 256 MiB of memory, so with a cold
# cache, then reads each file in its own thread from a disk limited to 100
# MB/s, so that prefetch reads queue up.  If they fill the ARC, which can't
# evict a buffer that is being read, that guest aborts with "Out of memory"
# or hangs.  The last boot deletes the files, so they don't stay in the
# shared test image.

from tests.testing import *
import os
import threading

arch = os.uname().machine
def set_arch(_arch):
    global arch
    arch = _arch

def run_reader(args, run_args=[]):
    run_args = ['-c', '4'] + run_args
    if os.uname().machine != arch:
        run_args += ['--arch', arch]
    guest = Guest(['-e', '--power-off-on-abort /tests/misc-zfs-cold-read.so ' + args],
                  run_py_args=run_args)
    # Without -j, test.py has no time limit of its own for a hung guest.
    timer = threading.Timer(120, guest.stop, ['still running after 120 s'])
    timer.start()
    try:
        guest.join()
    finally:
        timer.cancel()
    return guest.output

@test
def zfs_cold_read():
    manifest = os.path.join(osv_base, 'build/last/usr.manifest')
    with open(manifest) as f:
        if '/tests/misc-zfs-cold-read.so' not in f.read():
            print('SKIP (not an OpenZFS image)', end=' ')
            return
    try:
        assert 'cold-read: created' in run_reader('create 4 48')
        assert ' failed=0' in run_reader('read 4 48', ['-m', '256M',
            '--pass-args=-set drive.hd0.throttling.bps-read=100000000'])
    finally:
        assert 'cold-read: deleted' in run_reader('delete 4')
