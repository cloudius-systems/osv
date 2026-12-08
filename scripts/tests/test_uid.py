# Copyright (C) 2026 Greg Burd
#
# This work is open source software, licensed under the terms of the
# BSD license as described in the LICENSE file in the top-level directory.

# --uid=N must make applications run as user N.  Boot with --uid=70 and run
# tests/tst-uid.cc with the argument 70.  Wait for its summary line: a loader
# that does not know the option powers off without running the test.

from tests.testing import *
import os

arch = os.uname().machine
def set_arch(_arch):
    global arch
    arch = _arch

@test
def uid_option():
    run_args = []
    if os.uname().machine != arch:
        run_args += ['--arch', arch]
    guest = Guest(['-e', '--uid=70 /tests/tst-uid.so 70'], run_py_args=run_args)
    line = wait_for_line_starts(guest, 'SUMMARY: ')
    guest.join()
    assert line.endswith(' 0 failures'), line
