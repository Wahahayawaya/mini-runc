# mini-runc

一个用 C 实现的简易 rootless 容器运行时。核心目标不是“容器里看起来像 root”，而是**容器内 UID 0 映射到宿主机普通用户**，从而在无宿主机 root 权限的前提下完成 namespace、挂载和切根。

## 构建与运行

```bash
make
./mini-runc -c 2 -m 256M -v /host/file:/container/file rootfs command [args...]
```

参数：

| 参数 | 说明 |
|---|---|
| `-c N` | CPU 限额，按 N 个核心的 CPU 时间限制 |
| `-m SIZE` | 内存限额，支持 `k/K`、`m/M`、`g/G` |
| `-v SRC:DST` | 将宿主机文件/目录 bind mount 到容器内 `DST` |
| `rootfs` | 容器根文件系统目录 |
| `command` | 容器内执行的命令 |

## Rootless 关键点

- **rootless 的本质是 UID 映射**：容器内 `id` 显示 `uid=0(root)` 是正常现象，关键是它映射到宿主机普通 UID，而不是宿主机 root。见 `enter_user_namespace()`：`mini-runc.c:484`。
- **不要用 `sudo` 运行 rootless 模式**：`main` 仅在“不是 root 或没有 `CAP_SYS_ADMIN`”时做外层 user namespace bootstrap，`need_bootstrap = !(geteuid()==0 && have_cap_sys_admin())`，见 `mini-runc.c:762`。用 `sudo` 时该条件为假，后续内层映射写成 `0 0 1`，实际变成 host root 映射，不是 rootless。
- **user namespace 先行提供能力**：普通用户先 `unshare(CLONE_NEWUSER)` 并写映射后，在新 userns 内获得完成 mount/namespace 操作所需的能力，见 `mini-runc.c:771`。
- **cgroup 是特例**：userns 内的能力不能绕过 cgroupfs 文件权限。没有委托/可写 cgroup 时，只会告警不生效，见 `mini-runc.c:452`。可通过环境变量指定委托 cgroup：`MINI_RUNC_CGROUP`（v2）、`MINI_RUNC_CGROUP_CPU`/`MINI_RUNC_CGROUP_MEM`（v1），见 `mini-runc.c:321`、`mini-runc.c:343`、`mini-runc.c:357`。

## 完整容器化流程

下面按代码实际执行顺序总结。

### 1. 参数解析与运行前准备

`main()` 解析 `-c/-m/-v`，校验 `rootfs`，生成随机 hostname，并创建 `/tmp/mini-runc-hostname.XXXXXX` 临时文件写入 hostname，供后续 bind mount 到容器 `/etc/hostname`。见 `mini-runc.c:694`。

```text
解析参数 -> realpath(rootfs) -> 生成 hostname -> 写 hostname 临时文件
```

### 2. 外层 User Namespace Bootstrap（rootless）

当需要 bootstrap 时，父进程先进入新的 user namespace，并建立“容器内 root = 宿主机当前用户”的映射：

```text
unshare(CLONE_NEWUSER)
write /proc/self/uid_map    -> "0 <host_uid> 1"
write /proc/self/setgroups  -> "deny"
write /proc/self/gid_map    -> "0 <host_gid> 1"
setgid(0); setuid(0)
```

对应代码：`mini-runc.c:764`。这一步完成后，当前进程 euid 变为 0，但这个 0 只在该 user namespace 内有效。

### 3. Cgroup 探测

`cgroup_init()` 读取 `/proc/self/cgroup`，识别 cgroup v2/v1 路径，检查控制器和目录可写性，并记录可用的 cpu/memory 控制能力。见 `mini-runc.c:279`。

```text
/proc/self/cgroup -> 定位 v2/v1 路径 -> 检查 controllers/writable -> 记录 cg ctx
```

### 4. Fork + Clone 创建容器命名空间

父进程 `fork()` 一个子进程，子进程调用 `clone_child()`。`clone_child()` 再 `clone()` 出容器主进程 `container_main()`，并为其创建命名空间：

```c
clone(container_main, stack_top,
      CLONE_NEWNS | CLONE_NEWUTS | CLONE_NEWNET | CLONE_NEWPID | SIGCHLD, cfg);
```

见 `mini-runc.c:651`。

| Namespace | 作用 |
|---|---|
| `CLONE_NEWNS` | 独立 mount namespace，容器挂载不污染宿主机 |
| `CLONE_NEWUTS` | 独立 hostname/UTS |
| `CLONE_NEWNET` | 独立网络命名空间，本实现不配置网络 |
| `CLONE_NEWPID` | 独立 PID namespace，容器内进程可看到自己的 PID 视角 |

注意：这里**没有**在 `clone` 时带 `CLONE_NEWUSER`，而是沿用外层已 bootstrap 的 userns 来获得 mount/pivot_root 等能力；内层 userns 在 pivot_root 后再创建。

