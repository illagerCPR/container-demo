# 逐行解读 minictr

本文按**文件顺序、行号顺序**解释仓库中每一段 C 代码。讲解面向“已经会 C，
但没有写过容器运行时”的读者。

> 阅读顺序建议：`minictr.h` → `main.c` → `container.c` → `netns.c` →
> `cgroup.c` → `init.c`。前四个文件构成“运行时”，`init.c` 构成“镜像里的
> 第一个进程”。

---

## 0. 先把原理讲清楚：容器 = 命名空间 + 根文件系统

一个普通进程能看见的东西——PID、主机名、挂载表、网卡、IPC 对象——都由
**内核的命名空间（namespace）**决定。给进程换一组命名空间，它看到的世界就
变了；再给它一个私有的根目录，它就有了“自己的系统”。

```
fork/clone
   └─ 新进程 ── 进入 6 类命名空间
                 ├─ user   ：看起来是 root，其实映射到你自己的 UID
                 ├─ pid    ：自己变成 PID 1
                 ├─ mnt    ：挂载表独立
                 ├─ uts    ：主机名独立
                 ├─ ipc    ：System V IPC / POSIX 消息队列独立
                 └─ net    ：网卡独立

pivot_root(2) ── 把 rootfs 目录变成 "/"，宿主根目录消失
```

`minictr` 做的就是这两件事，全部用系统调用完成。

---

## 1. `src/minictr.h`（54 行）

### 头文件保护与依赖

```c
#ifndef MINICTR_H
#define MINICTR_H
#include <sys/types.h>
```

常规的 include guard。`sys/types.h` 提供 `pid_t`，后面的函数原型要用。

### 错误处理函数声明

```c
void die(const char *msg);
void die_errno(const char *msg);
```

两个“致命错误”出口：

* `die` 只打印消息；
* `die_errno` 额外把 `errno` 翻译成可读文本（`strerror`）。

它们的实现在 `main.c`，但所有文件都会用，所以声明放在公共头文件里。

### 子进程栈大小

```c
#define CHILD_STACK_SIZE (1024 * 1024)
```

`clone(2)` 不像 `fork(2)` 那样自动复制父进程的栈。使用 `clone` 的
“函数指针 + 栈指针”形式时，必须自己提供一块栈内存，并且这块内存在子进程
运行期间不能被释放。1 MiB 对这个小程序绰绰有余。

### 描述一次运行的配置结构

```c
struct container {
	char *rootfs;
	char *hostname;
	char **argv;
	int mem_mb;
	int pids;
	int cpu_pct;
};
```

这是整个程序的“参数包”：

* `rootfs`：宿主机上哪个目录当容器根目录；
* `hostname`：新 UTS 命名空间里的主机名；
* `argv`：要在容器里执行的命令（`argv[0]` 是程序路径）；
* `mem_mb` / `pids` / `cpu_pct`：cgroup 限额，0 表示不限。

这个结构体的实例在 `main()` 里创建，通过 `clone` 的参数传给子进程，
所以**父子进程看到的是同一份配置**。

### 同步管道

```c
extern int sync_fd;
extern int sync_write_fd;
```

这是本程序里最容易被忽略、却最关键的细节之一，详见 `main.c` 的讲解：
父进程必须先把 UID/GID 映射写进 `/proc/<pid>/uid_map`，子进程才能挂载
文件系统。两者需要一个“我到点了”的信号。这里选择了管道：父进程持有写端，
准备好了就关闭，子进程读读端读到 EOF 即放行。

把两个 fd 暴露为全局变量，是为了让 `clone` 的子函数保持 `int f(void *)`
这个固定签名（内核只给一个参数）。

### 各模块导出的函数

```c
void net_setup_loopback(void);
int  cgroup_limit(pid_t pid, const struct container *c);
void cgroup_release(pid_t pid);
int  container_child(void *arg);
```

四个函数分别位于 `netns.c`、`cgroup.c`、`container.c`。头文件到此为止，
整个程序对外只有这几样东西。

---

## 2. `src/main.c`（约 255 行）

这是父进程：解析参数、创建命名空间、写映射、等待、转发退出码。

### 2.1 头部与全局变量

```c
#define _GNU_SOURCE
```

必须放在所有 `#include` 之前。它让 glibc 暴露 `clone`、`CLONE_NEW*`
等 GNU 扩展。

```c
int sync_fd = -1;
int sync_write_fd = -1;
```

同步管道的两端。`-1` 表示“不启用同步”，这样即使被别的程序当作库调用，
也不会误读。

### 2.2 错误出口

```c
void die(const char *msg)
{
	fprintf(stderr, "minictr: %s\n", msg);
	exit(1);
}

void die_errno(const char *msg)
{
	fprintf(stderr, "minictr: %s: %s\n", msg, strerror(errno));
	exit(1);
}
```

出错时直接退出。对命令行工具来说这是合理的：调用者只关心“成功 / 失败 /
错误信息”。

### 2.3 `drop_setgroups_permission()`：处理 setgroups 权限

```c
static void drop_setgroups_permission(void)
{
	FILE *f = fopen("/proc/self/setgroups", "w");
	if (f == NULL)
		return;
	fputs("deny", f);
	fclose(f);
}
```

内核的安全策略规定：如果当前进程还能通过 `setuid` 提权（例如自己拥有某个
可执行文件且该文件有 setuid 位），它就不允许创建新的 user namespace。
写入 `deny` 相当于声明“我不要这个能力了”，从而通过检查。

