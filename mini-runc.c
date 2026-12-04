#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <grp.h>
#include <limits.h>
#include <linux/capability.h>
#include <linux/limits.h>
#include <sched.h>
#include <signal.h>
#include <stdbool.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/random.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#define MINI_RUNC_STACK_SIZE (1024 * 1024)
#define PIVOT_DIR ".mini-runc-oldroot"

struct bind_mount {
    char *src;
    char *dst;
};

struct cgroup_ctx {
    char *v2_base;
    char *v1_mem_base;
    char *v1_cpu_base;
    bool v2_ok;
    bool v1_mem_ok;
    bool v1_cpu_ok;
    bool v2_has_cpu;
    bool v2_has_mem;
};

struct config {
    unsigned long cpu_cores;
    uint64_t mem_bytes;
    struct bind_mount *binds;
    int nbinds;
    char *rootfs;
    char **cmd;
    char *hostname;
    char *hostname_file;
    char *cgroup_name;
    struct cgroup_ctx cg;
};

static void vlog(const char *tag, const char *fmt, va_list ap)
{
    fprintf(stderr, "mini-runc: %s: ", tag);
    vfprintf(stderr, fmt, ap);
    fprintf(stderr, "\n");
}

static void warnf(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vlog("warning", fmt, ap);
    va_end(ap);
}

static void dief(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vlog("error", fmt, ap);
    va_end(ap);
    exit(1);
}

static void child_dief(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vlog("child error", fmt, ap);
    va_end(ap);
    _exit(127);
}

static void *xmalloc(size_t n)
{
    void *p = malloc(n);
    if (!p)
        dief("out of memory");
    return p;
}

static char *xstrdup(const char *s)
{
    char *p = strdup(s);
    if (!p)
        dief("out of memory");
    return p;
}

static char *path_join(const char *a, const char *b)
{
    if (!a || !b)
        return NULL;
    size_t la = strlen(a), lb = strlen(b);
    int need_slash = la > 0 && a[la - 1] != '/' && b[0] != '/';
    char *p = xmalloc(la + (size_t)need_slash + lb + 1);
    memcpy(p, a, la);
    if (need_slash)
        p[la++] = '/';
    memcpy(p + la, b, lb + 1);
    return p;
}

static int write_all(int fd, const char *buf, size_t len)
{
    size_t off = 0;
    while (off < len) {
        ssize_t n = write(fd, buf + off, len - off);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            return -1;
        }
        off += (size_t)n;
    }
    return 0;
}

static int write_file(const char *path, const char *data)
{
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd < 0)
        return -1;
    int ret = write_all(fd, data, strlen(data));
    int saved = errno;
    close(fd);
    errno = saved;
    return ret;
}

static char *read_file(const char *path, size_t max)
{
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return NULL;
    char *buf = xmalloc(max + 1);
    size_t off = 0;
    while (off < max) {
        ssize_t n = read(fd, buf + off, max - off);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            break;
        }
        if (n == 0)
            break;
        off += (size_t)n;
    }
    close(fd);
    buf[off] = '\0';
    return buf;
}

static void mkdir_p(const char *path, mode_t mode)
{
    char *tmp = xstrdup(path);
    size_t len = strlen(tmp);
    for (size_t i = 1; i < len; i++) {
        if (tmp[i] != '/')
            continue;
        tmp[i] = '\0';
        if (mkdir(tmp, mode) < 0 && errno != EEXIST)
            child_dief("mkdir %s: %s", tmp, strerror(errno));
        tmp[i] = '/';
    }
    if (mkdir(tmp, mode) < 0 && errno != EEXIST)
        child_dief("mkdir %s: %s", tmp, strerror(errno));
    free(tmp);
}

static bool dir_exists(const char *path)
{
    struct stat st;
    return stat(path, &st) == 0 && S_ISDIR(st.st_mode);
}

static bool path_writable(const char *path)
{
    return access(path, W_OK | X_OK) == 0;
}

