# Reading `minictr` line by line

A walkthrough of every C file in this repository, in file and line order, for
readers who know C but have never written a container runtime.

> Suggested order: `minictr.h` → `main.c` → `container.c` → `netns.c` →
> `cgroup.c` → `init.c`. The first five files are the runtime; `init.c` is the
> first process *inside* the image.

---

## 0. The idea in one paragraph

Everything a process can see — PIDs, the hostname, the mount table, network
interfaces, IPC objects — is decided by the **namespaces** it belongs to. Give a
process a fresh set of namespaces and it sees a different world; give it a
private root directory and it has its own "system". `minictr` does exactly
those two things, using system calls only:

```
clone(2) with CLONE_NEWUSER|CLONE_NEWPID|CLONE_NEWNS|CLONE_NEWUTS|CLONE_NEWIPC|CLONE_NEWNET
    → the child looks like root, is PID 1, has its own mounts/hostname/IPC/net
pivot_root(2)
    → the image directory becomes "/", the host root disappears
```

---

## 1. `src/minictr.h`

### Guard and includes

```c
#ifndef MINICTR_H
#define MINICTR_H
#include <sys/types.h>
```

The usual include guard; `sys/types.h` provides `pid_t` used in prototypes.

### Error helpers

```c
void die(const char *msg);
void die_errno(const char *msg);
```

Two fatal-error exits, implemented in `main.c`: one prints a message, the other
also translates `errno` with `strerror`.

### Child stack

```c
#define CHILD_STACK_SIZE (1024 * 1024)
```

`clone(2)` does not copy the parent's stack the way `fork(2)` does. When you use
the "function pointer + stack" form of `clone`, you must supply the stack, and it
must stay alive for as long as the child runs. 1 MiB is plenty here.

### The run description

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

One instance is filled in by `main()`, then passed to the child through
`clone`'s argument — so parent and child see the same configuration.

### The synchronisation pipe

```c
extern int sync_fd;
extern int sync_write_fd;
```

The parent must finish writing `/proc/<pid>/uid_map` before the child may mount
anything. A pipe carries that ordering: the parent holds the write end and
closes it when done, the child blocks on the read end until EOF. Two globals
(rather than extra parameters) keep `container_child` to the single `void *`
argument the kernel gives it.

### Exported functions

```c
void net_setup_loopback(void);
int  cgroup_limit(pid_t pid, const struct container *c);
void cgroup_release(pid_t pid);
int  container_child(void *arg);
```

The entire interface of the runtime. Everything else is `static`.

---

## 2. `src/main.c`

The parent: parse arguments, create namespaces, write mappings, wait, forward
the exit status.

### 2.1 Feature flags

```c
#define _GNU_SOURCE
```

Must come before any `#include`. It exposes `clone` and the `CLONE_NEW*`
constants from glibc.

### 2.2 Fatal exits

```c
void die(const char *msg)       { fprintf(stderr, "minictr: %s\n", msg); exit(1); }
void die_errno(const char *msg) { fprintf(stderr, "minictr: %s: %s\n", msg, strerror(errno)); exit(1); }
```

For a command line tool, exiting immediately is the right behaviour: the caller
only needs success, failure, and a readable reason.

### 2.3 `drop_setgroups_permission()`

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

Unprivileged user namespaces have two gates: the
`kernel.unprivileged_userns_clone` sysctl and a per-process `setgroups` policy.
The latter makes the kernel reject `setgroups(2)`, which in turn blocks writing
`gid_map`. Writing `deny` opts out of that path. Older kernels have no such
file, so a failed open is ignored.

### 2.4 `configure_cgroups()`

```c
static void configure_cgroups(pid_t pid, const struct container *c)
{
	if (c->mem_mb == 0 && c->pids == 0 && c->cpu_pct == 0)
		return;
	cgroup_limit(pid, c);
}
```

Skips cgroup creation entirely when no limit was requested.

### 2.5 `write_plain()` and `write_map()`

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

`/proc/<pid>/setgroups` takes a fixed string, so no formatting is needed.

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

