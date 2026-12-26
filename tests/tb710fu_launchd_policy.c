// SPDX-License-Identifier: MIT
// The host runner includes the exact launchd path from BootWatchdogPolicy.c.
// No kernel headers, host paths, privileged operations or launchd tools used.
#include <assert.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

typedef void *proc_t;
#ifndef __APPLE__
typedef uintptr_t user_addr_t;
typedef long user_ssize_t;
typedef long off_t;
#endif
#define renameatx_np model_publish
#ifndef RENAME_EXCL
#define RENAME_EXCL 4
#endif
enum { O_RDONLY = 0, O_WRONLY = 1, O_CREAT = 2, O_EXCL = 4, O_NOFOLLOW = 8,
       AT_FDCWD = -2 };
#define S_ISREG(mode) ((mode) & 0100000)
struct open_args { user_addr_t path; int flags, mode; };
struct mkdir_args { user_addr_t path; int mode; };
struct close_args { int fd; };
struct write_args { int fd; user_addr_t cbuf; size_t nbyte; };
struct fchown_args { int fd, uid, gid; };
struct fchmod_args { int fd, mode; };
struct fsync_args { int fd; };
struct fstat64_args { int fd; user_addr_t ub; };
struct stat64 { int st_uid, st_gid, st_mode; off_t st_size; };
struct renameatx_np_args { int fromfd; user_addr_t from; int tofd; user_addr_t to; unsigned flags; };
struct unlink_args { user_addr_t path; };

static char db[2048], tmp[2048];
static int exists, staging, marked, writes, notified, network, raced, fail_write;
static const char *labels;
static volatile int tb710fu_watchdog_policy_status;
static int copyout(const void *p, user_addr_t dest, size_t n) { memcpy((void *)dest, p, n); return 0; }
static int copyin(user_addr_t p, void *dest, size_t n) { memcpy(dest, (void *)p, n); return 0; }
static void ready(void) { ++notified; }
static void (*tb710fu_cdc_notify_root_ready)(void) = ready;
static void PE_parse_boot_arg_str(const char *key, char *dest, size_t n) {
    assert(!strcmp(key, "disable-jobs") && strlen(labels) < n);
    strcpy(dest, labels);
}
static void prepare(proc_t p, user_addr_t a) { (void)p; (void)a; ++network; }
#define clean_stale_network_interfaces prepare
#define repair_wifi_service prepare
#define dedup_wifi_services prepare
#define seed_preferred_order prepare
#define install_bt_power_agent prepare
static int mkdir(proc_t p, struct mkdir_args *a, int32_t *r) {
    (void)p; (void)r; assert(a->mode == 0755); return EEXIST;
}
static int open(proc_t p, struct open_args *a, int32_t *r) {
    (void)p;
    const char *s = (const char *)a->path;
    if (a->flags == O_RDONLY) { assert(!strncmp(s, "/System/", 8)); return ENOENT; }
    if (strstr(s, "/disabled.plist")) {
        assert(a->flags == (O_RDONLY | O_NOFOLLOW));
        *r = 3; return exists ? 0 : ENOENT;
    }
    assert(a->flags == (O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW) && a->mode == 0644);
    ++writes;
    if (strstr(s, "/disabled.migrated")) {
        assert(exists);
        if (marked) return EEXIST;
        marked = 1; *r = 4; return 0;
    }
    assert(strstr(s, "/.tb710fu-disabled.seed"));
    if (staging) return EEXIST;
    staging = 1; tmp[0] = 0; *r = 5; return 0;
}
static int write(proc_t p, struct write_args *a, user_ssize_t *n) {
    (void)p; assert(staging && a->fd == 5 && a->nbyte <= 0x1f0);
    size_t old = strlen(tmp);
    assert(old + a->nbyte < sizeof(tmp));
    memcpy(tmp + old, (const void *)a->cbuf, a->nbyte); tmp[old + a->nbyte] = 0;
    *n = (user_ssize_t)a->nbyte - fail_write; return 0;
}
static int sys_close(proc_t p, struct close_args *a, int32_t *r) {
    (void)p; (void)r; assert(a->fd >= 3 && a->fd <= 5); return 0;
}
static int sys_fstat64(proc_t p, struct fstat64_args *a, int32_t *r) {
    (void)p; (void)r;
    struct stat64 st = {0, 0, 0100644, (long)strlen(tmp)};
    return copyout(&st, a->ub, sizeof(st));
}
#define fchown(p, a, r) ((void)(a), 0)
#define fchmod(p, a, r) ((void)(a), 0)
#define fsync(p, a, r) ((void)(a), 0)
static int renameatx_np(proc_t p, struct renameatx_np_args *a, int32_t *r) {
    (void)p; (void)r;
    assert(staging && a->flags == RENAME_EXCL && a->fromfd == AT_FDCWD && a->tofd == AT_FDCWD);
    assert(strstr((char *)a->from, "/.tb710fu-disabled.seed") && strstr((char *)a->to, "/disabled.plist"));
    if (raced) { exists = 1; strcpy(db, "newer user database"); }
    if (exists) return EEXIST;
    strcpy(db, tmp); exists = 1; staging = 0; return 0;
}
static int unlink(proc_t p, struct unlink_args *a, int32_t *r) {
    (void)p; (void)r;
    assert(staging && strstr((char *)a->path, "/.tb710fu-disabled.seed"));
    staging = 0; return 0;
}

#ifndef __APPLE__
static size_t test_cat(char *d, const char *s, size_t cap) {
    size_t n = strlen(d), m = strlen(s);
    if (n < cap) {
        size_t bytes = m < cap - n ? m : cap - n - 1;
        memcpy(d + n, s, bytes); d[n + bytes] = 0;
    }
    return n + m;
}
#define strlcat test_cat
#endif

#include "launchd-under-test.inc"

static void boot(const char *jobs, int expected) {
    unsigned char scratch[4096] = {0};
    labels = jobs;
    int n = notified, prep = network;
    int rc = native_boot_watchdog_policy_apply(NULL, (uintptr_t)scratch);
    assert(rc == expected && tb710fu_watchdog_policy_status == expected);
    assert(notified == n + 1 && network == prep + 5);
}

int main(void) {
    boot("", 0); boot(",,,", 0);
    assert(!exists && !marked && !writes);
    exists = marked = 1;
    const char *states[] = { "<key>com.openssh.sshd</key><false/>",
        "<key>com.openssh.sshd</key><true/>", "bplist00\001\002\003" };
    for (unsigned i = 0; i < 3; ++i) {
        strcpy(db, states[i]);
        boot("", 0); boot("", 0); boot("com.example.other", 0);
        assert(exists && marked && !writes && !strcmp(db, states[i]));
    }
    exists = marked = 0;
    boot("invalid&name", EINVAL);
    assert(!exists && !writes);
    fail_write = 1;
    boot("com.example.one", EIO);
    assert(!exists && !staging && !marked);
    fail_write = 0; raced = 1;
    boot("com.example.one", 0);
    assert(!strcmp(db, "newer user database") && !staging && !marked);
    exists = raced = 0;
    boot("com.example.one,com.example.two", 0);
    assert(exists && !staging && marked);
    assert(strstr(db, "<key>com.example.one</key><true/>") &&
           strstr(db, "<key>com.example.two</key><true/>") &&
           strstr(db, "</dict></plist>") && !strstr(db, "com.apple."));
    int count = writes;
    boot("com.example.three", 0);
    assert(writes == count && !strstr(db, "three"));
    printf("PASS launchd policy: %d simulated boots, preferences, I/O failure and race\n", notified);
    return 0;
}