这个检查在 Linux 6.6 之后才允许非特权进程自己清除。打不开文件就跳过，
不视为错误。

它作用于**当前进程**，不是子进程；真正给容器内映射权限的，是后面
`configure_userns()` 里对 `/proc/<pid>/setgroups` 的那次写入。

### 2.4 `configure_cgroups()`

```c
static void configure_cgroups(pid_t pid, const struct container *c)
{
	if (c->mem_mb == 0 && c->pids == 0 && c->cpu_pct == 0)
		return;
	cgroup_limit(pid, c);
}
```

三个限额都没设置就完全跳过，避免无意义地创建 cgroup 目录。只要有一个
设置了，就交给 `cgroup.c`。

### 2.5 `write_plain()` 与 `write_map()`

```c
static void write_plain(const char *path, const char *value)
{
	FILE *f = fopen(path, "w");
	if (f == NULL)
		return;
	fputs(value, f);
	fclose(f);
}
```

`/proc/<pid>/setgroups` 的内容是固定的字符串 `deny`，不需要格式化，因此
单独一个最简函数。

```c
static void write_map(pid_t pid, const char *file,
		      unsigned int inside, unsigned int outside)
{
	char path[64], line[64];
	FILE *f;
	int len;

	snprintf(path, sizeof(path), "/proc/%d/%s", pid, file);
	f = fopen(path, "w");
	if (f == NULL)
		die_errno(path);
	len = snprintf(line, sizeof(line), "%u %u 1\n", inside, outside);
	if (fwrite(line, 1, (size_t)len, f) != (size_t)len)
		die_errno(path);
	fclose(f);
}
```

`uid_map` / `gid_map` 的格式是三列：`容器内ID 宿主机ID 数量`。

```
0 1000 1
```

意思是“容器内的 UID 0 映射到宿主机的 UID 1000，共 1 个”。写这一行之后，
子进程里的 `getuid()` 返回 0，而内核检查权限时用的是宿主机的 1000——所以
它看起来是 root，实际上还是你。

用 `fwrite` 而不是 `fprintf`，是为了能检查短写（写文件被信号打断等情况）。

### 2.6 `configure_userns()`

```c
static void configure_userns(pid_t pid)
{
	char path[64];

	write_map(pid, "uid_map", 0, (unsigned int)getuid());

	snprintf(path, sizeof(path), "/proc/%d/setgroups", pid);
	write_plain(path, "deny\n");
	write_map(pid, "gid_map", 0, (unsigned int)getgid());
}
```

三个动作的顺序**不能换**：

1. 先写 `uid_map`（可以单独写）；
2. 再写 `setgroups=deny`——否则下一个写入会以 `EPERM` 失败；
3. 最后写 `gid_map`。

正是这一步让容器内 `uid/gid` 显示为 `0/0`。如果漏掉第 2 步，`gid_map`
写入失败，容器内的 GID 保持 65534（`nogroup`），文件归属也会错乱。

### 2.7 `usage()` 与 `parse_args()`

```c
static void usage(void)
{
	fprintf(stderr, "usage: minictr run --rootfs DIR [options] -- CMD [ARG...]\n" ...);
	exit(2);
}
```

`exit(2)`：参数错误用 2，运行失败用 1，与常见命令行约定一致。

```c
static void parse_args(int argc, char **argv, struct container *c)
{
	memset(c, 0, sizeof(*c));
	c->hostname = "minictr";
	for (i = 2; i < argc; i++) {
		if (strcmp(argv[i], "--") == 0) { i++; break; }
		else if (strcmp(argv[i], "--rootfs") == 0 && i + 1 < argc)
			c->rootfs = argv[++i], have_rootfs = 1;
		...
	}
	if (!have_rootfs) usage();
	if (i >= argc) usage();
	c->argv = &argv[i];
}
```

几个要点：

* `memset` 把结构体清零，保证所有整数限额是 0（不限）；
* 从 `argv[2]` 开始解析，因为 `argv[1]` 是子命令 `run`；
* 遇到 `--` 就停止解析，剩下的全部原样交给容器——这样容器里的命令也可以
  带 `--` 开头的参数；
* `c->argv = &argv[i]` 直接指向进程自己的参数数组，**不复制**，因此
  `execv` 时能直接使用。

### 2.8 `main()`：完整流程

```c
struct container c;
char *stack;
int flags;
int status;
int sync_pipe[2];
pid_t pid = -1;
int child_reaped = 0;
```

局部变量。注意 `pid = -1` 和 `child_reaped = 0` 是防御性初始化：后面出错
时的路径不会用到未初始化的值。

```c
if (strcmp(argv[1], "pull") == 0) {
	char *path = image_resolve(argv[2]);
	printf("%s\n", path);
	free(path);
	return 0;
}
if (strcmp(argv[1], "run") != 0)
	usage();

parse_args(argc, argv, &c);

/* 命名镜像在 clone 之前解析成目录，缓存命中时几乎零开销 */
if (c.image != NULL)
	c.rootfs = image_resolve(c.image);

drop_setgroups_permission();
```

两个子命令：`pull` 只填充缓存并打印目录；`run` 接受 `--rootfs` 或 `--image`。
把镜像解析放在 `clone` **之前**，命名空间那部分代码就完全不必知道根目录
从哪来——`container_child` 运行时，`c->rootfs` 永远只是一个普通路径。

`parse_args` 会拒绝同时给出两者，因为无法判断该以哪个为准。

#### 选择命名空间

