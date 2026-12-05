/*
 * Copyright (C) 2026 Nadav Har'El
 *
 * This work is open source software, licensed under the terms of the
 * BSD license as described in the LICENSE file in the top-level directory.
 */

// Renames a directory and one of its descendants concurrently, while other
// threads use the paths of the descendants through descriptors opened on
// them: fstatat(), openat(), utimensat() and futimens() rebuild a path from
// the descriptor's dentry, and /proc/self/maps prints the path of a mapped
// file. A rename gives every live dentry below the renamed directory a new
// path and frees the old one, so this used to crash on a freed path, in
// dentry_move() or in one of those readers. The crash is reliable with
// conf_debug_memory=1 and only occasional without it.
//
// It runs in /tmp/tst-rename-concurrent, and then on a ramfs it mounts. It
// aborts if the threads make no progress for a second, so that a deadlock
// fails the test instead of hanging the guest.
//
// Usage: tst-rename-concurrent.so [seconds per file system]

#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <string>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>
#include <vector>

static std::atomic<long> ops{0};
static std::atomic<long> unexpected{0};

// ENOENT is expected: a path through the descriptor's directory can stop
// existing between being built and being looked up.
static void note(int r, const char *what)
{
    ops++;
    if (r < 0 && errno != ENOENT) {
        unexpected++;
        printf("unexpected error from %s: %s\n", what, strerror(errno));
    }
}

// Removes path and everything below it, if it exists.
static void remove_tree(const std::string& path)
{
    struct stat st;
    if (lstat(path.c_str(), &st) != 0) {
        return;
    }
    // Remove anything but a directory - including a symbolic link, which
    // lstat() doesn't follow - with unlink().
    if (!S_ISDIR(st.st_mode)) {
        unlink(path.c_str());
        return;
    }
    DIR *dir = opendir(path.c_str());
    if (!dir) {
        return;
    }
    std::vector<std::string> names;
    while (struct dirent *e = readdir(dir)) {
        if (strcmp(e->d_name, ".") && strcmp(e->d_name, "..")) {
            names.push_back(e->d_name);
        }
    }
    closedir(dir);
    for (auto& name : names) {
        remove_tree(path + "/" + name);
    }
    rmdir(path.c_str());
}

