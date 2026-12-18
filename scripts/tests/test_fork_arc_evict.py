# Copyright (C) 2026 Greg Burd
#
# This work is open source software, licensed under the terms of the
# BSD license as described in the LICENSE file in the top-level directory.

# Forked writers must survive waiting for ARC eviction.  Boot with
# --zfs-arc-max=64M, so that the ARC is smaller than the data the writers push
# through it, and run tests/misc-fork-arc-evict.cc: four forked children each
# write a file, then read it back eight times, and wait in
# arc_wait_for_eviction() for the eviction thread to signal them.  The ARC
# ceiling, not the guest's memory, is what makes them wait: without it the
# default ARC holds more than the test image has room for.  The children need
# about 4 x 30 MiB of live data to wait reliably; the program sizes its files
# from the free space and skips if that is too small.

from tests.testing import *
import os

arch = os.uname().machine
def set_arch(_arch):
    global arch
    arch = _arch

@test
def fork_arc_evict():
    manifest = os.path.join(osv_base, 'build/last/usr.manifest')
    with open(manifest) as f:
        if '/tests/misc-fork-arc-evict.so' not in f.read():
            print('SKIP (not an OpenZFS image)', end=' ')
            return
    run_args = []
    if os.uname().machine != arch:
        run_args += ['--arch', arch]
    guest = Guest(['-e', '--power-off-on-abort --zfs-arc-max=64M /tests/misc-fork-arc-evict.so'],
                  run_py_args=run_args)
    line = wait_for_line_starts(guest, 'arc-evict ')
    guest.join()
    if line.startswith('arc-evict skip: '):
        print('SKIP (%s)' % line[len('arc-evict skip: '):], end=' ')
        return
    assert line.endswith(' 0 failures'), line