```c
flags = SIGCHLD | CLONE_NEWPID | CLONE_NEWNS | CLONE_NEWUTS |
	CLONE_NEWIPC | CLONE_NEWNET;
root_mode = (geteuid() == 0);
if (!root_mode)
	flags |= CLONE_NEWUSER;
```

这段是程序的灵魂，逐个看：

| 标志 | 新命名空间 | 效果 |
| --- | --- | --- |
| `SIGCHLD` | （不是命名空间） | 子进程退出时给父进程发信号，并保持可 wait |
| `CLONE_NEWUSER` | user | 子进程拥有独立的 UID/GID 映射（仅非 root 时请求） |
| `CLONE_NEWPID` | PID | 子进程成为新 PID 空间的 1 号 |
| `CLONE_NEWNS` | mount | 子进程的挂载表独立 |
| `CLONE_NEWUTS` | UTS | 主机名、域名独立 |
| `CLONE_NEWIPC` | IPC | System V IPC 独立 |
| `CLONE_NEWNET` | network | 网卡、路由、防火墙规则独立 |

**`SIGCHLD` 为什么必须写？** `clone` 的 flags 低字节是“退出时给父进程发
哪个信号”，为 0 表示不通知。内核因此认为没人会 wait 这个子进程，退出时
直接回收，父进程的 `waitpid` 只能得到 `ECHILD`，退出码也就永远丢失了。
这是本项目开发过程中真实踩到的坑。

**为什么 `CLONE_NEWUSER` 要按 root 与否区分？** 非 root 时它是必需的：
单独的 mount 命名空间归属于宿主机的 user 命名空间，非特权进程进入后挂
procfs 会被拒绝（`EPERM`）；两者一起请求时，新的 mount 命名空间归属于新的
user 命名空间，权限模型才自洽。

用 root 运行时则相反：没有可映射的 UID，且跳过 user 命名空间可以让子进程
保留完整的 capability 集合——只有这样才能跑真实的发行版镜像（`mknod`
建设备节点、setuid 程序、正确的文件属主）。这正是 `make alpine-check` 在
CI 里用 `sudo` 运行的原因。

#### 建立同步管道

```c
if (pipe(sync_pipe) < 0)
	die_errno("pipe");
sync_fd = sync_pipe[0];
sync_write_fd = sync_pipe[1];
```

这里 `sync_fd` 是读端、`sync_write_fd` 是写端。**为什么要同步？**

`clone` 返回时子进程已经可以运行了。此时父进程还没来得及写 `uid_map`，
子进程看到的仍然是宿主机用户身份，挂载 procfs 会失败。所以子进程先在读端
阻塞，等父进程写完映射、关闭写端（读端收到 EOF）再继续。

#### 分配栈并 clone

```c
stack = malloc(CHILD_STACK_SIZE);
if (stack == NULL)
	die_errno("malloc");

pid = clone(container_child, stack + CHILD_STACK_SIZE, flags, &c);
if (pid < 0)
	die_errno("clone");
```

* `stack + CHILD_STACK_SIZE` 是栈顶——x86-64 的栈向低地址增长，所以要传
  高地址端；
* `container_child` 是子进程执行的第一个函数，返回后子进程退出；
* `&c` 作为参数传给子进程（这就是 `void *arg`）。

注意：`stack` 在父进程里分配，父进程不能提前 `free` 它，否则子进程的栈就
没了。这里父进程会一直等到 `waitpid` 返回，所以没问题。

#### 写映射、设限额、放行

```c
if (!root_mode)
	configure_userns(pid);
configure_cgroups(pid, &c);
close(sync_pipe[1]);
```

三步顺序有讲究：

1. 先写映射（仅非 root 模式），子进程才能合法地转换身份；
2. 再设 cgroup（必须在进程还没做重活之前）；
3. 最后关闭写端——子进程从 `read` 返回 0，继续执行。

子进程自己也持有写端的一份拷贝，所以它在 `container_child` 里**先关闭自己
的写端**再读，否则它永远等不到 EOF。这个细节在 `container.c` 里讲解。

#### 等待与退出码

```c
for (;;) {
	pid_t got = waitpid(pid, &status, 0);
	if (got == pid)
		break;
	if (got < 0 && errno == EINTR)
		continue;
	if (got < 0 && errno == ECHILD) {
		child_reaped = 1;
		break;
	}
	die_errno("waitpid");
}
```

* `EINTR`：等待被信号打断，重试即可；
* `ECHILD`：子进程已经不存在（被别的机制回收）。这不是正常路径，标记后
  按失败处理；
* 其他错误：致命。

```c
cgroup_release(pid);

if (child_reaped)
	return 1;
if (WIFEXITED(status))
	return WEXITSTATUS(status);
if (WIFSIGNALED(status))
	return 128 + WTERMSIG(status);
return 1;
```

退出码约定与 shell 一致：

* 正常退出 → 直接转发容器的退出码（`WEXITSTATUS`）；
* 被信号杀死 → `128 + 信号编号`（例如 `SIGKILL` 是 137）；
* 其他情况 → 1。

这样 `./build/minictr ... ; echo $?` 得到的就是容器内进程的真实结果。

---

## 3. `src/container.c`（约 121 行）

这是子进程的世界：挂载、切根、挂 proc、起网卡、exec。

### 3.1 两个路径常量

```c
#define WORKDIR_TEMPLATE "/tmp/minictr.XXXXXX"
#define OLD_ROOT_SUBDIR ".minictr-old"
```