static bool run(const std::string& top, int seconds)
{
    std::string A = top + "/A", Z = top + "/Z";
    // The root file system keeps what an earlier run left behind.
    remove_tree(A);
    remove_tree(Z);
    for (auto& p : {A, A + "/b", A + "/b/c", A + "/b/c/d"}) {
        if (mkdir(p.c_str(), 0755) != 0) {
            printf("FAIL: mkdir %s: %s\n", p.c_str(), strerror(errno));
            return false;
        }
    }
    std::string f = A + "/b/c/d/f";
    int fd = open(f.c_str(), O_CREAT | O_RDWR, 0644);
    if (fd < 0 || ftruncate(fd, 4096) != 0) {
        printf("FAIL: create %s: %s\n", f.c_str(), strerror(errno));
        return false;
    }
    // A mapping of f, so that /proc/self/maps prints f's path.
    void *map = mmap(nullptr, 4096, PROT_READ, MAP_SHARED, fd, 0);
    if (map == MAP_FAILED) {
        printf("FAIL: mmap %s: %s\n", f.c_str(), strerror(errno));
        return false;
    }
    int fd_b = open((A + "/b").c_str(), O_RDONLY | O_DIRECTORY);
    int fd_c = open((A + "/b/c").c_str(), O_RDONLY | O_DIRECTORY);
    int fd_d = open((A + "/b/c/d").c_str(), O_RDONLY | O_DIRECTORY);
    if (fd_b < 0 || fd_c < 0 || fd_d < 0) {
        printf("FAIL: open the directories under %s: %s\n", A.c_str(), strerror(errno));
        return false;
    }

    std::atomic<bool> stop{false};
    long ops_before = ops;
    std::vector<std::thread> threads;
    // Rename the top directory back and forth.
    threads.emplace_back([&] {
        while (!stop) {
            note(rename(A.c_str(), Z.c_str()), "rename A to Z");
            note(rename(Z.c_str(), A.c_str()), "rename Z to A");
        }
    });
    // Rename c back and forth, under whichever name the top directory has
    // at the moment; the other name fails with ENOENT.
    threads.emplace_back([&] {
        while (!stop) {
            for (auto& t : {A, Z}) {
                note(rename((t + "/b/c").c_str(), (t + "/b/y").c_str()), "rename c to y");
                note(rename((t + "/b/y").c_str(), (t + "/b/c").c_str()), "rename y to c");
            }
        }
    });
    // Readers of the descendants' paths.
    threads.emplace_back([&] {
        while (!stop) {
            struct stat st;
            note(fstatat(fd_b, "c/d/f", &st, 0), "fstatat");
            int g = openat(fd_d, "f", O_RDONLY);
            note(g, "openat");
            if (g >= 0) {
                close(g);
            }
        }
    });
    threads.emplace_back([&] {
        while (!stop) {
            note(utimensat(fd_c, "d", nullptr, 0), "utimensat");
            note(futimens(fd_d, nullptr), "futimens");
        }
    });
    threads.emplace_back([&] {
        std::vector<char> buf(65536);
        while (!stop) {
            int m = open("/proc/self/maps", O_RDONLY);
            note(m, "open /proc/self/maps");
            if (m >= 0) {
                while (read(m, buf.data(), buf.size()) > 0) {
                }
                close(m);
            }
        }
    });

    long last = -1;
    for (int s = 0; s < seconds; s++) {
        sleep(1);
        long now = ops;
        if (now == last) {
            printf("FAIL: no progress for a second after %ld operations: deadlock\n", now);
            fflush(stdout);
            abort();
        }
        last = now;
    }
    stop = true;
    for (auto& t : threads) {
        t.join();
    }

    // Wherever the renames stopped, put the names back, and check that the
    // tree has only the names it should have. A lookup that raced a rename
    // used to leave a dentry under a name that was gone; a later lookup of
    // that name then found it, and a rename to it saw the same file and did
    // nothing.
    rename(Z.c_str(), A.c_str());
    rename((A + "/b/y").c_str(), (A + "/b/c").c_str());
    struct stat st;
    bool ok = true;
    for (auto& p : {Z, A + "/b/y", A + "/b/y/d/f"}) {
        if (stat(p.c_str(), &st) == 0) {
            printf("FAIL: %s exists after the renames back\n", p.c_str());
            ok = false;
        }
    }
    if (stat(f.c_str(), &st) != 0) {
        printf("FAIL: stat(%s) after the renames back: %s\n", f.c_str(), strerror(errno));
        ok = false;
    }

    // Check that the descriptors on c and d resolve to their real paths
    // after all the renames.
    if (fstatat(fd_d, "f", &st, 0) != 0 || st.st_size != 4096) {
        printf("FAIL: fstatat(fd on %s/b/c/d, \"f\"): %s\n", A.c_str(), strerror(errno));
        ok = false;
    }
    if (fstatat(fd_c, "d/f", &st, 0) != 0 || st.st_size != 4096) {
        printf("FAIL: fstatat(fd on %s/b/c, \"d/f\"): %s\n", A.c_str(), strerror(errno));
        ok = false;
    }

    munmap(map, 4096);
    close(fd);
    close(fd_b);
    close(fd_c);
    close(fd_d);
    if (unlink(f.c_str()) != 0) {
        printf("FAIL: unlink(%s): %s\n", f.c_str(), strerror(errno));
        ok = false;
    }
    for (auto& p : {A + "/b/c/d", A + "/b/c", A + "/b", A}) {
        if (rmdir(p.c_str()) != 0) {
            printf("FAIL: rmdir(%s): %s\n", p.c_str(), strerror(errno));
            ok = false;
        }
    }
    printf("%s: %ld operations in %d seconds\n", top.c_str(), ops - ops_before, seconds);
    return ok;
}

int main(int argc, char **argv)
{
    int seconds = argc > 1 ? atoi(argv[1]) : 3;
    const char *dir = "/tmp/tst-rename-concurrent";
    mkdir(dir, 0755);
    bool ok = run(dir, seconds);
    rmdir(dir);

    const char *mnt = "/tmp/tst-rename-concurrent-ramfs";
    mkdir(mnt, 0755);
    if (mount("", mnt, "ramfs", 0, nullptr) != 0) {
        printf("FAIL: mount a ramfs on %s: %s\n", mnt, strerror(errno));
        return 1;
    }
    ok = run(mnt, seconds) && ok;
    umount(mnt);
    rmdir(mnt);

    ok = ok && !unexpected;
    printf("%s: %ld unexpected errors\n", ok ? "PASS" : "FAIL", unexpected.load());
    return ok ? 0 : 1;
}
