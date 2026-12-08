/*
 * Copyright (C) 2013 Cloudius Systems, Ltd.
 *
 * This work is open source software, licensed under the terms of the
 * BSD license as described in the LICENSE file in the top-level directory.
 */

// OSV does not support different users.
// In this file we implement various user-handling functions in traditional
// libc, in the most sensible way we can given that limitation. In particular:
// 1. getuid() and geteuid() return the one user id applications run as: 0
//    (root), unless the loader's --uid option chose another.
//    getgid() and friends always return 0.
// 2. Every user name resolves to that user id.
// 3. As root, setuid() (and similar) to any other user id fails on assertion.
//    As another user, it fails with EPERM, as for an unprivileged Linux
//    process.

#include <sys/types.h>
#include <pwd.h>
#include <unistd.h>
#include <errno.h>
#include <grp.h>

#include <osv/debug.hh>
#include "libc.hh"
#include <cassert>

static uid_t app_uid = 0;

uid_t getuid()
{
    return app_uid;
}

uid_t geteuid()
{
    return app_uid;
}

gid_t getgid()
{
    return 0;
}

gid_t getegid(void)
{
    return 0;
}

static char username[] = "osv";
static char password[] = "";
static char gecos[] = "OSV User";
static char homedir[] = "/";
static char shell[] = "?";
static char *group_members[] = { username };

static struct passwd single_user = {
        username, password, 0, 0, gecos, homedir, shell
};

// Called by the loader, before it starts the applications, for --uid.
void osv_set_app_uid(uid_t uid)
{
    app_uid = uid;
    single_user.pw_uid = uid;
}

// Whether a set*uid() call may change an id to @uid.  Root may keep id 0
// only; another user, its own id only.  A no-op change always succeeds.
static int check_set_uid(uid_t uid)
{
    if (uid == app_uid) {
        return 0;
    }
    assert(app_uid != 0);
    return libc_error(EPERM);
}

struct passwd *getpwnam(const char *name)
{
   return &single_user;
}

static int getpw_r(const char *name, uid_t uid, struct passwd *pwd,
                   char *buf, size_t buflen, struct passwd **result)
{
    auto alloc = [&](int n) { auto tmp = buf; buf += n; return tmp; };
    auto save = [&](const char* s) { return strcpy(alloc(strlen(s) + 1), s); };

    pwd->pw_name = save(username);
    pwd->pw_passwd = save(password);
    pwd->pw_uid = app_uid;
    pwd->pw_gid = 0;
    pwd->pw_gecos = save(gecos);
    pwd->pw_dir = save(homedir);
    pwd->pw_shell = save(shell);
    *result = pwd;
    return 0;
}

int getpwnam_r(const char *name, struct passwd *pwd,
               char *buf, size_t buflen, struct passwd **result)
{
    return getpw_r(name, 0, pwd, buf, buflen, result);
}

int getpwuid_r(uid_t uid, struct passwd *pwd,
               char *buf, size_t buflen, struct passwd **result)
{
    return getpw_r(0, uid, pwd, buf, buflen, result);
}

struct passwd* getpwuid(uid_t uid)
{
    static struct passwd ret;
    static char buf[300];
    struct passwd *p;
    int e;

    e = getpwuid_r(uid, &ret, buf, sizeof(buf), &p);
    if (e == 0) {
        return &ret;
    } else {
        return libc_error_ptr<passwd>(e);
    }
}

int setuid(uid_t uid)
{
    return check_set_uid(uid);
}

int seteuid(uid_t uid)
{
    return check_set_uid(uid);
}

int setgid(gid_t gid)
{
    assert(gid == 0);
    return 0;
}

int setegid(gid_t gid)
{
    assert(gid == 0);
    return 0;
}

// the setfsuid() and setfsguid() are considered deprecated in Linux, and we
// don't even have it in a header file in OSv
extern "C"
int setfsuid(uid_t id)
{
    assert(app_uid != 0 || id == 0);
    return app_uid;
}
extern "C"
int setfsgid(uid_t id)
{
    assert(id == 0);
    return 0;
}


int setresuid(uid_t ruid, uid_t euid, uid_t suid)
{
    if ( (ruid == (uid_t)-1 || ruid == app_uid) &&
         (euid == (uid_t)-1 || euid == app_uid) &&
         (suid == (uid_t)-1 || suid == app_uid)) {
        return 0;
    } else {
        errno = EPERM;
        return -1;
    }
}

int setreuid(uid_t ruid, uid_t euid)
{
    if ( (ruid == (uid_t)-1 || ruid == app_uid) &&
         (euid == (uid_t)-1 || euid == app_uid)) {
        return 0;
    } else {
        errno = EPERM;
        return -1;
    }
}

int setresgid(gid_t rgid, gid_t egid, gid_t sgid)
{
    if ( (rgid == (gid_t)-1 || rgid == 0) &&
         (egid == (gid_t)-1 || egid == 0) &&
         (sgid == (gid_t)-1 || sgid == 0)) {
        return 0;
    } else {
        errno = EPERM;
        return -1;
    }
}

int setregid(gid_t rgid, gid_t egid)
{
    if ( (rgid == (uid_t)-1 || rgid == 0) &&
         (egid == (uid_t)-1 || egid == 0)) {
        return 0;
    } else {
        errno = EPERM;
        return -1;
    }
}

static struct group single_group = {
    username, password, getgid(), group_members
};

struct group *getgrnam(const char *name)
{
    if (!strcmp(name, single_group.gr_name)) {
        return NULL;
    }
    return &single_group;
}

int
getgrnam_r (const char *name, struct group *grp, char *buffer, size_t buflen,
            struct group **result)
{
    if (!strcmp(name, single_group.gr_name)) {
        *result = NULL;
        return 0;
    }

    *grp = single_group;
    *result = grp;

    return 0;
}

int
getgrgid_r (gid_t gid, struct group *grp, char *buffer, size_t buflen,
            struct group **result)
{
    if (gid != getgid()) {
        *result = NULL;
        return 0;
    }

    *grp = single_group;
    *result = grp;

    return 0;
}

struct group *getgrgid(gid_t gid)
{
    if (gid != getgid()) {
        return NULL;
    }
    return &single_group;
}

int getgroups(int size, gid_t list[])
{
    return 0;
}

int setgroups(size_t size, const gid_t *list)
{
    return 0;
}

static int retpstatic = 1;
static int retgstatic = 1;

struct passwd *getpwent(void)
{
    if (retpstatic) {
        retpstatic = 0;
        return &single_user;
    }
    return nullptr;
}

void setpwent(void)
{
    retpstatic = 1;
}
weak_alias(setpwent, endpwent);

struct group *getgrent(void)
{
    if (retgstatic) {
        retgstatic = 0;
        return &single_group;
    }
    return nullptr;
}

void setgrent(void)
{
    retgstatic = 1;
}
weak_alias(setgrent, endgrent);

char *getlogin(void)
{
    return username;
}

int getlogin_r(char *buf, size_t bufsize)
{
    if (bufsize <= strlen(username)) {
        return ERANGE;
    }
    snprintf(buf, bufsize, "%s", username);
    return 0;
}

char *cuserid(char *string)
{
    if (string) {
        snprintf(string, L_cuserid, "%s", username);
        return string;
    }
    return username;
}