* `WORKDIR_TEMPLATE`：给 `mkdtemp(3)` 用的模板，六个 `X` 会被替换成随机
  字符，生成 `/tmp/minictr.Ab12Cd` 这样的**临时挂载点**。为什么不能直接用
  `rootfs` 目录？因为 `pivot_root` 要求新根必须是一个**挂载点**，而
  `rootfs` 目录本身还不是。
* `OLD_ROOT_SUBDIR`：`pivot_root` 要求提供一个“旧根放哪”的目录，必须在
  新根之下。

### 3.2 `pivot_into()`

```c
static void pivot_into(const char *workdir)
{
	char oldroot[PATH_MAX];
	snprintf(oldroot, sizeof(oldroot), "%s/%s", workdir, OLD_ROOT_SUBDIR);

	if (mkdir(oldroot, 0755) < 0 && errno != EEXIST)
		die_errno("mkdir old root");

	if (syscall(SYS_pivot_root, workdir, oldroot) < 0)
		die_errno("pivot_root");

	if (chdir("/") < 0)
		die_errno("chdir /");

	if (umount2("/" OLD_ROOT_SUBDIR, MNT_DETACH) < 0)
		die_errno("umount2 old root");

	if (rmdir("/" OLD_ROOT_SUBDIR) < 0 && errno != ENOENT)
		die_errno("rmdir old root");
}
```

逐行说明：

1. 拼出 `new_root/.minictr-old`；
2. 创建它——`put_old` 必须是一个已存在的目录；
3. **`pivot_root` 没有 glibc 包装函数**，只能通过 `syscall(SYS_pivot_root,
   new_root, put_old)` 调用；
4. `chdir("/")`：`pivot_root` 不会改变当前工作目录，如果它还指向旧根，
   之后所有相对路径都会出问题；
5. `umount2(..., MNT_DETACH)`：惰性卸载。此刻旧根还挂在新根的
   `.minictr-old` 下，这一步让它彻底消失——容器从此看不到宿主机文件系统；
6. `rmdir` 清掉空目录（在容器自己的根里，不影响宿主机）。

`SYS_pivot_root` 来自 `<sys/syscall.h>`。

### 3.3 `container_child()`

```c
int container_child(void *arg)
{
	const struct container *c = arg;
	char workdir[] = WORKDIR_TEMPLATE;
	char gate;
```

`arg` 就是 `main.c` 传进来的 `&c`。`workdir` 是**栈上的可修改数组**，
因为 `mkdtemp` 要就地改写它，所以不能写成 `char *workdir = "..."`。

#### 等待父进程放行

```c
if (sync_fd >= 0) {
	close(sync_write_fd);
	while (read(sync_fd, &gate, 1) < 0 && errno == EINTR)
		;
	close(sync_fd);
}
```

* 先关闭**自己的**写端拷贝：父进程也持有写端，而管道只有在**所有**写端
  关闭后，读端才会返回 EOF。如果子进程不关，它会一直读下去；
* `read` 返回 0（EOF）时循环结束；
* 处理 `EINTR` 重试。

#### 设置主机名

```c
if (sethostname(c->hostname, strlen(c->hostname)) < 0)
	die_errno("sethostname");
```

因为已经在新 UTS 命名空间里，改主机名只影响本命名空间，宿主机不受影响。
在旧版本内核或没有 `CLONE_NEWUTS` 时这一句会失败。

#### 让挂载传播变私有

```c
if (mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL) < 0)
	die_errno("mount MS_PRIVATE");
```

Linux 的挂载默认是 **shared** 传播：在一个挂载命名空间里做的挂载会
“回传”给所有共享同一份挂载树的命名空间。如果不改成 private，容器里挂
procfs 会顺带影响到宿主机（在 `CLONE_NEWNS` 下通常不会，但容器的嵌套挂载
场景会），而且 `pivot_root` 对传播属性也有要求。`MS_REC` 表示递归应用到
所有子挂载。

#### 绑定挂载镜像

```c
if (mkdtemp(workdir) == NULL)
	die_errno("mkdtemp");
if (mount(c->rootfs, workdir, NULL, MS_BIND, NULL) < 0)
	die_errno("bind mount rootfs");

pivot_into(workdir);
```

`MS_BIND` 的含义是“把源目录挂到目标目录上”，此时 `workdir` 成了一个真正的
挂载点，`pivot_root` 才肯接受它。

#### 重建 /proc

```c
if (mkdir("/proc", 0755) < 0 && errno != EEXIST)
	die_errno("mkdir /proc");
if (mount("proc", "/proc", "proc", 0, NULL) < 0)
	die_errno("mount proc");
```

这一步必须在 `pivot_root` **之后**：此时根目录已经是镜像，`/proc` 是镜像
里的空目录，挂上新的 procfs 后，`/proc/self` 等路径反映的是新的 PID 命名
空间。如果沿用宿主机挂载的 procfs，容器会看到宿主机所有进程，隔离就漏了。

#### 起网卡与 exec

```c
net_setup_loopback();

execv(c->argv[0], c->argv);
die_errno(c->argv[0]);
return 1;
```

`execv` 成功则永不返回——进程映像被目标程序替换，成为容器里的 PID 1。
失败则打印错误并退出。

---

## 4. `src/netns.c`（约 78 行）

新网络命名空间里只有一个 `lo`，而且默认是 DOWN 状态。

### 4.1 为什么不用 `ip link set lo up`

因为容器镜像里可能根本没有 `ip` 命令。运行时本身也不该依赖 iproute2。
内核提供的 `NETLINK_ROUTE` 协议足以完成这个操作。

### 4.2 请求结构

```c
struct {
	struct nlmsghdr nlh;
	struct ifinfomsg ifi;
} req;
```

