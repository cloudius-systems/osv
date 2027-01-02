# Copyright (C) 2026 Greg Burd
#
# This work is open source software, licensed under the terms of the
# BSD license as described in the LICENSE file in the top-level directory.

# A guest that resets has to boot again, from memory that still holds what the
# previous boot left there.  tests/misc-reboot.cc reboots as soon as it runs.

from tests.testing import *
import os

arch = os.uname().machine
def set_arch(_arch):
    global arch
    arch = _arch

@test
def reboot():
    if arch == 'aarch64':
        print('SKIP (x86_64 only)', end=' ')
        return
    guest = Guest(['-e', '/tests/misc-reboot.so'])
    boots = reboots = 0
    for line in guest.read_lines():
        boots += 'OSv v' in line
        reboots += line.endswith('Rebooting...')
        # A boot that fails resets the guest too, before the program runs.
        if reboots == 3 or boots > reboots + 1:
            break
    guest.kill()
    assert reboots == 3, 'boot %d failed' % (boots - 1)