static bool contains_token(const char *list, const char *token)
{
    size_t n = strlen(token);
    for (const char *p = list; *p;) {
        while (*p == ' ' || *p == '\t' || *p == ',')
            p++;
        if (strncmp(p, token, n) == 0 && (p[n] == '\0' || p[n] == ' ' || p[n] == ',' || p[n] == '\t'))
            return true;
        while (*p && *p != ',' && *p != ' ' && *p != '\t')
            p++;
    }
    return false;
}

static uint64_t parse_size(const char *s)
{
    if (!s || !*s)
        dief("invalid memory size");
    errno = 0;
    char *end = NULL;
    unsigned long long val = strtoull(s, &end, 10);
    if (errno == ERANGE || end == s)
        dief("invalid memory size: %s", s);
    uint64_t mult = 1;
    if (*end) {
        char c = *end;
        if (c == 'k' || c == 'K')
            mult = 1024ULL;
        else if (c == 'm' || c == 'M')
            mult = 1024ULL * 1024ULL;
        else if (c == 'g' || c == 'G')
            mult = 1024ULL * 1024ULL * 1024ULL;
        else
            dief("invalid memory size suffix: %s", s);
        end++;
        if (*end)
            dief("invalid memory size: %s", s);
    }
    if (val > UINT64_MAX / mult)
        dief("memory size too large: %s", s);
    return (uint64_t)val * mult;
}

static void generate_hostname(char *buf, size_t size)
{
    unsigned char rnd[8];
    ssize_t n = getrandom(rnd, sizeof(rnd), 0);
    if (n < 0) {
        int fd = open("/dev/urandom", O_RDONLY | O_CLOEXEC);
        if (fd < 0)
            dief("open /dev/urandom: %s", strerror(errno));
        size_t got = 0;
        while (got < sizeof(rnd)) {
            ssize_t r = read(fd, rnd + got, sizeof(rnd) - got);
            if (r < 0 && errno == EINTR)
                continue;
            if (r <= 0)
                dief("read /dev/urandom failed");
            got += (size_t)r;
        }
        close(fd);
    }
    snprintf(buf, size, "mini-%02x%02x%02x%02x%02x%02x%02x%02x",
             rnd[0], rnd[1], rnd[2], rnd[3], rnd[4], rnd[5], rnd[6], rnd[7]);
}

static bool have_cap_sys_admin(void)
{
    struct __user_cap_header_struct hdr;
    struct __user_cap_data_struct data[2];
    memset(&hdr, 0, sizeof(hdr));
    memset(data, 0, sizeof(data));
    hdr.version = _LINUX_CAPABILITY_VERSION_3;
    hdr.pid = 0;
    if (syscall(SYS_capget, &hdr, data) < 0)
        return false;
    return (data[0].effective & (1U << CAP_SYS_ADMIN)) != 0;
}

