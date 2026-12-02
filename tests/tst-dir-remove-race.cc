/*
 * Copyright (C) 2026 Greg Burd
 *
 * This work is open source software, licensed under the terms of the
 * BSD license as described in the LICENSE file in the top-level directory.
 */

// A new entry in an empty directory must not be lost while another thread
// removes that directory with rmdir(), or replaces it with rename().
//
// Each round makes two empty directories, s and t. One thread calls
// rmdir(t), or rename(s, t), while another creates t/n (a file, a
// directory, a symbolic link or a hard link, in turn). Linux allows these
// outcomes:
//  - the create came first, so t is not empty and the removal fails with
//    ENOTEMPTY (or EEXIST, which POSIX also allows);
//  - the removal came first, so the create fails with ENOENT (t is gone),
//    or, after rename(), succeeds in the directory now called t;
// so after a rename() that succeeded, a create that succeeded left t/n,
// and an rmdir() never succeeds together with the create. A round where
// both succeed and t/n does not exist lost the new entry. The removal and
// the create must each succeed in some rounds, or the threads never raced.
//
// Runs in the directory given (default /tmp) and, on OSv, in a private
// ramfs mount too. Passes on Linux:
//   g++ -pthread tests/tst-dir-remove-race.cc -o /tmp/r && /tmp/r /tmp
//
// Usage: tst-dir-remove-race [dir [rounds]]   (default /tmp, 20000)

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>

#include <fcntl.h>
#include <pthread.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <unistd.h>

static long bad;

static void fail(const char *what, const std::string &where, int err)
{
    if (bad++ < 20) {
        printf("FAIL: %s in %s: %s\n", what, where.c_str(), strerror(err));
    }
}

enum create_op { op_file, op_dir, op_symlink, op_link, op_count };

// Creates n with op; returns 0 or an errno value.
static int create(create_op op, const std::string &n, const std::string &other)
{
    int r = 0;
    switch (op) {
    case op_file: {
        int fd = open(n.c_str(), O_CREAT | O_EXCL | O_WRONLY, 0644);
        if (fd >= 0) {
            close(fd);
        }
        r = fd < 0 ? -1 : 0;
        break;
    }
    case op_dir:
        r = mkdir(n.c_str(), 0755);
        break;
    case op_symlink:
        r = symlink("target", n.c_str());
        break;
    default:
        r = link(other.c_str(), n.c_str());
        break;
    }
    return r ? errno : 0;
}

static void remove_entry(const std::string &n)
{
    if (unlink(n.c_str()) != 0) {
        rmdir(n.c_str());
    }
}

// One race's state. The main thread sets op and the paths before each
// round; the barrier orders those writes before the two threads read them,
// and their results before the main thread reads those.
struct race {
    std::string dir, s, t, n, other;
    bool use_rename;
    int ops;       // how many create_op values this file system supports
    int rounds;
    pthread_barrier_t bar;
    create_op op;
    int remove_err, create_err;
};

static void remover(race *r)
{
    for (int i = 0; i < r->rounds; i++) {
        pthread_barrier_wait(&r->bar);
        int ret = r->use_rename ? rename(r->s.c_str(), r->t.c_str()) : rmdir(r->t.c_str());
        r->remove_err = ret ? errno : 0;
        pthread_barrier_wait(&r->bar);
    }
}

static void creator(race *r)
{
    for (int i = 0; i < r->rounds; i++) {
        pthread_barrier_wait(&r->bar);
        r->create_err = create(r->op, r->n, r->other);
        pthread_barrier_wait(&r->bar);
    }
}

struct outcome {
    long removed, created, both, lost;
};