`uid_map` and `gid_map` take three columns: `inside-id outside-id count`.
Writing `0 1000 1` means "UID 0 inside is UID 1000 on the host, one ID".
After that, `getuid()` inside returns 0 while the kernel's permission checks
still use the host UID — root that is not root.

`fwrite` rather than `fprintf` so a short write is detectable.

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

The order matters and cannot be changed:

1. `uid_map` can be written first and independently;
2. `setgroups=deny` must be written before `gid_map`, otherwise the kernel
   answers `EPERM`;
3. `gid_map` last.

Skip step 2 and the container keeps GID 65534 (`nogroup`), which also breaks
file ownership inside the image.

### 2.7 `usage()` and `parse_args()`

```c
static void usage(void)
{
	fprintf(stderr, "usage: minictr run --rootfs DIR [options] -- CMD [ARG...]\n" ...);
	exit(2);
}
```

Exit code 2 for usage errors, 1 for runtime failures, matching common CLI
convention.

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

Notes:

* the `memset` makes every integer limit 0 (unlimited);
* parsing starts at `argv[2]` because `argv[1]` is the `run` subcommand;
* everything after `--` is handed to the container untouched, so the inner
  command may itself use options that start with `--`;
* `c->argv` points straight into the process's own argument vector, so it can
  go to `execv` without copying.

### 2.8 `main()`

```c
struct container c;
char *stack;
int flags;
int status;
int sync_pipe[2];
pid_t pid = -1;
int child_reaped = 0;
```

`pid = -1` and `child_reaped = 0` are defensive initialisers so the error paths
never read uninitialised memory.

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

/* A named image is resolved (and cached) before anything is cloned. */
if (c.image != NULL)
	c.rootfs = image_resolve(c.image);

drop_setgroups_permission();
```

Two subcommands: `pull` only fills the cache and prints the directory, while
`run` accepts either `--rootfs` or `--image`. Resolving the image **before**
`clone` keeps the namespace code unaware of where the root came from — by the
time `container_child` runs, `c->rootfs` is always a plain path.

`parse_args` rejects giving both, since it is never clear which one should win.

#### Choosing namespaces

```c
flags = SIGCHLD | CLONE_NEWPID | CLONE_NEWNS | CLONE_NEWUTS |
	CLONE_NEWIPC | CLONE_NEWNET;
root_mode = (geteuid() == 0);
if (!root_mode)
	flags |= CLONE_NEWUSER;
```

| Flag | Namespace | Effect |
| --- | --- | --- |
| `SIGCHLD` | (not a namespace) | make the child waitable after it exits |
| `CLONE_NEWUSER` | user | independent UID/GID mapping (non-root only) |
| `CLONE_NEWPID` | PID | the child becomes PID 1 |
| `CLONE_NEWNS` | mount | independent mount table |
| `CLONE_NEWUTS` | UTS | independent hostname/domain name |
| `CLONE_NEWIPC` | IPC | independent System V IPC |
| `CLONE_NEWNET` | network | independent interfaces and routes |

**Why is `SIGCHLD` required?** The low byte of `clone`'s flags is "which signal
to deliver to the parent on exit". With 0 the kernel considers nobody will wait
for the child and reaps it automatically, so `waitpid(2)` can only return
`ECHILD` and the exit status is lost. This was a real bug hit while building
this demo.

**Why is `CLONE_NEWUSER` conditional?** Without root it is essential: a mount
namespace created alone belongs to the host's user namespace, and an
unprivileged process inside it may not mount procfs (`EPERM`). Requesting both
together makes the new mount namespace owned by the new user namespace.

As root the trade-off flips: there is no UID to map, and skipping the user
namespace leaves the child with the full capability set. That is what a real
distribution image needs — `mknod` for device nodes, setuid binaries, correct
file owners. It is also why CI runs the Alpine test through `sudo`.

#### The synchronisation pipe

```c
if (pipe(sync_pipe) < 0)
	die_errno("pipe");
