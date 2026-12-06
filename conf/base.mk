conf_preempt=1
conf_tracing=0
conf_debug_memory=0

# debug level logging (enabled automatically in mode=debug)
conf_logger_debug=0

conf_debug_elf=0
conf_hide_symbols=0
conf_linker_extra_options=
conf_cxx_level=gnu++14

conf_lazy_stack=0
conf_lazy_stack_invariant=0

conf_sched_wake_pull=0

# Named locales from glibc-format data (libc/locale/locale-data.cc). 0: only
# the built-in C and C.UTF-8 locales.
conf_locale=0

# IPv6 (the FreeBSD netinet6 stack).  Off by default: its neighbor discovery
# code is not yet thread safe (see documentation/ipv6.md).
conf_networking_ipv6=0
