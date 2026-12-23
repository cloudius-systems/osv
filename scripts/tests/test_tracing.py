from tests.testing import *
import os
import subprocess
import socket

arch = os.uname().machine
def set_arch(_arch):
    global arch
    arch = _arch

@test
def tracing_smoke_test():
    global arch
    run_args = []
    if os.uname().machine != arch:
        run_args=['--arch', arch]
    path = '/this/path/does/not/exist'
    # Use a free port for the guest's gdb server instead of run.py's default
    # 1234, which another QEMU on this host may already hold.
    with socket.socket() as s:
        s.bind(('', 0))
        gdb_port = s.getsockname()[1]
    guest = Guest(['--trace=vfs_*,net_packet*,sched_wait*', '--trace-backtrace', '-e', path,
        '--gdb', str(gdb_port)],
        hold_with_poweroff=True, show_output_on_error=False, scan_for_failed_to_load_object_error=False,
        run_py_args=run_args)
    try:
        wait_for_line(guest, 'Failed to load object: %s. Powering off.' % path)

        trace_script = os.path.join(osv_base, 'scripts', 'trace.py')

        if os.path.exists('tracefile'):
            os.remove('tracefile')

        assert(subprocess.call([trace_script, 'extract', '--remote', '127.0.0.1:%d' % gdb_port]) == 0)

        summary_output = subprocess.check_output([trace_script, 'summary', '--timed']).decode()
        summary, timed_summary = summary_output.split('Timed tracepoints')

        assert('vfs_open' in summary)
        assert('vfs_open_err' in summary)

        assert('vfs_pwritev' in timed_summary)
        assert('vfs_open' in timed_summary)

        samples = subprocess.check_output([trace_script, 'list']).decode()
        assert('vfs_open             "%s" 0x0 00' % path in samples)
        assert('vfs_open_err         2' in samples)

        samples = subprocess.check_output([trace_script, 'list-timed']).decode()
        assert('vfs_open             "%s" 0x0 00' % path in samples)

        profile = subprocess.check_output([trace_script, 'prof-timed', '-t', 'vfs_open']).decode()
        assert('open' in profile)
        assert('elf::program::get_library' in profile)

        profile = subprocess.check_output([trace_script, 'prof-wait']).decode()
        assert('sched::thread::wait()' in profile)

        profile = subprocess.check_output([trace_script, 'prof']).decode()
        assert('sched::thread::wait()' in profile)
        assert('elf::program::get_library' in profile)

        tcpdump = subprocess.check_output([trace_script, 'tcpdump']).decode()
        assert('0.0.0.0.68 > 255.255.255.255.67: BOOTP/DHCP, Request from' in tcpdump)
        assert('192.168.122.1.67 > 255.255.255.255.68: BOOTP/DHCP, Reply' in tcpdump)

        tcpdump = subprocess.check_output([trace_script, 'list', '--tcpdump']).decode()
        assert('0.0.0.0.68 > 255.255.255.255.67: BOOTP/DHCP, Request from' in tcpdump)
        assert('192.168.122.1.67 > 255.255.255.255.68: BOOTP/DHCP, Reply' in tcpdump)
    finally:
        guest.kill()