sync_fd = sync_pipe[0];
sync_write_fd = sync_pipe[1];
```

`clone` returns with the child already runnable. If the child raced ahead it
would still be the unmapped host user and every mount would fail. So the child
blocks on the read end until the parent, having written the maps, closes the
write end.

#### Stack and clone

```c
stack = malloc(CHILD_STACK_SIZE);
if (stack == NULL)
	die_errno("malloc");

pid = clone(container_child, stack + CHILD_STACK_SIZE, flags, &c);
if (pid < 0)
	die_errno("clone");
```

* the stack grows downwards on x86-64, so the *top* address is the end of the
  block;
* `container_child` is the first function the child runs; if it returns, the
  child exits;
* `&c` becomes its `void *arg`.

The stack must not be freed while the child may still use it; here the parent
waits for the child, so it never is.

#### Map, limit, release

```c
if (!root_mode)
	configure_userns(pid);
configure_cgroups(pid, &c);
close(sync_pipe[1]);
```

The order matters: mapping first (only outside root mode, so the child may
become UID 0), limits second (while it has done no real work), release last.

The child also holds a copy of the write end, so it must close its own copy
before reading — otherwise the pipe never reaches EOF. That is handled in
`container.c`.

#### Waiting and the exit status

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

* `EINTR`: interrupted by a signal, just retry;
* `ECHILD`: the child is already gone; not a normal path, recorded and treated
  as failure;
* anything else is fatal.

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

Shell-compatible exit codes: the container's own code, or `128 + signal`.

---

## 3. `src/container.c`

The child: mount, pivot, mount proc, start networking, exec.

### 3.1 Two paths

```c
#define WORKDIR_TEMPLATE "/tmp/minictr.XXXXXX"
#define OLD_ROOT_SUBDIR ".minictr-old"
```

`pivot_root(2)` requires `new_root` to be a **mount point**, and the image
directory is not one yet, so it is bind-mounted onto a throwaway directory
created from this template. `put_old` must be a directory below `new_root`,
hence the second constant.

### 3.2 `pivot_into()`

```c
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
```

* glibc has no wrapper for `pivot_root`, hence `syscall(SYS_pivot_root, ...)`;
* `chdir("/")` because `pivot_root` does not touch the working directory, and a
  stale one would make every relative path resolve against the old root;
* `MNT_DETACH` lazily unmounts the old root that now sits at
  `/.minictr-old` — after this, no host filesystem is reachable at all;
* `rmdir` removes the now empty directory inside the container's own root.

### 3.3 `container_child()`

```c
const struct container *c = arg;
char workdir[] = WORKDIR_TEMPLATE;
char gate;
```

`workdir` must be a mutable array because `mkdtemp` rewrites it in place.

#### Waiting for the parent

```c
if (sync_fd >= 0) {
	close(sync_write_fd);
	while (read(sync_fd, &gate, 1) < 0 && errno == EINTR)
		;
	close(sync_fd);
}
```

Close our own copy of the write end first, then block until the read returns 0
(EOF), which happens when the parent closes its end.

#### Hostname

```c
if (sethostname(c->hostname, strlen(c->hostname)) < 0)
	die_errno("sethostname");
```

Inside the new UTS namespace this only affects the container.

#### Private mount propagation

```c
if (mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL) < 0)
	die_errno("mount MS_PRIVATE");
```

Linux mounts are *shared* by default, which can forward new mounts to other
namespaces. `MS_REC` applies the change recursively to every submount.

#### Bind mount the image

```c
if (mkdtemp(workdir) == NULL)
	die_errno("mkdtemp");
if (mount(c->rootfs, workdir, NULL, MS_BIND, NULL) < 0)
	die_errno("bind mount rootfs");

pivot_into(workdir);
```

`MS_BIND` makes `workdir` a real mount point, which is what `pivot_root`
demands.

#### Rebuild `/proc`

```c
if (mkdir("/proc", 0755) < 0 && errno != EEXIST)
	die_errno("mkdir /proc");
if (mount("proc", "/proc", "proc", 0, NULL) < 0)
	die_errno("mount proc");