// Checks one round's outcome against the ones Linux allows.
static void check_round(race &r, outcome &o)
{
    const char *call = r.use_rename ? "rename(s, t)" : "rmdir(t)";
    // POSIX allows EEXIST too; tst-rename checks rename()'s errno.
    if (r.remove_err && r.remove_err != ENOTEMPTY && r.remove_err != EEXIST) {
        fail(call, r.dir, r.remove_err);
    }
    if (r.create_err && r.create_err != ENOENT) {
        fail("create t/n", r.dir, r.create_err);
    }
    o.removed += !r.remove_err;
    o.created += !r.create_err;
    if (r.remove_err || r.create_err) {
        return;
    }
    o.both++;
    struct stat st;
    if (!r.use_rename || lstat(r.n.c_str(), &st) != 0) {
        o.lost++;
    }
}

// Runs rounds of one race in dir. Returns the number of lost entries.
static long run(const std::string &dir, bool use_rename, int rounds)
{
    race r;
    r.dir = dir;
    r.s = dir + "/s";
    r.t = dir + "/t";
    r.n = r.t + "/n";
    r.other = dir + "/other";
    r.use_rename = use_rename;
    r.rounds = rounds;
    pthread_barrier_init(&r.bar, nullptr, 3);

    // Hard links only where the file system has them (OSv's ramfs does not).
    int fd = open(r.other.c_str(), O_CREAT | O_WRONLY, 0644);
    if (fd < 0) {
        fail("create", r.other, errno);
    }
    close(fd);
    std::string probe = dir + "/probe";
    r.ops = link(r.other.c_str(), probe.c_str()) == 0 ? op_count : op_link;
    unlink(probe.c_str());

    std::thread a(remover, &r), b(creator, &r);
    outcome o = {};
    for (int i = 0; i < rounds; i++) {
        r.op = (create_op)(i % r.ops);
        if (mkdir(r.s.c_str(), 0755) != 0 || mkdir(r.t.c_str(), 0755) != 0) {
            fail("mkdir s, t", dir, errno);
        }
        pthread_barrier_wait(&r.bar);
        pthread_barrier_wait(&r.bar);
        check_round(r, o);
        remove_entry(r.n);
        rmdir(r.t.c_str());
        rmdir(r.s.c_str());
    }
    a.join();
    b.join();
    pthread_barrier_destroy(&r.bar);
    unlink(r.other.c_str());

    bool ok = o.lost == 0 && o.removed > 0 && o.created > 0;
    printf("%s: %s: %s vs create t/n: %d rounds, removed %ld, created %ld, "
           "both succeeded %ld, new entry lost %ld%s\n",
           ok ? "PASS" : "FAIL", dir.c_str(), use_rename ? "rename(s, t)" : "rmdir(t)",
           rounds, o.removed, o.created, o.both, o.lost,
           o.removed && o.created ? "" : " (the two calls never raced)");
    bad += !ok;
    return o.lost;
}

static void test_in(const std::string &dir, int rounds)
{
    if (mkdir(dir.c_str(), 0755) != 0 && errno != EEXIST) {
        fail("mkdir", dir, errno);
        return;
    }
    run(dir, false, rounds);
    run(dir, true, rounds);
}

int main(int argc, char **argv)
{
    std::string base = argc > 1 ? argv[1] : "/tmp";
    int rounds = argc > 2 ? atoi(argv[2]) : 20000;

    std::string dir = base + "/tst-dir-remove-race";
    test_in(dir, rounds);
    rmdir(dir.c_str());

#ifdef __OSV__
    std::string mnt = base + "/tst-dir-remove-race-ramfs";
    if (mkdir(mnt.c_str(), 0755) != 0 && errno != EEXIST) {
        fail("mkdir", mnt, errno);
    } else if (mount("none", mnt.c_str(), "ramfs", 0, nullptr) != 0) {
        fail("mount ramfs", mnt, errno);
    } else {
        test_in(mnt + "/d", rounds);
        rmdir((mnt + "/d").c_str());
        if (umount(mnt.c_str()) != 0) {
            fail("umount", mnt, errno);
        }
    }
    rmdir(mnt.c_str());
#endif

    printf("%s: %ld problem(s)\n", bad ? "FAIL" : "PASS", bad);
    return bad ? 1 : 0;
}