* `struct nlmsghdr`：netlink 消息通用头（长度、类型、标志、序号）；
* `struct ifinfomsg`：链路层消息体，包含接口索引和 flags。

```c
ifindex = (int)if_nametoindex("lo");
if (ifindex == 0)
	return;
```

`if_nametoindex` 把接口名转成内核索引号。返回 0 表示没有这个接口，直接
返回——演示程序不必为此失败。

```c
req.nlh.nlmsg_len = NLMSG_LENGTH(sizeof(struct ifinfomsg));
req.nlh.nlmsg_type = RTM_NEWLINK;
req.nlh.nlmsg_flags = NLM_F_REQUEST | NLM_F_ACK;
```

* `RTM_NEWLINK`：新增或修改一个链路；
* `NLM_F_REQUEST`：这是一条请求；
* `NLM_F_ACK`：请内核回一个确认，这样错误能被感知。

```c
req.ifi.ifi_index = ifindex;
req.ifi.ifi_change = IFF_UP;
req.ifi.ifi_flags = IFF_UP;
```

这是 netlink 的“掩码 + 值”写法：`ifi_change` 说明要改哪一位，`ifi_flags`
说明改成什么。结果是“只把 IFF_UP 打开”，其余标志（如 LOOPBACK、RUNNING）
保持不变。

### 4.3 发送与接收

```c
if (sendto(fd, &req, req.nlh.nlmsg_len, 0, (struct sockaddr *)&addr,
	   sizeof(addr)) < 0)
	die_errno("netlink sendto");
```

发送请求。`sockaddr_nl` 的 `nl_family` 为 `AF_NETLINK` 时，目的地址为 0
表示“内核”。

```c
n = recvmsg(fd, &msg, 0);
close(fd);
if (n < 0)
	die_errno("netlink recvmsg");
```

读取 ACK。这里只检查“收到了”和“没有出错”。严谨的实现还会解析
`NLMSG_ERROR` 里的错误码，但演示程序到此足够。

---

## 5. `src/cgroup.c`（约 110 行）

cgroup v2 用**文件系统**表达资源限制：目录是组，文件是限制。

### 5.1 全局路径

```c
static char cgroup_path[128];
```

创建出来的 cgroup 路径（例如
`/sys/fs/cgroup/minictr.12345`）需要被 `cgroup_release` 复用，所以存成
文件级静态变量。这带来一个限制：同一进程不能并发管理多个 cgroup——对
单进程运行时来说没有问题。

### 5.2 `write_file()`

```c
static int write_file(const char *path, const char *value)
{
	int fd = open(path, O_WRONLY);
	if (fd < 0)
		return -1;
	if (write(fd, value, (size_t)strlen(value)) != len) {
		close(fd);
		return -1;
	}
	close(fd);
	return 0;
}
```

用 `write` 而不是 `printf`：cgroup 的伪文件要求**一次写入完整的值**，
不能分段写，否则内核会报 `EINVAL`。

### 5.3 `cgroup_limit()`

```c
snprintf(cgroup_path, sizeof(cgroup_path), "%s/%s.%d",
	 CGROUP_MOUNT, CGROUP_NAME, (int)pid);
```

路径里带上 PID，避免多次运行互相覆盖。

```c
if (mkdir(cgroup_path, 0755) < 0) {
	fprintf(stderr, "minictr: note: cgroup v2 not writable (%s); limits skipped\n",
		strerror(errno));
	cgroup_path[0] = '\0';
	return -1;
}
```

**失败不致命**：普通用户默认无法在 `/sys/fs/cgroup` 下创建目录，这不该
阻止容器启动。把 `cgroup_path[0]` 置为空串，`cgroup_release` 就知道
“什么都没创建”。

```c
if (c->mem_mb > 0) {
	snprintf(buf, sizeof(buf), "%d", c->mem_mb * 1024 * 1024);
	snprintf(path, sizeof(path), "%s/memory.max", cgroup_path);
	write_file(path, buf);
}
```

`memory.max` 的单位是字节，所以 MiB 要乘 `1024*1024`。

```c
if (c->pids > 0) {
	snprintf(path, sizeof(path), "%s/pids.max", cgroup_path);
	write_file(path, buf);
}
```

`pids.max` 限制**这个 cgroup 里**的进程/线程总数。

```c
if (c->cpu_pct > 0) {
	snprintf(buf, sizeof(buf), "%d 100000", c->cpu_pct * 1000);
	snprintf(path, sizeof(path), "%s/cpu.max", cgroup_path);
	write_file(path, buf);
}
```

`cpu.max` 的格式是 `配额 周期`，周期固定 100000 微秒（= 100 ms）。
50% 的 CPU 就是每 100 ms 给 50 ms 配额，即 `50000 100000`。

```c
snprintf(path, sizeof(path), "%s/cgroup.procs", cgroup_path);
snprintf(buf, sizeof(buf), "%d", (int)pid);
write_file(path, buf);
```

**最后一步才把进程放进去**：如果先放进程再设限额，中间那一小段时间容器是
不受限制的。写入 `cgroup.procs` 时，进程会被“搬”进这个组，之后它创建的
子进程也自动属于该组。

### 5.4 `cgroup_release()`

```c
if (cgroup_path[0] == '\0')
	return;

for (int i = 0; i < 50; i++) {
	if (rmdir(cgroup_path) == 0)
		return;
	if (errno != EBUSY && errno != ENOTEMPTY)
		return;
	usleep(10 * 1000);
}
```