```

This must happen *after* the pivot: the host's `/proc` describes the host PID
namespace. A fresh procfs describes the new one, where this process is PID 1.

#### Network and exec

```c
net_setup_loopback();

execv(c->argv[0], c->argv);
die_errno(c->argv[0]);
return 1;
```

`execv` never returns on success — the process image is replaced by the
requested program, which becomes PID 1.

---

## 4. `src/netns.c`

A new network namespace contains exactly one interface, `lo`, and it starts
DOWN. Programs that talk to 127.0.0.1 fail until `IFF_UP` is set. Rather than
depend on iproute2 inside the image, the runtime speaks netlink itself.

```c
struct {
	struct nlmsghdr nlh;
	struct ifinfomsg ifi;
} req;
```

A netlink request is a generic header plus a per-family body.

```c
ifindex = (int)if_nametoindex("lo");
if (ifindex == 0)
	return;
```

Name to index; 0 means the interface does not exist, which is not fatal here.

```c
req.nlh.nlmsg_len = NLMSG_LENGTH(sizeof(struct ifinfomsg));
req.nlh.nlmsg_type = RTM_NEWLINK;
req.nlh.nlmsg_flags = NLM_F_REQUEST | NLM_F_ACK;
req.nlh.nlmsg_seq = 1;
req.ifi.ifi_family = AF_UNSPEC;
req.ifi.ifi_index = ifindex;
req.ifi.ifi_change = IFF_UP;
req.ifi.ifi_flags = IFF_UP;
```

`RTM_NEWLINK` creates or modifies a link. `ifi_change` is the mask of bits to
modify (only `IFF_UP`) and `ifi_flags` holds the desired values, so every other
flag is preserved. `NLM_F_ACK` asks the kernel for a confirmation so errors are
not silently lost.

```c
if (sendto(fd, &req, req.nlh.nlmsg_len, 0, (struct sockaddr *)&addr,
	   sizeof(addr)) < 0)
	die_errno("netlink sendto");
```

`nl_family = AF_NETLINK` with a zero address means "the kernel".

```c
n = recvmsg(fd, &msg, 0);
close(fd);
if (n < 0)
	die_errno("netlink recvmsg");
```

Read the ACK. A production implementation would parse `NLMSG_ERROR`; checking
"something came back without error" is enough for a demo.

---

## 5. `src/cgroup.c`

cgroup v2 expresses limits as a filesystem: directories are groups, files are
limits.

```c
static char cgroup_path[128];
```

The created path is reused by `cgroup_release`. Being a single static means one
runtime instance manages one cgroup at a time, which suits this tool.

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

`write` rather than `printf`: cgroup pseudo-files require the value in a single
write, otherwise the kernel answers `EINVAL`.

```c
snprintf(cgroup_path, sizeof(cgroup_path), "%s/%s.%d",
	 CGROUP_MOUNT, CGROUP_NAME, (int)pid);