static void cgroup_init(struct config *cfg)
{
    memset(&cfg->cg, 0, sizeof(cfg->cg));
    if (cfg->cpu_cores == 0 && cfg->mem_bytes == 0)
        return;

    char *self_cgroup = read_file("/proc/self/cgroup", 65536);
    if (!self_cgroup) {
        warnf("cannot read /proc/self/cgroup: %s", strerror(errno));
        return;
    }

    char *v2_path = NULL, *v1_mem_path = NULL, *v1_cpu_path = NULL;
    char *save = NULL;
    for (char *line = strtok_r(self_cgroup, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
        char *c1 = strchr(line, ':');
        if (!c1)
            continue;
        char *c2 = strchr(c1 + 1, ':');
        if (!c2)
            continue;
        *c2 = '\0';
        char *path = c2 + 1;
        while (*path == '/')
            path++;
        if (c1 == line + 1 && c1[1] == '\0') {
            v2_path = xstrdup(path);
        } else if (contains_token(c1 + 1, "memory")) {
            v1_mem_path = xstrdup(path);
        } else if (contains_token(c1 + 1, "cpu")) {
            v1_cpu_path = xstrdup(path);
        }
    }

    const char *v2_mnt = NULL;
    if (access("/sys/fs/cgroup/cgroup.controllers", F_OK) == 0)
        v2_mnt = "/sys/fs/cgroup";
    else if (access("/sys/fs/cgroup/unified/cgroup.controllers", F_OK) == 0)
        v2_mnt = "/sys/fs/cgroup/unified";

    if (v2_mnt && v2_path) {
        char *base = path_join(v2_mnt, v2_path);
        if (getenv("MINI_RUNC_CGROUP")) {
            free(base);
            base = xstrdup(getenv("MINI_RUNC_CGROUP"));
        }
        char *controllers = path_join(base, "cgroup.controllers");
        char *list = read_file(controllers, 4096);
        if (list) {
            cfg->cg.v2_has_cpu = contains_token(list, "cpu");
            cfg->cg.v2_has_mem = contains_token(list, "memory");
            free(list);
        }
        free(controllers);
        if (path_writable(base)) {
            cfg->cg.v2_base = base;
            cfg->cg.v2_ok = true;
        } else {
            free(base);
        }
    }

    if (v1_mem_path) {
        char *base = path_join("/sys/fs/cgroup/memory", v1_mem_path);
        const char *env = getenv("MINI_RUNC_CGROUP_MEM");
        if (env) {
            free(base);
            base = xstrdup(env);
        }
        if (path_writable(base)) {
            cfg->cg.v1_mem_base = base;
            cfg->cg.v1_mem_ok = true;
        } else {
            free(base);
        }
    }
    if (v1_cpu_path) {
        char *base = path_join("/sys/fs/cgroup/cpu", v1_cpu_path);
        const char *env = getenv("MINI_RUNC_CGROUP_CPU");
        if (env) {
            free(base);
            base = xstrdup(env);
        }
        if (path_writable(base)) {
            cfg->cg.v1_cpu_base = base;
            cfg->cg.v1_cpu_ok = true;
        } else {
            free(base);
        }
    }
    free(v2_path);
    free(v1_mem_path);
    free(v1_cpu_path);
    free(self_cgroup);
}

static void cgroup_apply(const struct config *cfg, pid_t pid)
{
    char pidbuf[32];
    snprintf(pidbuf, sizeof(pidbuf), "%ld\n", (long)pid);

    if (cfg->cg.v2_ok && ((cfg->cpu_cores && cfg->cg.v2_has_cpu) || (cfg->mem_bytes && cfg->cg.v2_has_mem))) {
        char *path = path_join(cfg->cg.v2_base, cfg->cgroup_name);
        if (mkdir(path, 0755) == 0 || errno == EEXIST) {
            char *file = NULL;
            if (cfg->cpu_cores && cfg->cg.v2_has_cpu) {
                char quota[64];
                snprintf(quota, sizeof(quota), "%lu 100000\n", cfg->cpu_cores);
                file = path_join(path, "cpu.max");
                if (write_file(file, quota) < 0)
                    warnf("write %s: %s", file, strerror(errno));
                free(file);
            }
            if (cfg->mem_bytes && cfg->cg.v2_has_mem) {
                char limit[64];
                snprintf(limit, sizeof(limit), "%llu\n", (unsigned long long)cfg->mem_bytes);
                file = path_join(path, "memory.max");
                if (write_file(file, limit) < 0)
                    warnf("write %s: %s", file, strerror(errno));
                free(file);
            }
            file = path_join(path, "cgroup.procs");
            if (write_file(file, pidbuf) < 0)
                warnf("write %s: %s", file, strerror(errno));
            free(file);
            free(path);
            return;
        }
        warnf("mkdir cgroup v2: %s", strerror(errno));
        free(path);
    }

    bool attached = false;
    if (cfg->cg.v1_cpu_ok && cfg->cpu_cores) {
        char *path = path_join(cfg->cg.v1_cpu_base, cfg->cgroup_name);
        if (mkdir(path, 0755) == 0 || errno == EEXIST) {
            char *file = path_join(path, "cpu.cfs_period_us");
            if (write_file(file, "100000\n") < 0)
                warnf("write %s: %s", file, strerror(errno));
            free(file);
            char quota[64];
            snprintf(quota, sizeof(quota), "%lu\n", cfg->cpu_cores * 100000UL);
            file = path_join(path, "cpu.cfs_quota_us");
            if (write_file(file, quota) < 0)
                warnf("write %s: %s", file, strerror(errno));
            free(file);
            file = path_join(path, "cgroup.procs");
            if (write_file(file, pidbuf) < 0)
                warnf("write %s: %s", file, strerror(errno));
            else
                attached = true;
            free(file);
        }
        free(path);
    }
    if (cfg->cg.v1_mem_ok && cfg->mem_bytes) {
        char *path = path_join(cfg->cg.v1_mem_base, cfg->cgroup_name);
        if (mkdir(path, 0755) == 0 || errno == EEXIST) {
            char limit[64];
            snprintf(limit, sizeof(limit), "%llu\n", (unsigned long long)cfg->mem_bytes);
            char *file = path_join(path, "memory.limit_in_bytes");
            if (write_file(file, limit) < 0)
                warnf("write %s: %s", file, strerror(errno));
            free(file);
            file = path_join(path, "cgroup.procs");
            if (write_file(file, pidbuf) < 0)
                warnf("write %s: %s", file, strerror(errno));
            else
                attached = true;
            free(file);
        }
        free(path);
    }
    if (!attached && (cfg->cpu_cores || cfg->mem_bytes))
        warnf("no writable cgroup found, resource limits not enforced (set MINI_RUNC_CGROUP[_CPU/_MEM] to a delegated cgroup)");
}

static void cgroup_cleanup(const struct config *cfg)
{
    if (cfg->cg.v2_ok && (cfg->cpu_cores || cfg->mem_bytes)) {
        char *path = path_join(cfg->cg.v2_base, cfg->cgroup_name);
        if (rmdir(path) < 0 && errno != ENOENT && errno != EBUSY && errno != ENOTEMPTY)
            warnf("rmdir %s: %s", path, strerror(errno));
        free(path);
    }
    if (cfg->cg.v1_cpu_ok && cfg->cpu_cores) {
        char *path = path_join(cfg->cg.v1_cpu_base, cfg->cgroup_name);
        rmdir(path);
        free(path);
    }
    if (cfg->cg.v1_mem_ok && cfg->mem_bytes) {
        char *path = path_join(cfg->cg.v1_mem_base, cfg->cgroup_name);
        rmdir(path);
        free(path);
    }
}

static void write_id_map(const char *map, unsigned int id)
{
    char line[64];
    snprintf(line, sizeof(line), "0 %u 1\n", id);
    if (write_file(map, line) < 0)
        child_dief("write %s: %s", map, strerror(errno));
}

static void enter_user_namespace(unsigned int parent_id)
{
    if (unshare(CLONE_NEWUSER) < 0)
        child_dief("unshare(CLONE_NEWUSER): %s", strerror(errno));
    if (write_file("/proc/self/setgroups", "deny\n") < 0)
        child_dief("write setgroups: %s", strerror(errno));
    write_id_map("/proc/self/uid_map", parent_id);
    write_id_map("/proc/self/gid_map", parent_id);
    if (setgid(0) < 0 || setuid(0) < 0)
        child_dief("setgid/setuid(0): %s", strerror(errno));
}

static void bind_dev(const char *dir, const char *name)
{
    char *src = path_join("/dev", name);
    char *dst = path_join(dir, name);
    int fd = open(dst, O_WRONLY | O_CREAT | O_CLOEXEC, 0666);
    if (fd < 0)
        child_dief("create %s: %s", dst, strerror(errno));
    close(fd);
    if (mount(src, dst, NULL, MS_BIND, NULL) < 0)
        child_dief("bind %s: %s", src, strerror(errno));
    free(dst);
    free(src);
}

static void symlink_in_dev(const char *dir, const char *target, const char *linkname)
{
    char *path = path_join(dir, linkname);
    if (symlink(target, path) < 0 && errno != EEXIST)
        child_dief("symlink %s: %s", path, strerror(errno));
    free(path);
}

static void prepare_dev(const char *rootfs)
{
    char *dev = path_join(rootfs, "dev");
    mkdir_p(dev, 0755);
    if (mount("tmpfs", dev, "tmpfs", MS_NOSUID | MS_NODEV, "mode=755,size=4m") < 0)
        child_dief("mount tmpfs on /dev: %s", strerror(errno));
    bind_dev(dev, "null");
    bind_dev(dev, "zero");
    bind_dev(dev, "full");
    bind_dev(dev, "random");
    bind_dev(dev, "urandom");
    bind_dev(dev, "tty");
    char *pts = path_join(dev, "pts");
    mkdir_p(pts, 0620);
    if (mount("devpts", pts, "devpts", MS_NOSUID | MS_NOEXEC,
              "newinstance,ptmxmode=0666,mode=0620") < 0)
        child_dief("mount devpts: %s", strerror(errno));
    symlink_in_dev(dev, "/dev/pts/ptmx", "ptmx");
    symlink_in_dev(dev, "/proc/self/fd", "fd");
    symlink_in_dev(dev, "/proc/self/fd/0", "stdin");
    symlink_in_dev(dev, "/proc/self/fd/1", "stdout");
    symlink_in_dev(dev, "/proc/self/fd/2", "stderr");
    char *shm = path_join(dev, "shm");
    mkdir_p(shm, 1777);
    free(shm);
    free(pts);
    free(dev);
}

static void prepare_mounts(struct config *cfg)
{
    const char *rootfs = cfg->rootfs;
    if (mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL) < 0)
        child_dief("make mounts private: %s", strerror(errno));
    if (mount(rootfs, rootfs, NULL, MS_BIND, NULL) < 0)
        child_dief("bind rootfs onto itself: %s", strerror(errno));

    prepare_dev(rootfs);

    char *proc = path_join(rootfs, "proc");
    mkdir_p(proc, 0755);
    if (mount("proc", proc, "proc", MS_NOSUID | MS_NODEV | MS_NOEXEC, NULL) < 0)
        child_dief("mount proc: %s", strerror(errno));
    free(proc);

    char *sys = path_join(rootfs, "sys");
    mkdir_p(sys, 0555);
    if (mount("sysfs", sys, "sysfs", MS_RDONLY | MS_NOSUID | MS_NODEV | MS_NOEXEC, NULL) < 0)
        warnf("mount sysfs skipped: %s", strerror(errno));
    free(sys);

    if (cfg->hostname_file) {
        char *target = path_join(rootfs, "etc/hostname");
        char *parent = strdup(target);
        char *slash = strrchr(parent, '/');
        if (slash && slash != parent) {
            *slash = '\0';
            mkdir_p(parent, 0755);
        }
        free(parent);
        int fd = open(target, O_WRONLY | O_CREAT | O_CLOEXEC, 0644);
        if (fd >= 0)
            close(fd);
        if (mount(cfg->hostname_file, target, NULL, MS_BIND, NULL) < 0)
            warnf("bind /etc/hostname: %s", strerror(errno));
        free(target);
    }

    for (int i = 0; i < cfg->nbinds; i++) {
        char *src = realpath(cfg->binds[i].src, NULL);
        if (!src)
            child_dief("resolve %s: %s", cfg->binds[i].src, strerror(errno));
        const char *rel = cfg->binds[i].dst;
        while (*rel == '/')
            rel++;
        if (*rel == '\0')
            child_dief("invalid bind target: %s", cfg->binds[i].dst);
        char *target = path_join(rootfs, rel);
        struct stat st;
        if (stat(src, &st) < 0)
            child_dief("stat %s: %s", src, strerror(errno));
        char *parent = strdup(target);
        char *slash = strrchr(parent, '/');
        if (slash && slash != parent) {
            *slash = '\0';
            mkdir_p(parent, 0755);
        }
        free(parent);
        if (S_ISDIR(st.st_mode))
            mkdir_p(target, 0755);
        else {
            int fd = open(target, O_WRONLY | O_CREAT | O_CLOEXEC, 0644);
            if (fd >= 0)
                close(fd);
            else if (errno != EEXIST && errno != EISDIR)
                child_dief("create %s: %s", target, strerror(errno));
        }
        if (mount(src, target, NULL, MS_BIND | MS_REC, NULL) < 0)
            child_dief("bind %s -> %s: %s", src, target, strerror(errno));
        free(target);
        free(src);
    }
}