容器退出后回收目录。进程刚死时 cgroup 可能还没完全清空（内核异步回收），
`rmdir` 会返回 `EBUSY`。重试最多 50 次、每次 10 ms，总计最多半秒。

---

## 6. `src/image.c`

镜像。这个文件完全不碰命名空间——轮到它时，问题只是“把这个引用变成一个目录”。

```c
static const struct image_def {
	const char *name;
	const char *version;
	enum image_kind kind;
	const char *sha256;
	const char *probe;
} images[] = {
	{"alpine", "3.25.0", KIND_ALPINE, "<摘要>", "/bin/busybox"},
	{"ubuntu", "24.04.5", KIND_UBUNTU, "<摘要>", "/bin/bash"},
};
```

每个受支持的版本一行，并带上钉死的摘要。不在表里的引用会被**拒绝**，而不是
未经校验地下载：根文件系统是整个程序里最敏感的东西。`probe` 是那个“文件存在
就说明这棵树可用”的标记。

```c
static void path_printf(char *out, size_t outlen, const char *fmt, ...)
{
	va_list ap;
	int n;

	va_start(ap, fmt);
	n = vsnprintf(out, outlen, fmt, ap);
	va_end(ap);
	if (n < 0 || (size_t)n >= outlen)
		die("image cache path too long");
}
```

`snprintf` 的薄封装，把截断视为致命错误。用 `PATH_MAX` 做基底再拼后缀，正是
最容易发生静默截断的地方，而截断后的路径会指向错误的目录。

```c
static int run_program(char *const argv[])
{
	pid_t pid = fork();
	if (pid == 0) {
		execvp(argv[0], argv);
		_exit(127);   /* shell 约定：命令不存在 */
	}
	...
}
```

`curl`/`wget`/`tar` 都只是普通进程，`execvp` 会搜索 `PATH`，因此用的是用户
自己装的那份工具。退出码 127 是子进程表达“这个程序不存在”的方式，调用方据此
区分“工具缺失”和“工具执行失败”。

```c
static int arch_for(enum image_kind kind, const char *uname_arch, ...)
{
	if (strcmp(uname_arch, "x86_64") == 0) {
		snprintf(out, outlen, "%s",
			 kind == KIND_ALPINE ? "x86_64" : "amd64");
		return 0;
	}
	...
}
```

`uname -m` 说的是 `x86_64`，但 Ubuntu 管它叫 `amd64`，Alpine 沿用 `x86_64`；
arm 则是 `aarch64` 与 `arm64`。在这里翻译一次，其它函数就不必关心这种琐碎
差异。同一个函数也顺便判断宿主机架构是否受支持。

```c
static const struct image_def *find_def(const char *name, const char *version,
					const char **supported)
```

查表；查不到时构造 `"alpine:3.25.0, ubuntu:24.04.5"`，让报错直接告诉用户
**有哪些可用**，而不是让人猜。

```c
static void build_url(const struct image_def *def, ...)
{
	branch_of(version, branch, sizeof(branch));
	switch (def->kind) {
	case KIND_ALPINE: snprintf(out, outlen, ALPINE_MIRROR, ...); break;
	case KIND_UBUNTU: snprintf(out, outlen, UBUNTU_MIRROR, ...); break;
	}
}
```

两个项目的发布目录结构不同——Alpine 按分支嵌套、版本号出现两次，Ubuntu 全都
放在 `releases/<主次版本>/release/` 下——所以 URL 布局属于“镜像种类”的属性，
不该硬套成一个通用模板。

```c
static void download(const char *url, const char *dest)
{
	rc = run_program(curl);
	if (rc == 0) return;
	if (rc != 127) die("download failed (curl)");
	rc = run_program(wget);
	if (rc == 127) die("neither curl nor wget is installed ...");
	...
}
```

先试 `curl`，失败回退 `wget`；两个都没有时明确说清缺什么——这是整个程序唯一
的外部依赖。

```c
	if (strcmp(digest, expected) != 0) {
		unlink(file);
		die("refusing to use a corrupted image");
	}
```

校验和不匹配的归档立即删除，于是重试会重新下载，而不是永远卡在被污染的缓存
项上。摘要来自 `sha256sum`，没有时用 `shasum -a 256`。

```c
	run_program(geteuid() == 0 ? root_tar : user_tar);
```

归档里有设备节点和 setuid 程序。只有 root 能重建它们；普通用户解包时 `tar`
会对这些条目报错并继续，对演示来说完全够用。

```c
static void extract_into(const char *archive, const char *dir)
{
	path_printf(staging, sizeof(staging), "%s.tmp.%d", dir, (int)getpid());
	if (unpack(archive, staging) < 0) die("image extraction failed");
	if (rename(staging, dir) < 0) die_errno("rename image into place");
}
```

解包先在暂存目录进行，成功后整体改名，因此中途失败绝不会留下一个“之后看起来
像有效缓存”的目录。同一个函数同时服务于下载的镜像和自定义归档。

```c
static char *custom_archive(const char *archive)
{
	file_digest(archive, digest, sizeof(digest));
	if (digest[0] != '\0')
		snprintf(key, sizeof(key), "%.16s", digest);
	else {
		stat(archive, &st);
		snprintf(key, sizeof(key), "m%lx", (unsigned long)st.st_mtime);
	}
	path_printf(dir, sizeof(dir), "%s/custom-%s", root, key);
	if (stat(dir, &st) == 0)
		return strdup(dir);
	...
}
```