```

Including the PID keeps concurrent runs from colliding.

```c
if (mkdir(cgroup_path, 0755) < 0) {
	fprintf(stderr, "minictr: note: cgroup v2 not writable (%s); limits skipped\n",
		strerror(errno));
	cgroup_path[0] = '\0';
	return -1;
}
```

Failure is not fatal: an unprivileged user normally cannot create directories in
`/sys/fs/cgroup`, and isolation still works. Clearing the path tells
`cgroup_release` that nothing was created.

```c
snprintf(buf, sizeof(buf), "%d", c->mem_mb * 1024 * 1024);
snprintf(path, sizeof(path), "%s/memory.max", cgroup_path);
```

`memory.max` is in bytes.

```c
snprintf(buf, sizeof(buf), "%d 100000", c->cpu_pct * 1000);
snprintf(path, sizeof(path), "%s/cpu.max", cgroup_path);
```

`cpu.max` is `quota period`; the period is fixed at 100000 µs (100 ms), so 50%
of one core is `50000 100000`.

```c
snprintf(path, sizeof(path), "%s/cgroup.procs", cgroup_path);
snprintf(buf, sizeof(buf), "%d", (int)pid);
write_file(path, buf);
```

Only now is the process moved into the group: writing `cgroup.procs` puts it —
and every future child — under those limits.

```c
for (int i = 0; i < 50; i++) {
	if (rmdir(cgroup_path) == 0)
		return;
	if (errno != EBUSY && errno != ENOTEMPTY)
		return;
	usleep(10 * 1000);
}
```

After the container exits, the kernel may need a moment to drain the group, so
`rmdir` can return `EBUSY`; retry for up to half a second.

---

## 6. `src/image.c`

Images. This file never touches namespaces — by the time it runs, the problem is
simply "turn this reference into a directory".

```c
static const struct image_def {
	const char *name;
	const char *version;
	enum image_kind kind;
	const char *sha256;
	const char *probe;
} images[] = {
	{"alpine", "3.25.0", KIND_ALPINE, "<digest>", "/bin/busybox"},
	{"ubuntu", "24.04.5", KIND_UBUNTU, "<digest>", "/bin/bash"},
};
```

One row per supported release, with the digest that pins it. A reference not in
this table is **rejected**, not downloaded unverified: a root filesystem is the
most security-sensitive thing this program handles. `probe` is the file whose
existence proves the unpacked tree is a usable userland.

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

A thin `snprintf` wrapper that treats truncation as fatal. Building paths from a
`PATH_MAX` base plus suffixes is exactly where silent truncation would hide, and
a truncated path points at the wrong directory.

```c
static int run_program(char *const argv[])
{
	pid_t pid = fork();
	if (pid == 0) {
		execvp(argv[0], argv);
		_exit(127);   /* the shell convention for "not found" */
	}
	...
}
```

`curl`/`wget`/`tar` are ordinary processes; `execvp` searches `PATH` so the
user's own tools are used. Exit code 127 is how the child reports "the program
does not exist", which the caller distinguishes from "the program failed".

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

`uname -m` says `x86_64`, but Ubuntu calls it `amd64` and Alpine keeps
`x86_64`; arm is `aarch64` versus `arm64`. Translating once, here, keeps every
other function free of that quirk. The same function decides whether the host
architecture is supported at all.

```c
static const struct image_def *find_def(const char *name, const char *version,
					const char **supported)
```

Looks up the table; on a miss it builds `"alpine:3.25.0, ubuntu:24.04.5"` so the
error message tells the user what *is* available instead of guessing.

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

The two projects lay out their release trees differently — Alpine nests by
branch and repeats the version twice, Ubuntu puts everything under
`releases/<major.minor>/release/` — so the URL layout is a property of the
image kind, not something to template generically.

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

Try `curl`, fall back to `wget`, and say clearly what is missing when neither
exists — the only external dependency of the whole program.

```c
	if (strcmp(digest, expected) != 0) {
		unlink(file);
		die("refusing to use a corrupted image");
	}
```

A mismatched archive is deleted immediately, so a retry re-downloads instead of
failing forever on a poisoned cache entry. The digest comes from `sha256sum`, or
`shasum -a 256` where that is the available spelling.

```c
	run_program(geteuid() == 0 ? root_tar : user_tar);
```

The tarball contains device nodes and setuid binaries. Only root can recreate
them; as a normal user `tar` reports errors for those entries and continues,
which is fine for the demo.

```c
static void extract_into(const char *archive, const char *dir)
{
	path_printf(staging, sizeof(staging), "%s.tmp.%d", dir, (int)getpid());
	if (unpack(archive, staging) < 0) die("image extraction failed");
	if (rename(staging, dir) < 0) die_errno("rename image into place");
}
```

Extraction happens in a staging directory that is renamed into place, so an
interrupted unpack never leaves a directory that later looks like a valid cached
image. This one function serves both downloaded images and custom archives.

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

A custom archive is cached by its **content digest**, so the same tarball always
maps to the same entry and a different one never overwrites it. When no sha256
tool exists, the fallback key is the modification time — weaker, but still
stable enough for a cache and never confused with a verified image.

```c
	if (stat(ref, &st) == 0) {
		if (S_ISDIR(st.st_mode))
			return strdup(ref);
		if (S_ISREG(st.st_mode))
			return custom_archive(ref);
	}
