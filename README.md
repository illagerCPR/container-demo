# minictr

**English** | [简体中文](docs/README.zh-CN.md)

`minictr` is a **~700 line C program** that starts a process in its own set of
Linux namespaces with a private root filesystem. There is no Docker, Podman or
runc underneath: it is built directly on `clone(2)`, `mount(2)`,
`pivot_root(2)`, `sethostname(2)` and cgroup v2 files.

The goal is to answer one question: **what is a "container", really?**

```
host                            minictr                    container
┌──────────────────┐            ┌──────────────┐           ┌─────────────────┐
│ shell / make     │───────────>│ clone(2)     │──────────>│ PID 1  /init    │
│ (host namespaces)│            │ userns mapping│           │ / = rootfs      │
│                  │<───────────│ waitpid(2)   │<──────────│ /proc = new one │
└──────────────────┘            └──────────────┘           └─────────────────┘
```

## What it demonstrates

| Linux feature            | Used for                                      | File              |
| ------------------------ | --------------------------------------------- | ----------------- |
| user namespace           | an unprivileged process that looks like root  | `src/main.c`      |
| `pivot_root(2)`          | a private filesystem view                     | `src/container.c` |
| PID namespace            | the container sees itself as PID 1            | `src/container.c` |
| mount / UTS / IPC / net  | isolation of mounts, hostname, IPC, interfaces| `src/main.c`      |
| cgroup v2                | CPU / memory / process limits                 | `src/cgroup.c`    |
| netlink `RTM_NEWLINK`    | bring `lo` up in the new network namespace    | `src/netns.c`     |
| PID 1 init               | reaping and clean exit-status propagation     | `src/init.c`      |

## Requirements

* Linux 5.11+ with the cgroup v2 unified hierarchy (tested on WSL2, kernel 6.18).
* `gcc` and `make`. No other packages are needed.

## Build and run

```console
$ make               # -> build/minictr and build/init (static)
$ make rootfs        # copies build/init into rootfs/
$ make demo          # runs the container
$ make check         # four self-tests
```

Output of `make demo`:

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

## Usage

```
minictr run --rootfs DIR [options] -- CMD [ARG...]

  --rootfs DIR      directory used as the container root (required)
  --hostname NAME   hostname inside the UTS namespace (default: minictr)
  --memory MiB      memory limit via cgroup v2 (default: unlimited)
  --pids N          process limit via cgroup v2 (default: unlimited)
  --cpu PERCENT     CPU quota, percent of one core (default: unlimited)
```

Things to try:

```console
# the exit status survives the trip through the PID namespace
$ ./build/minictr run --rootfs ./rootfs -- /init 7 ; echo "host saw $?"
...
host saw 7

# the host filesystem is invisible: only /init, /proc and the tmpfs exist
$ ./build/minictr run --rootfs ./rootfs -- /init

# resource limits (needs sudo to create the cgroup)
$ sudo ./build/minictr run --rootfs ./rootfs --memory 32 --pids 16 -- /init
```

## How it works, step by step

1. **Clone into namespaces.** The parent calls `clone(2)` with `CLONE_NEWUSER`
   plus the PID, mount, UTS, IPC and net namespaces. Only the child changes;
   the parent keeps running in the host namespaces.
2. **Map root.** The parent writes `0 <host-uid> 1` into `/proc/<pid>/uid_map`
   and, after `setgroups=deny`, into `gid_map`. Inside the child, UID 0 *is*
   the caller's own UID, so no real privilege is gained.
3. **Private mounts.** The child makes its mount namespace private, bind-mounts
   `--rootfs` onto a temporary directory, and reaches the point where the image
   is the only filesystem left.
4. **Pivot.** `pivot_root(2)` makes the image the new `/` and parks the host
   root below it; a lazy unmount then throws the host away completely.
5. **Rebuild `/proc`** from inside the new PID namespace and **exec** the
   requested command, which becomes PID 1.

[`docs/CODE-WALKTHROUGH.md`](docs/CODE-WALKTHROUGH.md) explains every file line
by line. Prefer reading it in Chinese?
[`docs/CODE-WALKTHROUGH.zh-CN.md`](docs/CODE-WALKTHROUGH.zh-CN.md) is the
translation.

## Limitations

`minictr` is a teaching demo, not a sandbox. It does **not** implement seccomp,
capability dropping, a read-only root filesystem, image layers, veth
networking, or user-ID shiftfs. Namespaces isolate *views*, not *security*: do
not run untrusted code with it.

## License

[MIT](LICENSE)