自定义归档以**内容摘要**为键缓存，同一个 tar 包永远对应同一项，不同的包不会
互相覆盖。没有 sha256 工具时退化为修改时间——弱一些，但对缓存足够稳定，也
绝不会被误认为“已校验的镜像”。

```c
	if (stat(ref, &st) == 0) {
		if (S_ISDIR(st.st_mode))
			return strdup(ref);
		if (S_ISREG(st.st_mode))
			return custom_archive(ref);
	}
```

分派依据是引用**实际上是什么**，而不是它长什么样：已存在的目录原地使用，
已存在的文件当作归档，其余才按内置镜像解析。`--image ./my-rootfs/` 与
`--image ./my-rootfs.tar.gz` 因此都不需要额外开关。

```c
	if (stat(dir, &st) == 0)
		return strdup(dir);      /* 命中缓存，不联网 */

	if (stat(archive, &st) != 0) {
		path_printf(part, sizeof(part), "%s.part", archive);
		download(url, part);
		rename(part, archive);
	}
	verify(archive, def->sha256);
	extract_into(archive, dir);
```

首次使用的完整路径：命中缓存 → 下载到 `.part` 再改名（半截文件绝不能看起来
完整）→ 校验 → 解包。之后还要检查 probe 文件，因为 `tar` 成功退出并不等于
得到可用的用户态。

```c
void image_list(void)
{
	...
	if (ent->d_name[0] == '.' ||
	    strstr(ent->d_name, ".tgz") || strstr(ent->d_name, ".part") ||
	    strstr(ent->d_name, ".tmp."))
		continue;
	printf("%s\n", ent->d_name);
}
```

`minictr images` 就是一次目录列举，把内部中间文件过滤掉，从不联网。

---

## 7. `src/init.c`（约 110 行）

这是容器里的 PID 1，也就是 `rootfs/init`。它不属于运行时，而属于“镜像”。

### 6.1 为什么需要专门写一个 init

容器里的第一个进程有特殊职责：**它活着，容器就活着**。它退出，整个
PID 命名空间就被销毁（内核会杀掉里面所有进程）。所以一个“能干净退出、
能回收孤儿进程”的 init 是有意义的。

### 6.2 读取 `/proc` 字段

```c
static void status_field(const char *name, char *buf, size_t len)
{
	FILE *f = fopen("/proc/self/status", "r");
	...
	while (fgets(line, sizeof(line), f) != NULL) {
		if (strncmp(line, name, n) == 0) {
			snprintf(buf, len, "%s", line + n);
			buf[strcspn(buf, "\n")] = '\0';
			break;
		}
	}
}
```

从 `/proc/self/status` 里取出以某个名字开头的行，去掉换行。用
`strcspn` 定位换行符是最简单的做法。

### 6.3 打印隔离证据

```c
printf("PID            : %d\n", (int)getpid());
printf("hostname       : %s\n", host);
printf("uid/gid        : %d/%d\n", (int)getuid(), (int)getgid());
```

如果没进命名空间，这三个值会显示宿主机的真实值；在容器里它们分别是
1、`--hostname` 指定的名字、`0/0`。

```c
status_field("NSpid:", line, sizeof(line));
char *last = strrchr(line, '\t');
printf("NSpid          :%s\n", line);
printf("PID == 1       : %s\n",
       (last && atoi(last + 1) == 1) ? "yes" : "no");
```

`NSpid` 字段列出进程在每个命名空间层级里的 PID，外层在前、内层在后，
用制表符分隔。只有一层 PID 命名空间时是 `宿主机PID<TAB>1`。取最后一个
制表符后面的数字，就得到“在当前命名空间里的 PID”。

```c
printf("host /home     : %s\n",
       access("/home", F_OK) == 0 ? "VISIBLE (bad)" : "not visible (good)");
```

`access(2)` 检查文件是否存在。`pivot_root` 成功、旧根被卸载后，
宿主机上的 `/home`、`/etc/passwd` 都不该再可见。

```c
struct ifreq ifr;
int fd = socket(AF_INET, SOCK_DGRAM, 0);
memset(&ifr, 0, sizeof(ifr));
snprintf(ifr.ifr_name, sizeof(ifr.ifr_name), "lo");
if (fd >= 0 && ioctl(fd, SIOCGIFFLAGS, &ifr) == 0)
	printf("loopback       : %s\n", (ifr.ifr_flags & IFF_UP) ? "UP" : "DOWN");
```

通过 `SIOCGIFFLAGS` 读取接口 flags，验证 `netns.c` 的 netlink 操作确实
生效了。这一句是“端到端验证”：运行时做的事，被容器内的程序独立确认。

### 6.4 返回退出码

```c
if (argc > 1)
	exit_code = atoi(argv[1]);

printf("exiting with   : %d\n", exit_code);
return exit_code;
```

`/init 7` 会以 7 退出。这个值会依次经过：

```
init.c 的 return
  → PID 1 退出
  → 父进程 waitpid 收到 status
  → main.c 的 WEXITSTATUS
  → minictr 的 return
  → 你的 shell 的 $?
```

这正是“容器退出码能被宿主感知”的完整链路。

---

## 8. 一次运行的完整时序

