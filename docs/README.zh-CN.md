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
$ curl -fLO https://github.com/illagerCPR/container-demo/releases/latest/download/minictr-0.1.2-x86_64.tar.gz
$ curl -fLO https://github.com/illagerCPR/container-demo/releases/latest/download/minictr-0.1.2-x86_64.tar.gz.sha256

# 2. 校验并解压
$ sha256sum -c minictr-0.1.2-x86_64.tar.gz.sha256
minictr-0.1.2-x86_64.tar.gz: OK
$ tar -xzf minictr-0.1.2-x86_64.tar.gz
$ cd minictr-0.1.2-x86_64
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

## 命令参考

这是发布版二进制的完整接口。

```
minictr run (--rootfs DIR | --image REF) [选项] -- 命令 [参数...]
minictr pull REF
minictr images
```

### `minictr run` —— 启动容器

创建命名空间、构建根文件系统，然后用目标命令替换 PID 1。容器的退出码就是
`minictr` 的退出码。

| 选项 | 参数 | 默认值 | 作用 |
| ---- | ---- | ------ | ---- |
| `--rootfs` | 目录 | — | 用该目录作为容器的 `/`，与 `--image` 互斥 |
| `--image` | 引用 | — | 解析镜像（内置名、归档、目录），首次使用自动下载，与 `--rootfs` 互斥 |
| `--hostname` | 名称 | `minictr` | 新 UTS 命名空间内的主机名，宿主机不受影响 |
| `--memory` | MiB | 不限 | cgroup v2 `memory.max`，超限会被 OOM 杀死 |
| `--pids` | 数量 | 不限 | cgroup v2 `pids.max`，限制容器内进程/线程数 |
| `--cpu` | 百分比 | 不限 | cgroup v2 `cpu.max` 配额，相对单核（`50` = 半核） |
| `--` | — | — | 其后的内容原样作为要执行的命令与参数 |

说明：

* `--rootfs` 与 `--image` 只能二选一，两个都给会报错；
* 命令必须放在 `--` 之后，且路径在**容器内**解析（写 `/bin/sh`，不是 `./sh`）；
* 资源限制需要在 `/sys/fs/cgroup` 下创建 cgroup 的权限；没有权限时容器照常
  运行，只打印一行说明表示限额被跳过；
* 发给 `minictr` 的信号不会转发给容器内进程，运行时只是等待 PID 1 退出。

### `minictr pull` —— 只下载不运行

解析方式与 `--image` 完全一致，并打印最终目录。适合 CI，或把大文件下载与
真正启动分开：

```console
$ ./minictr pull ubuntu:24.04.5
minictr: downloading https://cdimage.ubuntu.com/ubuntu-base/releases/24.04/release/ubuntu-base-24.04.5-base-amd64.tar.gz
minictr: checksum ok
minictr: image ubuntu:24.04.5 ready at ~/.cache/minictr/images/ubuntu-24.04.5-amd64
/home/you/.cache/minictr/images/ubuntu-24.04.5-amd64
```

### `minictr images` —— 列出缓存

每个缓存镜像打印一个目录名，不访问网络；缓存为空时也返回 0。

```console
$ ./minictr images
alpine-3.25.0-x86_64
ubuntu-24.04.5-amd64
custom-9f2c1d4be7a05e63
```

### 镜像引用形式

| 引用 | 含义 |
| ---- | ---- |
| `alpine` | 内置 Alpine minirootfs，固定版本 |
| `alpine:3.25.0` | 同上，写出版本号 |
| `ubuntu` / `ubuntu:24.04.5` | 内置 Ubuntu base 镜像 |
| `./rootfs.tar.gz` | 自定义归档，只解包一次并按内容摘要缓存 |
| `./some-dir/` | 已存在的目录，直接作为 `/` |

内置名只接受下表中列出的版本；写错名字时会打印支持列表，而不是去下载一个
未经校验的东西。

| 镜像 | 版本 | 归档 | 校验 |
| ---- | ---- | ---- | ---- |
| `alpine` | 3.25.0 | Alpine minirootfs | SHA-256 固定 |
| `ubuntu` | 24.04.5 | Ubuntu base | SHA-256 固定 |

### 环境变量

| 变量 | 默认 | 含义 |
| ---- | ---- | ---- |
| `MINICTR_IMAGE_DIR` | 未设置 | 镜像缓存目录，优先于下面两项 |
| `XDG_CACHE_HOME` | 未设置 | 次选：`$XDG_CACHE_HOME/minictr/images` |
| `HOME` | 未设置 | 再次：`$HOME/.cache/minictr/images`；都未设置则用 `/tmp/minictr/images` |

### 退出码