```

The dispatch is by what the reference *is*, not by how it is spelled: an
existing directory is used in place, an existing file is treated as an archive,
anything else is a named image. That is what makes `--image ./my-rootfs/` and
`--image ./my-rootfs.tar.gz` work without extra flags.

```c
	if (stat(dir, &st) == 0)
		return strdup(dir);      /* already cached, no network */

	if (stat(archive, &st) != 0) {
		path_printf(part, sizeof(part), "%s.part", archive);
		download(url, part);
		rename(part, archive);
	}
	verify(archive, def->sha256);
	extract_into(archive, dir);
```

The whole first-use path: cache hit, download to `.part` then rename (a partial
file must never look complete), verify, extract. Afterwards the probe file is
checked, because a successful `tar` exit is not the same as a usable userland.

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

`minictr images` is a directory listing with the internal artifacts filtered
out; it never touches the network.

---

## 7. `src/init.c`

PID 1 inside the container — part of the image, not of the runtime.

Its job is to report the isolation it can observe, then exit with a code the
host shell receives unchanged.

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

Pull one field out of `/proc/self/status`; `strcspn` finds the newline.

```c
printf("PID            : %d\n", (int)getpid());
printf("hostname       : %s\n", host);
printf("uid/gid        : %d/%d\n", (int)getuid(), (int)getgid());
```

Outside a container these show the host values; inside, they are 1, the
`--hostname` value, and `0/0`.

```c
status_field("NSpid:", line, sizeof(line));
char *last = strrchr(line, '\t');
printf("PID == 1       : %s\n",
       (last && atoi(last + 1) == 1) ? "yes" : "no");
```

`NSpid` lists the PID at every namespace level, outermost first, tab separated.
With one PID namespace the last field is the PID in the innermost one, which
must be 1.

```c
printf("host /home     : %s\n",
       access("/home", F_OK) == 0 ? "VISIBLE (bad)" : "not visible (good)");
```

After a successful `pivot_root` and the lazy unmount, host paths such as `/home`
and `/etc/passwd` must be gone.

```c
if (fd >= 0 && ioctl(fd, SIOCGIFFLAGS, &ifr) == 0)
	printf("loopback       : %s\n", (ifr.ifr_flags & IFF_UP) ? "UP" : "DOWN");
```

Reads the interface flags to confirm the runtime's netlink call worked — an
end-to-end check performed from inside the container.

```c
if (argc > 1)
	exit_code = atoi(argv[1]);
return exit_code;
```

`/init 7` exits with 7, and the value travels:

```
init.c return → PID 1 exits → parent waitpid → WEXITSTATUS → minictr return → $?
```

---

## 8. Timeline of one run

```
host shell          minictr (parent)           cloned child (container PID 1)
    │                    │                              │
    │  ./minictr run ... │                              │
    │───────────────────>│                              │
    │                    │ parse_args()                 │
    │                    │ pipe()                       │
    │                    │ clone(...) ─────────────────>│ blocks on the pipe
    │                    │ write uid_map/setgroups/     │
    │                    │ gid_map (non-root only)      │
    │                    │ close(write end) ───────────>│ EOF, continue
    │                    │                              │ sethostname()
    │                    │                              │ mount(MS_PRIVATE)
    │                    │                              │ bind mount rootfs
    │                    │                              │ pivot_root()
    │                    │                              │ mount("proc")
    │                    │                              │ bring lo up
    │                    │                              │ execv("/init")
    │                    │ waitpid()                    │ exit(7)
    │                    │<─────────────────────────────│
    │   exit 7           │ forwards WEXITSTATUS         │
    │<───────────────────│                              │
