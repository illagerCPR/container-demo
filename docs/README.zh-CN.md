# minictr：用 C 和 Linux 系统调用实现一个最小容器

[English](../README.md) | **简体中文**

`minictr` 是一个约 700 行的 C 程序，它把某个进程放进一组独立的 Linux
命名空间里，并给它一个私有的根文件系统。它**不使用** Docker、Podman 或
runc——整个运行时直接建立在 `clone(2)`、`mount(2)`、`pivot_root(2)`、
`sethostname(2)` 与 cgroup v2 文件系统之上。

它的目标只有一个：回答**“容器到底是什么”**这个问题。

```
宿主机                           minictr                   容器
┌──────────────────┐            ┌──────────────┐           ┌─────────────────┐
│ shell / make     │───────────>│ clone(2)     │──────────>│ PID 1  /init    │
│ (宿主机命名空间)  │            │ userns 映射  │           │ / = rootfs      │
│                  │<───────────│ waitpid(2)   │<──────────│ /proc = 新 proc │
└──────────────────┘            └──────────────┘           └─────────────────┘
```

## 它演示了哪些内核能力

| 内核特性               | 用途                                | 文件              |
| ---------------------- | ----------------------------------- | ----------------- |
| user namespace         | 让普通用户看起来像 root，但不获得真实权限 | `src/main.c`      |
| `pivot_root(2)`         | 构造私有文件系统视图                | `src/container.c` |
| PID namespace          | 容器内进程自认为是 PID 1            | `src/container.c` |
| mount / UTS / IPC / net | 隔离挂载、主机名、IPC、网卡         | `src/main.c`      |
| cgroup v2              | 限制 CPU、内存、进程数              | `src/cgroup.c`    |
| netlink `RTM_NEWLINK`  | 在新网络命名空间里启用 `lo`         | `src/netns.c`     |
| PID 1 init             | 回收僵尸进程、传递退出码            | `src/init.c`      |

## 环境要求

* Linux 5.11 及以上，开启 cgroup v2 统一层级（已在 WSL2、内核 6.18 上测试）
* `gcc` 与 `make`，不需要安装任何其他软件包

## 构建与运行

```console
$ make               # 生成 build/minictr 与静态链接的 build/init
$ make rootfs        # 把 init 复制进 rootfs/，构成容器镜像目录
$ make demo          # 运行容器
$ make check         # 运行五项自检
```

`make demo` 的输出：

```
=== inside the container ===
PID            : 1
hostname       : demo
uid/gid        : 0/0
NSpid          : 1
PID == 1       : yes
capabilities   : 000001ffffffffff
root            : /init exists, 838512 bytes
host /home     : not visible (good)
host /etc/passwd: not visible (good)
/proc/1        : ok
loopback       : UP
exiting with   : 0
```

## 用法

```
minictr run --rootfs DIR [选项] -- 命令 [参数...]

  --rootfs DIR      作为容器根目录的路径（必填）
  --hostname NAME   UTS 命名空间内的主机名（默认 minictr）
  --memory MiB      通过 cgroup v2 限制内存（默认不限）
  --pids N          通过 cgroup v2 限制进程数（默认不限）
  --cpu PERCENT     CPU 配额，单核百分比（默认不限）
```

可以试试：

```console
# 退出码能穿过 PID 命名空间回到宿主机
$ ./build/minictr run --rootfs ./rootfs -- /init 7 ; echo "宿主机看到 $?"
...
宿主机看到 7

# 宿主机文件系统不可见：容器里只有 /init、/proc 和根目录
$ ./build/minictr run --rootfs ./rootfs -- /init

# 资源限制（创建 cgroup 需要 sudo）
$ sudo ./build/minictr run --rootfs ./rootfs --memory 32 --pids 16 -- /init
```

## 跑一个真实发行版：Alpine

`rootfs/` 里的迷你镜像只是占位符。想看真实的 Linux 用户态在容器里启动，
就下载 Alpine 官方的 minirootfs：

```console
$ make alpine          # 下载并解包到 ./alpine（校验 SHA-256）
$ make alpine-demo     # 在 Alpine 里启动 /bin/sh
$ make alpine-check    # 针对真实镜像跑五项断言
```

```console
$ sudo ./build/minictr run --rootfs ./alpine --hostname alpine -- /bin/sh
/ # cat /etc/alpine-release
3.25.0
/ # ps aux
PID   USER     TIME  COMMAND
    1 root      0:00 /bin/sh          <- 它是 PID 1，也是唯一的进程
/ # ls /home                          <- 宿主机的 /home 不在这里
```

用 root 运行是值得的：此时运行时会跳过 user 命名空间，setuid 程序与设备节点
的表现和真机一致。不用 root 也能跑，只是调用者的 UID 被映射成容器内的 root。

## 五步看懂它

1. **进入命名空间**：父进程调用 `clone(2)`，请求 PID、mount、UTS、IPC、net
   五类命名空间；如果自己不是 root，再额外请求 `CLONE_NEWUSER`。只有子进程
   进入新世界。
2. **映射身份**：若不是 root，父进程把 `0 <宿主机uid> 1` 写进
   `/proc/<pid>/uid_map`，先写 `setgroups=deny` 再写 `gid_map`。于是子进程里
   的 UID 0 其实就是调用者自己，并没有获得额外权限。用 `sudo` 启动时这一步
   被跳过，子进程在镜像内是真正的特权身份——完整的发行版镜像正需要这个。
3. **私有挂载**：子进程把挂载传播设为 private，再把 `--rootfs` 绑定挂载到
   一个临时目录上，为 `pivot_root` 准备挂载点。
4. **切换根目录**：`pivot_root(2)` 把镜像目录变成新的 `/`，旧根被挪到它下面，
   随后惰性卸载，宿主机文件系统就此彻底消失。
5. **重建 /proc 并 exec**：在新 PID 命名空间里重新挂载 procfs，最后
   `execv(2)` 执行指定命令，它便成为容器里的 PID 1。

逐行讲解见 [`CODE-WALKTHROUGH.zh-CN.md`](CODE-WALKTHROUGH.zh-CN.md)，
英文版见 [`CODE-WALKTHROUGH.md`](CODE-WALKTHROUGH.md)。

## 局限

`minictr` 是教学示例，不是安全沙箱。它**没有**实现 seccomp、能力位裁剪、
只读根文件系统、镜像分层、veth 网络和 ID 映射文件系统。命名空间隔离的是
**视图**而不是**安全边界**，请不要用它运行不可信代码。

## 许可证

[MIT](../LICENSE)
