# Copyright (C) 2026 Greg Burd
#
# This work is open source software, licensed under the terms of the
# BSD license as described in the LICENSE file in the top-level directory.

# A failed assertion must be reported even if its text is in a page of the
# application that isn't mapped.  tests/misc-abort-message.cc fails such an
# assertion.  Check that the guest prints it and then powers off, and stop the
# guest if it hangs instead.

from tests.testing import *
import os
import threading

arch = os.uname().machine
def set_arch(_arch):
    global arch
    arch = _arch

@test
def abort_message():
    run_args = []
    if os.uname().machine != arch:
        run_args += ['--arch', arch]
    # The message is one of the patterns that make Guest.join() fail, so read
    # the output until the guest exits instead.
    guest = Guest(['-e', '--power-off-on-abort /tests/misc-abort-message.so'],
                  run_py_args=run_args, show_output_on_error=False)
    timer = threading.Timer(120, guest.stop, ['still running after 120 s'])
    timer.start()
    try:
        lines = list(guest.read_lines())
    finally:
        timer.cancel()
    output = '\n'.join(lines)
    assert guest.stop_reason is None, guest.stop_reason + ':\n' + output
    assert 'Assertion failed: this text is alone in its page (' in output, output
