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

Building from source needs a compiler; **the released binary does not**. For
`--image` mode the runtime shells out to `curl` (or `wget`) and `tar`, which
every mainstream distribution already ships.

## Using a released binary

Every tagged version publishes a static-ish x86_64 tarball. Nothing needs to be
compiled:

```console
# 1. download both assets from the release page
$ curl -fLO https://github.com/illagerCPR/container-demo/releases/latest/download/minictr-0.1.1-x86_64.tar.gz
$ curl -fLO https://github.com/illagerCPR/container-demo/releases/latest/download/minictr-0.1.1-x86_64.tar.gz.sha256

# 2. verify and unpack
$ sha256sum -c minictr-0.1.1-x86_64.tar.gz.sha256
minictr-0.1.1-x86_64.tar.gz: OK
$ tar -xzf minictr-0.1.1-x86_64.tar.gz
$ cd minictr-0.1.1-x86_64

# 3. what you got
$ ls
LICENSE  QUICKSTART.md  README.md  docs/  init  minictr  rootfs/
```

The archive contains:

| Path | What it is |
| ---- | ---------- |
| `minictr` | the runtime |
| `init` / `rootfs/` | the ~30 line PID 1 and the tiny image that boots it |
| `docs/` | the manual and the line-by-line walkthrough |
| `QUICKSTART.md` | the three commands below |

```console
# run the bundled tiny image
$ ./minictr run --rootfs ./rootfs --hostname demo -- /init 0

# exit status survives the namespace boundary
$ ./minictr run --rootfs ./rootfs -- /init 7 ; echo $?
7

# boot a real Alpine, downloading it on first use
$ ./minictr run --image alpine -- /bin/sh
```

No installation step is required; the binary is relocatable. Running it as
`root` (for example `sudo ./minictr ...`) enables full capabilities inside the
image, which a real distribution needs.

## Build and run

```console
$ make               # -> build/minictr and build/init (static)
$ make rootfs        # copies build/init into rootfs/
$ make demo          # runs the container
$ make check         # five self-tests on the tiny image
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
minictr run (--rootfs DIR | --image REF) [options] -- CMD [ARG...]
minictr pull REF

  --rootfs DIR      directory used as the container root
  --image REF       named image, downloaded on first use (alpine, alpine:3.25.0)
  --hostname NAME   hostname inside the UTS namespace (default: minictr)
  --memory MiB      memory limit via cgroup v2 (default: unlimited)
  --pids N          process limit via cgroup v2 (default: unlimited)
  --cpu PERCENT     CPU quota, percent of one core (default: unlimited)
```

Exactly one of `--rootfs` and `--image` must be given. `minictr pull` only
fills the image cache, which is useful in CI or when you want the download to
happen before the container starts.

Things to try:

```console
# the exit status survives the trip through the PID namespace
$ ./build/minictr run --rootfs ./rootfs -- /init 7 ; echo "host saw $?"
...
host saw 7

# the host filesystem is invisible: only /init, /proc and the tmpfs exist
$ ./build/minictr run --rootfs ./rootfs -- /init

# a named image is fetched once and cached
$ ./build/minictr pull alpine
$ ./build/minictr run --image alpine -- /bin/sh

# resource limits (needs root to create the cgroup)
$ sudo ./build/minictr run --rootfs ./rootfs --memory 32 --pids 16 -- /init
```

## Running a real distribution: Alpine

The tiny `rootfs/` is only a placeholder. The runtime can fetch a genuine
Alpine minirootfs by itself and use it as the container root:

```console
$ ./build/minictr run --image alpine -- /bin/sh
minictr: downloading https://dl-cdn.alpinelinux.org/alpine/v3.25/releases/x86_64/alpine-minirootfs-3.25.0-x86_64.tar.gz
minictr: checksum ok
minictr: image alpine:3.25.0 ready at ~/.cache/minictr/images/alpine-3.25.0-x86_64
/ # cat /etc/alpine-release
3.25.0
/ # ps aux
PID   USER     TIME  COMMAND
    1 root      0:00 /bin/sh          <- PID 1, and the only process
/ # ls /home                          <- the host's /home is not here
```

The `make` wrappers do the same thing:

```console
$ make alpine          # minictr pull alpine:3.25.0
$ make alpine-demo     # minictr run --image alpine:3.25.0 -- /bin/sh
$ make alpine-check    # six assertions against the real image
```

### How the image cache works

| Thing | Value |
| ----- | ----- |
| Reference syntax | `alpine`, `alpine:3.25.0` (`latest` maps to the pinned version) |
| Cache location | `$MINICTR_IMAGE_DIR`, else `$XDG_CACHE_HOME/minictr/images`, else `~/.cache/minictr/images` |
| Contents | `alpine-<version>-<arch>/` (root filesystem) and `alpine-<version>-<arch>.tgz` |
| Integrity | SHA-256 pinned per version and architecture; a mismatch aborts and deletes the download |
| Re-download | delete the `.tgz` (or the whole cache directory) and pull again |

Downloads use `curl`, falling back to `wget`; unpacking uses `tar`. The archive
is written to a temporary name and renamed only once complete, and extraction
happens in a staging directory that is renamed into place, so an interrupted run
never leaves a half-populated image that later looks valid.

## Running as root vs. unprivileged

Both work. The difference is what the container can do:

| | unprivileged | as root |
| --- | --- | --- |
| user namespace | created, UID 0 mapped to you | skipped |
| capabilities inside | none | full set |
| setuid binaries, `mknod` | unavailable | work |
| Alpine image | usable for shells and tools | fully functional |

The runtime detects `geteuid() == 0` and adapts; there is no flag to remember.

## How it works, step by step

1. **Clone into namespaces.** The parent calls `clone(2)` with the PID, mount,
   UTS, IPC and net namespaces, plus `CLONE_NEWUSER` when it is not already
   root. Only the child changes; the parent keeps running on the host.
2. **Map root.** The parent writes `0 <host-uid> 1` into `/proc/<pid>/uid_map`
   and, after `setgroups=deny`, into `gid_map`. Inside the child, UID 0 *is*
   the caller's own UID, so no real privilege is gained. Started with `sudo`,
   this step is skipped and the child is genuinely privileged inside the image,
   which a full distribution needs.
3. **Private mounts.** The child makes its mount namespace private and
   bind-mounts the root filesystem (`--rootfs`, or the directory `--image`
   resolved to) onto a temporary directory, reaching the point where the image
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
