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
* 从源码构建需要 `gcc` 与 `make`；**直接使用发布版二进制则不需要编译器**
* `--image` 模式会调用 `curl`（没有就用 `wget`）与 `tar`，主流发行版都自带

## 使用发布版（无需编译）

每个版本都会发布 x86_64 压缩包，下载解压即可运行：

```console
# 1. 从 Release 页面下载两个文件
$ curl -fLO https://github.com/illagerCPR/container-demo/releases/latest/download/minictr-0.1.1-x86_64.tar.gz
$ curl -fLO https://github.com/illagerCPR/container-demo/releases/latest/download/minictr-0.1.1-x86_64.tar.gz.sha256

# 2. 校验并解压
$ sha256sum -c minictr-0.1.1-x86_64.tar.gz.sha256
minictr-0.1.1-x86_64.tar.gz: OK
$ tar -xzf minictr-0.1.1-x86_64.tar.gz
$ cd minictr-0.1.1-x86_64
```

压缩包内容：

| 路径 | 说明 |
| ---- | ---- |
| `minictr` | 运行时本体 |
| `init` / `rootfs/` | 约 30 行的 PID 1 与启动它的迷你镜像 |
| `docs/` | 使用说明与逐行讲解 |
| `QUICKSTART.md` | 下面三条命令 |

```console
# 跑自带的迷你镜像
$ ./minictr run --rootfs ./rootfs --hostname demo -- /init 0

# 退出码穿过命名空间回到宿主机
$ ./minictr run --rootfs ./rootfs -- /init 7 ; echo $?
7

# 跑真实 Alpine，首次使用自动下载
$ ./minictr run --image alpine -- /bin/sh
```

二进制可任意搬动，无需安装。用 root（例如 `sudo ./minictr ...`）运行时容器内
拥有完整 capability，真实发行版镜像需要这一点。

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
minictr run (--rootfs DIR | --image REF) [选项] -- 命令 [参数...]
minictr pull REF

  --rootfs DIR      作为容器根目录的路径
  --image REF       命名镜像，首次使用自动下载（alpine、alpine:3.25.0）
  --hostname NAME   UTS 命名空间内的主机名（默认 minictr）
  --memory MiB      通过 cgroup v2 限制内存（默认不限）
  --pids N          通过 cgroup v2 限制进程数（默认不限）
  --cpu PERCENT     CPU 配额，单核百分比（默认不限）
```

`--rootfs` 与 `--image` 必须二选一。`minictr pull` 只填充镜像缓存，适合 CI
或希望把下载与启动分开的场合。

可以试试：

```console
# 退出码能穿过 PID 命名空间回到宿主机
$ ./build/minictr run --rootfs ./rootfs -- /init 7 ; echo "宿主机看到 $?"
...
宿主机看到 7

# 宿主机文件系统不可见：容器里只有 /init、/proc 和根目录
$ ./build/minictr run --rootfs ./rootfs -- /init

# 命名镜像只下载一次，之后走缓存
$ ./build/minictr pull alpine
$ ./build/minictr run --image alpine -- /bin/sh

# 资源限制（创建 cgroup 需要 root）
$ sudo ./build/minictr run --rootfs ./rootfs --memory 32 --pids 16 -- /init
```

## 跑一个真实发行版：Alpine

`rootfs/` 里的迷你镜像只是占位符。运行时可以自己下载 Alpine 官方 minirootfs
并把它当作容器根目录：

```console
$ ./build/minictr run --image alpine -- /bin/sh
minictr: downloading https://dl-cdn.alpinelinux.org/alpine/v3.25/releases/x86_64/alpine-minirootfs-3.25.0-x86_64.tar.gz
minictr: checksum ok
minictr: image alpine:3.25.0 ready at ~/.cache/minictr/images/alpine-3.25.0-x86_64
/ # cat /etc/alpine-release
3.25.0
/ # ps aux
PID   USER     TIME  COMMAND
    1 root      0:00 /bin/sh          <- 它是 PID 1，也是唯一的进程
/ # ls /home                          <- 宿主机的 /home 不在这里
```

Makefile 里是同一件事的封装：

```console
$ make alpine          # minictr pull alpine:3.25.0
$ make alpine-demo     # minictr run --image alpine:3.25.0 -- /bin/sh
$ make alpine-check    # 针对真实镜像跑六项断言
```

### 镜像缓存规则

| 项目 | 取值 |
| ---- | ---- |
| 引用写法 | `alpine`、`alpine:3.25.0`（`latest` 指向固定版本） |
| 缓存位置 | `$MINICTR_IMAGE_DIR`，否则 `$XDG_CACHE_HOME/minictr/images`，再否则 `~/.cache/minictr/images` |
| 缓存内容 | `alpine-<版本>-<架构>/`（根文件系统）与 `alpine-<版本>-<架构>.tgz` |
| 完整性 | 按版本与架构固定 SHA-256；不匹配则中止并删除下载文件 |
| 重新下载 | 删掉 `.tgz`（或整个缓存目录）后重新 pull |

下载使用 `curl`，没有则回退 `wget`；解包使用 `tar`。下载先写临时文件名、完成
后才改名，解包也在临时目录中进行再整体改名，因此中途失败不会留下“看起来
完整”的半截镜像。

## root 与普通用户模式

两种都能跑，区别在于容器内能做什么：

| | 普通用户 | root |
| --- | --- | --- |
| user 命名空间 | 创建，UID 0 映射到你 | 跳过 |
| 容器内 capability | 无 | 完整集合 |
| setuid 程序、`mknod` | 不可用 | 正常 |
| Alpine 镜像 | 跑 shell 和普通工具可用 | 功能完整 |

运行时会检测 `geteuid() == 0` 自动切换，不需要记参数。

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