```
宿主 shell          minictr(父)               clone 出的子进程(容器 PID 1)
    │                    │                              │
    │  ./minictr run ... │                              │
    │───────────────────>│                              │
    │                    │ parse_args()                 │
    │                    │ pipe()                       │
    │                    │ clone(...) ─────────────────>│ 阻塞读管道
    │                    │                              │
    │                    │ 写 uid_map / setgroups /     │
    │                    │ gid_map（仅非 root）         │
    │                    │ cgroup_limit()               │
    │                    │ close(管道写端) ────────────>│ 读到 EOF，放行
    │                    │                              │ sethostname()
    │                    │                              │ mount(MS_PRIVATE)
    │                    │                              │ bind mount rootfs
    │                    │                              │ pivot_root()
    │                    │                              │ mount("proc")
    │                    │                              │ ioctl/netlink lo up
    │                    │                              │ execv("/init")
    │                    │                              │
    │                    │ waitpid()                    │ exit(7)
    │                    │<─────────────────────────────│
    │   exit 7           │ 转发 WEXITSTATUS             │
    │<───────────────────│                              │
```

---

## 9. 与真实容器运行时的差距

| 能力 | minictr | Docker / runc |
| --- | --- | --- |
| 命名空间隔离 | 6 类 | 8 类（多 cgroup、time） |
| 根文件系统 | 宿主目录 + pivot_root | overlayfs 分层镜像 |
| 用户身份 | uid/gid 映射（root 模式下跳过） | 同样的映射 + 辅助组、capabilities |
| 安全 | 无 | seccomp、AppArmor/SELinux、能力位裁剪 |
| 网络 | 仅 lo | veth + bridge + NAT + 端口映射 |
| 资源 | cgroup v2 三项 | 完整 cgroup 控制 |
| 镜像分发 | 无 | registry、内容寻址、签名 |

看懂这张表，也就知道了“真正的容器引擎”还需要补哪些东西。

---

## 10. 辅助脚本

C 代码之外，仓库里还有三个 shell 脚本，各司其职。

### `scripts/check.sh`：迷你镜像自检

```sh
"$RUNTIME" run --rootfs "$ROOTFS" -- /init 7 >/dev/null || code=$?
[ "$code" = 7 ] || { echo "FAIL: expected 7, got $code"; exit 1; }
```

用 `|| code=$?` 捕获非零退出码（`set -e` 下直接比较会中止脚本）。其余四项
分别断言 PID 1、主机名隔离、宿主 `/home` 不可见、loopback 为 UP。

### `scripts/check-image.sh`：真实镜像自检

```sh
RUNTIME="$1"
REF="${2:-alpine:3.25.0}"
RELEASE_FILE="${3:-}"
"$RUNTIME" pull "$REF" >/dev/null
```

同一个脚本驱动所有发行版，第三个参数指定要读的 release 文件。
`make alpine-check` 与 `make ubuntu-check` 的差别只在这里。

```sh
out=$(run run --image "$REF" --hostname minictr -- /bin/sh -c 'echo $$')
[ "$out" = 1 ] || { echo "FAIL: expected PID 1, got '$out'"; exit 1; }
```

`$$` 是 shell 自己的 PID。内建命令不会 exec，所以打印出来就是容器的 PID 1；
而读**子进程**的 `/proc/self/status` 得到的是下一个 PID，早先版本的检查因此
在 Ubuntu 上误报失败。

```sh
marker="/tmp/minictr-host-marker.$$"
: > "$marker"
out=$(run run --image "$REF" -- /bin/sh -c "[ -e $marker ] && echo visible || echo hidden")
```

在宿主机上创建一个必须“从容器内看不见”的文件，以此证明宿主根目录真的消失了，
又不依赖任何发行版特有的路径。

优先以管理员身份运行，因为只有 root 模式下容器内的 `mknod`、setuid 才真正
可用；拿不到则回退到非特权模式，测试依然成立。

### `scripts/make-release.sh`：打包

```sh
VERSION="${VERSION#v}"
NAME="minictr-${VERSION}-x86_64"
```

把 tag 名（`v0.1.0`）去掉前导 `v`，组成产物名。产物包含运行时、迷你镜像、
文档和自动生成的 `QUICKSTART.md`，最后输出 `.sha256` 校验文件。

### Makefile 目标

| 目标 | 作用 |
| --- | --- |
| `make` | 编译运行时与静态 init |
| `make rootfs` | 把 init 装进 `rootfs/` |
| `make demo` / `make check` | 迷你镜像运行与自检 |
| `make alpine` / `make ubuntu` | `minictr pull <引用>` 到缓存 |
| `make alpine-demo` / `make alpine-check` | Alpine 运行与自检 |
| `make ubuntu-demo` / `make ubuntu-check` | Ubuntu 运行与自检 |
| `make image-check` | 两个发行版都跑 |
| `make release` | 生成 `dist/` 下的发布包 |

---

## 11. CI 为什么会红，以及怎么修

第一次推送后 GitHub Actions 失败了：

```
minictr: sethostname: Operation not permitted
FAIL: expected 7, got 1
```

排查过程值得记录：

1. 在 runner 上打印环境，发现
   `kernel.apparmor_restrict_unprivileged_userns = 1`；
2. 逐个测试 `unshare` 的每种命名空间，全部报
   `write failed /proc/self/uid_map: Operation not permitted`；
3. 结论：**托管 runner 不允许非特权 user namespace**，与本地 WSL2 不同；
4. 但检查发现 runner 有免密的管理员权限。

所以修复分两步：

* **实现 root 模式**：检测到 `geteuid() == 0` 时不请求 `CLONE_NEWUSER`，
  也不写映射，子进程直接继承完整 capability；
* **CI 用管理员身份跑测试**，并通过 `--preserve-env=PATH` 让 `cc` 仍在 PATH
  里。

这样一来同一个二进制在两种环境下都能工作，CI 也真的在跑容器而不是跳过。