```

---

## 9. How far this is from a real runtime

| Capability | minictr | Docker / runc |
| --- | --- | --- |
| Namespace isolation | 6 types | 8 types (plus cgroup and time) |
| Root filesystem | host directory + pivot_root | layered overlayfs image |
| Identity | uid/gid mapping (skipped as root) | mapping plus supplementary groups, capabilities |
| Security | none | seccomp, AppArmor/SELinux, capability dropping |
| Networking | `lo` only | veth + bridge + NAT + port publishing |
| Resources | three cgroup v2 knobs | the full cgroup surface |
| Distribution | none | registry, content addressing, signing |

Understanding this table is understanding what a "real" container engine still
has to add.

---

## 10. The helper scripts

Four shell scripts sit around the C code.

### `scripts/check.sh` — self-test for the tiny image

```sh
"$RUNTIME" run --rootfs "$ROOTFS" -- /init 7 >/dev/null || code=$?
[ "$code" = 7 ] || { echo "FAIL: expected 7, got $code"; exit 1; }
```

`|| code=$?` captures a non-zero status; with `set -e` a bare comparison would
abort the script instead. The other cases assert PID 1, hostname isolation, an
invisible host `/home`, and an UP loopback.

### `scripts/check-image.sh` — self-test against a real image

```sh
RUNTIME="$1"
REF="${2:-alpine:3.25.0}"
RELEASE_FILE="${3:-}"
"$RUNTIME" pull "$REF" >/dev/null
```

The same script drives every distribution; the third argument names the release
file to read. `make alpine-check` and `make ubuntu-check` differ only in it.

```sh
out=$(run run --image "$REF" --hostname minictr -- /bin/sh -c 'echo $$')
[ "$out" = 1 ] || { echo "FAIL: expected PID 1, got '$out'"; exit 1; }
```

`$$` is the shell's own PID. A builtin never `exec`s, so the value printed is
the container's PID 1 — unlike `/proc/self/status` of a *child* process, which
reports the next PID and made an earlier version of this check fail on Ubuntu.

```sh
marker="/tmp/minictr-host-marker.$$"
: > "$marker"
out=$(run run --image "$REF" -- /bin/sh -c "[ -e $marker ] && echo visible || echo hidden")
```

A file created on the host that must be invisible from inside proves the host
root is really gone, without depending on any distribution-specific path.

Running privileged is preferred because inside root mode `mknod` and setuid
binaries genuinely work; without it the script falls back to the unprivileged
path and the assertions still hold.

### `scripts/make-release.sh` — packaging

```sh
VERSION="${VERSION#v}"
NAME="minictr-${VERSION}-x86_64"
```

The tag name (`v0.1.0`) loses its leading `v` to form the artifact name. The
archive holds the runtime, the tiny image, the docs and a generated
`QUICKSTART.md`, plus a `.sha256` checksum file.

### Makefile targets

| Target | Purpose |
| --- | --- |
| `make` | build the runtime and the static init |
| `make rootfs` | install the init into `rootfs/` |
| `make demo` / `make check` | run and test the tiny image |
| `make alpine` / `make ubuntu` | `minictr pull <ref>` into the cache |
| `make alpine-demo` / `make alpine-check` | run and test Alpine |
| `make ubuntu-demo` / `make ubuntu-check` | run and test Ubuntu |
| `make image-check` | both distributions |
| `make release` | build the archives under `dist/` |

---

## 11. Why CI was red, and how it was fixed

The first push failed in GitHub Actions with:

```
minictr: sethostname: Operation not permitted
FAIL: expected 7, got 1
```

The investigation, worth recording:

1. print the environment on the runner — it reports
   `kernel.apparmor_restrict_unprivileged_userns = 1`;
2. try every namespace individually with `unshare` — all of them fail with
   `write failed /proc/self/uid_map: Operation not permitted`;
3. conclusion: **hosted runners disallow unprivileged user namespaces**,
   unlike the local WSL2 setup;
4. but the runner does grant passwordless administrator rights.

So the fix has two halves:

* **root mode in the runtime**: when `geteuid() == 0`, do not request
  `CLONE_NEWUSER` and do not write any mapping; the child simply keeps the full
  capability set;
* **CI runs the tests with administrator rights**, passing `--preserve-env=PATH`
  so `cc` stays on `PATH`.

One binary, two environments, and CI genuinely runs containers instead of
skipping them.