static int container_main(void *arg)
{
    struct config *cfg = arg;
    prepare_mounts(cfg);

    char *oldroot = path_join(cfg->rootfs, PIVOT_DIR);
    mkdir_p(oldroot, 0700);
    if (syscall(SYS_pivot_root, cfg->rootfs, oldroot) < 0)
        child_dief("pivot_root: %s", strerror(errno));
    if (chdir("/") < 0)
        child_dief("chdir(/): %s", strerror(errno));

    char *old_in_root = path_join("/", PIVOT_DIR);
    if (umount2(old_in_root, MNT_DETACH) < 0)
        warnf("umount old root: %s", strerror(errno));
    rmdir(old_in_root);
    free(old_in_root);
    free(oldroot);

    if (sethostname(cfg->hostname, strlen(cfg->hostname)) < 0)
        child_dief("sethostname: %s", strerror(errno));
    setenv("HOSTNAME", cfg->hostname, 1);
    enter_user_namespace(geteuid());

    execvp(cfg->cmd[0], cfg->cmd);
    child_dief("exec %s: %s", cfg->cmd[0], strerror(errno));
    return 127;
}

static int clone_child(void *arg)
{
    struct config *cfg = arg;
    void *stack = mmap(NULL, MINI_RUNC_STACK_SIZE, PROT_READ | PROT_WRITE,
                       MAP_PRIVATE | MAP_ANONYMOUS | MAP_STACK, -1, 0);
    if (stack == MAP_FAILED)
        child_dief("mmap stack: %s", strerror(errno));

    pid_t pid = clone(container_main, (char *)stack + MINI_RUNC_STACK_SIZE,
                      CLONE_NEWNS | CLONE_NEWUTS | CLONE_NEWNET | CLONE_NEWPID | SIGCHLD, cfg);
    if (pid < 0)
        child_dief("clone namespaces: %s", strerror(errno));

    cgroup_apply(cfg, pid);
    int status = 0;
    while (waitpid(pid, &status, 0) < 0) {
        if (errno != EINTR)
            child_dief("waitpid: %s", strerror(errno));
    }
    if (WIFEXITED(status))
        _exit(WEXITSTATUS(status));
    if (WIFSIGNALED(status))
        _exit(128 + WTERMSIG(status));
    _exit(127);
}