| 码 | 含义 |
| -- | ---- |
| 0–255 | 容器自身的退出码 |
| 128 + N | 容器内 PID 1 被信号 N 杀死（如 137 = `SIGKILL`） |
| 1 | 运行时失败（镜像损坏、挂载失败等） |
| 2 | 用法错误（参数不对、镜像名未知） |

### 外部依赖

`minictr` 本身是单个二进制。只有镜像模式会调用外部程序：

| 工具 | 用途 | 缺失时 |
| ---- | ---- | ------ |
| `curl`，否则 `wget` | 下载镜像 | 明确报错；`--rootfs` 仍可正常使用 |
| `tar` | 解包归档 | 下载校验后会明确报错 |
| `sha256sum`，否则 `shasum` | 校验下载 | 打印“已跳过校验”的警告 |

### 常用示例

```console
# 自带的迷你镜像，指定主机名
$ ./minictr run --rootfs ./rootfs --hostname demo -- /init 0

# 退出码穿过命名空间边界
$ ./minictr run --rootfs ./rootfs -- /init 7 ; echo "宿主机看到 $?"
宿主机看到 7

# 真实发行版，首次下载后走缓存
$ ./minictr run --image alpine -- /bin/sh
$ ./minictr run --image ubuntu:24.04.5 -- /bin/bash

# 自己打包的自定义根文件系统
$ tar -czf my-rootfs.tar.gz -C ./my-rootfs .
$ ./minictr run --image ./my-rootfs.tar.gz -- /bin/sh

# 先预取，再带限额复用
$ ./minictr pull ./my-rootfs.tar.gz
$ ./minictr run --image ./my-rootfs.tar.gz --memory 128 --pids 32 -- /bin/sh
```

## 内置镜像与自定义 rootfs

压缩包里的 `rootfs/` 只是占位符，要跑真实用户态有三条路。

### Alpine（小、快）

```console
$ ./minictr run --image alpine -- /bin/sh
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

### Ubuntu base

```console
$ ./minictr run --image ubuntu:24.04.5 --hostname ubuntu -- /bin/bash
minictr: downloading https://cdimage.ubuntu.com/ubuntu-base/releases/24.04/release/ubuntu-base-24.04.5-base-amd64.tar.gz
minictr: checksum ok
minictr: image ubuntu:24.04.5 ready at ~/.cache/minictr/images/ubuntu-24.04.5-amd64
root@ubuntu:/# . /etc/os-release; echo "$PRETTY_NAME"
Ubuntu 24.04.5 LTS
root@ubuntu:/# ps -eo pid,comm
    PID COMMAND
      1 bash
```

### 自定义 rootfs

任何目录都能当根文件系统；任何归档都会被解包进缓存，并以它的 SHA-256 作为
键——同一个归档永远对应同一个缓存项，不同的归档不会互相覆盖：

```console
$ ./minictr run --image ./my-rootfs/ -- /bin/sh          # 目录，原地使用
$ ./minictr run --image ./my-rootfs.tar.gz -- /bin/sh    # 归档，只解包一次
minictr: unpacking custom rootfs ./my-rootfs.tar.gz
minictr: custom image ready at ~/.cache/minictr/images/custom-9f2c1d4be7a05e63
```

自定义镜像不做固定摘要校验——那是你自己的归档，信任判断由你负责。其余行为
（暂存解包、原子改名、缓存复用）与内置镜像完全一致。

### 镜像缓存规则

| 项目 | 取值 |
| ---- | ---- |
| 缓存位置 | `$MINICTR_IMAGE_DIR`，否则 `$XDG_CACHE_HOME/minictr/images`，再否则 `~/.cache/minictr/images` |
| 目录命名 | 内置镜像 `<名>-<版本>-<架构>/`；归档 `custom-<摘要>/` |
| 同时保留 | 源归档 `<名>-<版本>-<架构>.tgz` |
| 完整性 | 按版本与架构固定 SHA-256；不匹配则中止并删除下载文件 |
| 重新下载 | 删掉 `.tgz`（或整个缓存目录）后重新 pull |
| 离线使用 | 一旦缓存，运行无需联网 |

下载使用 `curl`，没有则回退 `wget`；解包使用 `tar`。下载先写临时文件名，完成
后才改名；解包在暂存目录中进行、成功后整体改名，因此中途失败不会留下“看起来
完整”的半截镜像。

### 对应的 make 目标

| 目标 | 等价于 |
| ---- | ------ |
| `make alpine` | `minictr pull alpine:3.25.0` |
| `make alpine-demo` | 用 `/bin/sh` 跑 Alpine |
| `make alpine-check` | 对 Alpine 跑七项断言 |
| `make ubuntu` | `minictr pull ubuntu:24.04.5` |
| `make ubuntu-demo` | 用 `/bin/bash` 跑 Ubuntu |
| `make ubuntu-check` | 对 Ubuntu 跑七项断言 |
| `make image-check` | 上面两者都跑 |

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
