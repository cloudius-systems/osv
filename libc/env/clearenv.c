#define _GNU_SOURCE
#include <stdlib.h>
#include <unistd.h>

extern char **__environ;

// OSv runs applications built against glibc, whose clearenv() only drops the
// environ array: it never frees the strings, including those allocated by
// setenv() (glibc keeps them for the life of the process). Programs rely on
// this - e.g. Redis's setproctitle.c keeps a shallow copy of environ across
// clearenv() and then reads and writes the strings. Musl's clearenv() frees
// the strings that its setenv() allocated, which turns such code into a
// use-after-free. Keep glibc's behavior.
int clearenv(void)
{
	__environ = 0;
	return 0;
}
