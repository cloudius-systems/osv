/*
 * Copyright (C) 2026 Greg Burd
 *
 * This work is open source software, licensed under the terms of the
 * BSD license as described in the LICENSE file in the top-level directory.
 */

// Check the user id applications run as.  Run with no argument, they run as
// root (uid 0); scripts/tests/test_uid.py also boots OSv with --uid=N and runs
// this test with the argument N.  In both cases the identity calls, the
// password database and the owner of the files the application creates must
// agree on that id, and an application that is not root must not become root.

#include <sys/ipc.h>
#include <sys/shm.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <errno.h>
#include <fcntl.h>
#include <pwd.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

static int tests = 0, fails = 0;

static void expect(bool ok, const char *what, long saw)
{
    ++tests;
    if (!ok) {
        ++fails;
        printf("FAIL: %s (saw %ld)\n", what, saw);
    }
}

// The owner stat() reports for a file and a directory the test creates, for
// the root directory, which the image builder created, and the owner a socket
// and a SysV shared memory segment the test creates report, as on Linux.
static void check_owners(uid_t uid)
{
    const char *dir = "/tmp/tst-uid.d";
    const char *file = "/tmp/tst-uid.f";
    struct stat st;

    rmdir(dir);
    unlink(file);
    expect(mkdir(dir, 0700) == 0, "mkdir", errno);
    expect(stat(dir, &st) == 0 && st.st_uid == uid, "a new directory is owned by the user",
           st.st_uid);
    int fd = open(file, O_CREAT | O_EXCL | O_WRONLY, 0600);
    expect(fd >= 0, "open(O_CREAT)", errno);
    expect(fstat(fd, &st) == 0 && st.st_uid == uid, "a new file is owned by the user", st.st_uid);
    close(fd);
    expect(stat("/", &st) == 0 && st.st_uid == uid, "/ is owned by the user", st.st_uid);
    rmdir(dir);
    unlink(file);

    int s = socket(AF_INET, SOCK_STREAM, 0);
    expect(s >= 0, "socket()", errno);
    expect(fstat(s, &st) == 0 && st.st_uid == uid, "a new socket is owned by the user", st.st_uid);
    close(s);
    int id = shmget(IPC_PRIVATE, 4096, IPC_CREAT | 0600);
    expect(id >= 0, "shmget()", errno);
    struct shmid_ds ds;
    expect(shmctl(id, IPC_STAT, &ds) == 0 && ds.shm_perm.uid == uid && ds.shm_perm.cuid == uid,
           "a new segment's IPC_STAT owner and creator are the user", ds.shm_perm.uid);
    shmctl(id, IPC_RMID, nullptr);
}

int main(int argc, char **argv)
{
    uid_t uid = argc > 1 ? atoi(argv[1]) : 0;

    expect(getuid() == uid, "getuid()", getuid());
    expect(geteuid() == uid, "geteuid()", geteuid());
    expect(getgid() == 0, "getgid()", getgid());
    struct passwd *pw = getpwuid(getuid());
    expect(pw && pw->pw_uid == uid, "getpwuid(getuid())->pw_uid", pw ? pw->pw_uid : -1);
    pw = getpwnam("osv");
    expect(pw && pw->pw_uid == uid, "getpwnam()->pw_uid", pw ? pw->pw_uid : -1);
    check_owners(uid);

    // Changing to the id the process already has succeeds.  A process that
    // is not root may not become root, as on Linux.
    expect(setuid(uid) == 0, "setuid(own id)", errno);
    expect(seteuid(uid) == 0, "seteuid(own id)", errno);
    expect(setresuid(-1, uid, -1) == 0, "setresuid(-1, own id, -1)", errno);
    expect(setreuid(uid, -1) == 0, "setreuid(own id, -1)", errno);
    if (uid != 0) {
        errno = 0;
        expect(setuid(0) == -1 && errno == EPERM, "setuid(0) fails with EPERM", errno);
        errno = 0;
        expect(seteuid(0) == -1 && errno == EPERM, "seteuid(0) fails with EPERM", errno);
        errno = 0;
        expect(setuid(uid + 1) == -1 && errno == EPERM, "setuid(another id) fails with EPERM", errno);
        errno = 0;
        expect(setresuid(-1, 0, -1) == -1 && errno == EPERM, "setresuid(-1, 0, -1) fails", errno);
        errno = 0;
        expect(setreuid(-1, 0) == -1 && errno == EPERM, "setreuid(-1, 0) fails", errno);
        expect(geteuid() == uid, "geteuid() after the refused changes", geteuid());
    }

    printf("SUMMARY: %d tests, %d failures\n", tests, fails);
    return fails == 0 ? 0 : 1;
}