### 5. 应用 Cgroup 限额

`clone_child()` 在拿到容器 PID 后调用 `cgroup_apply()`，创建 `mini-runc-<pid>` 子 cgroup，写入 CPU/memory 限额，并把 PID 写入 `cgroup.procs`。见 `mini-runc.c:375`。

```text
mkdir cgroup 子目录
  -> cpu.max / cpu.cfs_quota_us
  -> memory.max / memory.limit_in_bytes
  -> cgroup.procs = <container pid>
```

如果没有可写 cgroup，打印 warning，容器仍可继续运行，只是不强制资源限制。

### 6. 容器内挂载准备

`container_main()` 首先执行 `prepare_mounts()`，见 `mini-runc.c:549`。

1. **挂载传播隔离**：`mount(NULL, "/", NULL, MS_REC|MS_PRIVATE, NULL)`，避免容器挂载泄漏。
2. **bind rootfs 到自身**：满足 `pivot_root` 对新根挂载点的要求。
3. **准备 /dev**：挂载 tmpfs，并 bind `/dev/null,zero,full,random,urandom,tty`；挂载 devpts；创建常用 symlink。见 `mini-runc.c:519`。

```text
/dev/ptmx   -> /dev/pts/ptmx
/dev/fd     -> /proc/self/fd
/dev/stdin  -> /proc/self/fd/0
/dev/stdout -> /proc/self/fd/1
/dev/stderr -> /proc/self/fd/2
```

4. **挂载 proc/sys**：`/proc` 必须挂载；`/sys` 以只读方式尽量挂载，失败仅 warning。
5. **注入 hostname**：把 host 上临时 hostname 文件 bind mount 到容器 `/etc/hostname`。
6. **处理 `-v` bind mount**：`realpath` 解析源路径，在 rootfs 下创建目标文件/目录，再 `MS_BIND|MS_REC` 挂载。

### 7. pivot_root 切换根文件系统

挂载准备完成后，执行切根：

```text
mkdir rootfs/.mini-runc-oldroot
pivot_root(rootfs, rootfs/.mini-runc-oldroot)
chdir("/")
umount2("/.mini-runc-oldroot", MNT_DETACH)
rmdir("/.mini-runc-oldroot")
```

见 `mini-runc.c:627`。

重点：`pivot_root` 只改变进程根目录，不会破坏已经建立好的 mount namespace 挂载关系。pivot 前挂到 `rootfs/dev`、`rootfs/proc` 的内容，pivot 后直接成为 `/dev`、`/proc`。

### 8. 设置 Hostname 并进入内层 User Namespace

切根后设置容器 hostname，并写入 `HOSTNAME` 环境变量。然后调用 `enter_user_namespace(geteuid())` 创建内层 user namespace：见 `mini-runc.c:641`。

```text
sethostname(random)
setenv(HOSTNAME)

unshare(CLONE_NEWUSER)
write setgroups deny
write uid_map "0 <id> 1"
write gid_map "0 <id> 1"
setgid(0); setuid(0)
```

在 rootless 路径中，外层已经把 host uid 映射为 userns 内的 uid 0，因此这里传入 `geteuid()`（0）会写出 `0 0 1`，形成两层映射：

```text
容器内 uid 0  ->  外层 userns uid 0  ->  宿主机普通 uid
```

这就是“容器里是 root，宿主机上不是 root”的关键。

### 9. Exec 用户命令

最后 `execvp(cfg->cmd[0], cfg->cmd)` 用用户命令替换当前容器进程，容器 PID 1（在该 PID namespace 视角下）成为目标命令。见 `mini-runc.c:646`。

### 10. 退出与清理

父侧 `clone_child()` 等待容器进程退出并透传退出码；`main()` 等待 `clone_child()`，执行 `cgroup_cleanup()` 删除 cgroup 子目录，并删除 hostname 临时文件。见 `mini-runc.c:664`、`mini-runc.c:797`。

## 验证建议

```bash
# rootless 运行，不要 sudo
./mini-runc rootfs /bin/sh

# 容器内
id
hostname
cat /proc/1/cgroup
touch /tmp/from-container
ls -ln /tmp/from-container
```

预期：

- 容器内 `id` 为 `uid=0(root)`。
- 宿主机看到容器创建的文件属主是当前普通用户，不是 host root。
- `-c/-m` 只有在委托 cgroup 可写时才会真正生效；否则看到 warning。

## 已知限制

- 未实现 capability/seccomp 配置。
- 仅创建 `CLONE_NEWNET`，不配置 veth/bridge/NAT。
- user 映射是单条 `0 <id> 1`，没有 subuid/subgid 范围映射。
- `sudo ./mini-runc ...` 会绕过 rootless bootstrap，通常导致 host-root 映射，不应作为 rootless 用法。