static char *hostname_tmp_path;

static void cleanup_hostname_file(void)
{
    if (hostname_tmp_path)
        unlink(hostname_tmp_path);
}

static void usage(void)
{
    fprintf(stderr,
            "usage: mini-runc [-c cores] [-m size] [-v host:container] ... rootfs command [args...]\n"
            "  -c N      limit CPU to N cores worth of CPU time\n"
            "  -m SIZE   memory limit (suffix k/K, m/M, g/G)\n"
            "  -v SRC:DST bind mount host SRC at DST in the container\n");
}

int main(int argc, char **argv)
{
    struct config cfg;
    memset(&cfg, 0, sizeof(cfg));
    int opt;
    while ((opt = getopt(argc, argv, "+c:m:v:h")) != -1) {
        switch (opt) {
        case 'c': {
            errno = 0;
            char *end = NULL;
            unsigned long n = strtoul(optarg, &end, 10);
            if (errno || end == optarg || *end || n == 0)
                dief("invalid -c value: %s", optarg);
            cfg.cpu_cores = n;
            break;
        }
        case 'm':
            cfg.mem_bytes = parse_size(optarg);
            break;
        case 'v': {
            char *sep = strchr(optarg, ':');
            if (!sep || sep == optarg || sep[1] == '\0')
                dief("invalid -v value: %s", optarg);
            cfg.binds = realloc(cfg.binds, (size_t)(cfg.nbinds + 1) * sizeof(*cfg.binds));
            if (!cfg.binds)
                dief("out of memory");
            *sep = '\0';
            cfg.binds[cfg.nbinds].src = xstrdup(optarg);
            cfg.binds[cfg.nbinds].dst = xstrdup(sep + 1);
            cfg.nbinds++;
            break;
        }
        case 'h':
            usage();
            return 0;
        default:
            usage();
            return 1;
        }
    }

    if (optind + 2 > argc) {
        usage();
        return 1;
    }
    cfg.rootfs = realpath(argv[optind], NULL);
    if (!cfg.rootfs || !dir_exists(cfg.rootfs))
        dief("invalid rootfs: %s", argv[optind]);
    cfg.cmd = &argv[optind + 1];

    char hostname[64];
    generate_hostname(hostname, sizeof(hostname));
    cfg.hostname = xstrdup(hostname);

    char tmpl[] = "/tmp/mini-runc-hostname.XXXXXX";
    int fd = mkstemp(tmpl);
    if (fd < 0)
        dief("mkstemp: %s", strerror(errno));
    char hostline[80];
    snprintf(hostline, sizeof(hostline), "%s\n", cfg.hostname);
    if (write_all(fd, hostline, strlen(hostline)) < 0)
        dief("write hostname file: %s", strerror(errno));
    fchmod(fd, 0644);
    close(fd);
    cfg.hostname_file = xstrdup(tmpl);
    hostname_tmp_path = cfg.hostname_file;
    atexit(cleanup_hostname_file);

    bool need_bootstrap = !(geteuid() == 0 && have_cap_sys_admin());
    if (need_bootstrap) {
        uid_t host_uid = getuid();
        gid_t host_gid = getgid();
        struct stat rootfs_st;
        if (host_uid == 0 && stat(cfg.rootfs, &rootfs_st) == 0) {
            host_uid = rootfs_st.st_uid;
            host_gid = rootfs_st.st_gid;
        }
        if (unshare(CLONE_NEWUSER) < 0)
            dief("unshare(CLONE_NEWUSER): %s", strerror(errno));
        write_id_map("/proc/self/uid_map", (unsigned int)host_uid);
        if (write_file("/proc/self/setgroups", "deny\n") < 0)
            dief("write setgroups: %s", strerror(errno));
        write_id_map("/proc/self/gid_map", (unsigned int)host_gid);
        if (setgid(0) < 0 || setuid(0) < 0)
            dief("setgid/setuid(0): %s", strerror(errno));
    }

    cgroup_init(&cfg);
    char cgroup_name[64];
    snprintf(cgroup_name, sizeof(cgroup_name), "mini-runc-%ld", (long)getpid());
    cfg.cgroup_name = xstrdup(cgroup_name);

    pid_t child = fork();
    if (child < 0)
        dief("fork: %s", strerror(errno));
    if (child == 0)
        clone_child(&cfg);

    int status = 0;
    while (waitpid(child, &status, 0) < 0) {
        if (errno != EINTR)
            dief("waitpid: %s", strerror(errno));
    }
    cgroup_cleanup(&cfg);
    unlink(cfg.hostname_file);
    if (WIFEXITED(status))
        return WEXITSTATUS(status);
    if (WIFSIGNALED(status))
        return 128 + WTERMSIG(status);
    return 1;
}
