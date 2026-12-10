#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <stdlib.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <errno.h>

/* As on Linux, ftruncate() needs a regular file open for writing. */
static int ftruncate_fails_einval(const char *what, const char *path, int flags)
{
	int fd = open(path, flags);
	if (fd < 0) {
		perror(what);
		return 0;
	}
	int ret = ftruncate(fd, 1);
	int error = errno;
	close(fd);
	if (ret != -1 || error != EINVAL) {
		printf("ftruncate of %s: got %d (%s), expected EINVAL\n",
		       what, ret, ret ? strerror(error) : "success");
		return 0;
	}
	return 1;
}

int main(int argc, char const *argv[])
{
	char path[64];

	strcpy(path, "/tmp/tst-truncateXXXXXX");
	int fd = mkstemp(path);
	if (fd < 0) {
		perror("mkstemp");
		return 1;
	}

	if (write(fd, "123", 3) != 3) {
		perror("write");
		return 1;
	}

	close(fd);

	if (truncate64(path, 2)) {
		perror("truncate64");
		return 1;
	}

	char buf[3];
	fd = open(path, O_RDWR);
	if (fd < 0) {
		perror("open");
		return 1;
	}

	int count = read(fd, buf, sizeof(buf));
	if (count != 2) {
		perror("read");
		return 1;
	}

	close(fd);

	const char *dir = "/tmp/tst-truncate-dir";
	if (mkdir(dir, 0755)) {
		perror("mkdir");
		return 1;
	}
	int fails = 0;
	fails += !ftruncate_fails_einval("a read-only file", path, O_RDONLY);
	fails += !ftruncate_fails_einval("a directory", dir, O_RDONLY);
	fails += !ftruncate_fails_einval("/dev/null", "/dev/null", O_WRONLY);
	rmdir(dir);
	if (fails) {
		return 1;
	}

	struct stat st;
	if (stat(path, &st) || st.st_size != 2) {
		printf("the read-only ftruncate changed the file size\n");
		return 1;
	}

	fd = open(path, O_WRONLY);
	if (fd < 0 || ftruncate(fd, 1)) {
		perror("ftruncate of a file open for writing");
		return 1;
	}
	close(fd);

	if (stat(path, &st) || st.st_size != 1) {
		printf("ftruncate did not set the file size\n");
		return 1;
	}

	unlink(path);
	printf("Ok\n");
	return 0;
}
