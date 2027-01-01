# Copyright (C) 2026 Yutaka Matsubara
#
# This work is open source software, licensed under the terms of the
# BSD license as described in the LICENSE file in the top-level directory.

# Running low on memory must not abort the guest while a cache can still give
# memory back.  Each mode of misc-lowmem.so uses up the memory of a small guest
# in its own boot, because a failure ends the guest.  The guests have 256 MiB,
# because an OpenZFS root does not boot with 128 MiB.

from tests.testing import *
import os

arch = os.uname().machine
def set_arch(_arch):
    global arch
    arch = _arch

def run_mode(mode):
    run_args = ['-m', '256M']
    if os.uname().machine != arch:
        run_args += ['--arch', arch]
    guest = Guest(['-e', '--power-off-on-abort /tests/misc-lowmem.so ' + mode],
                  run_py_args=run_args)
    wait_for_line(guest, 'lowmem: PASS')
    guest.join()

@test
def lowmem_late_waiter():
    run_mode('late-waiter')

@test
def lowmem_fragmented():
    run_mode('fragmented')
