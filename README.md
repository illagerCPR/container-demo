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
$ curl -fLO https://github.com/illagerCPR/container-demo/releases/latest/download/minictr-0.1.2-x86_64.tar.gz
$ curl -fLO https://github.com/illagerCPR/container-demo/releases/latest/download/minictr-0.1.2-x86_64.tar.gz.sha256

# 2. verify and unpack
$ sha256sum -c minictr-0.1.2-x86_64.tar.gz.sha256
minictr-0.1.2-x86_64.tar.gz: OK
$ tar -xzf minictr-0.1.2-x86_64.tar.gz
$ cd minictr-0.1.2-x86_64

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

## Command reference

This is the complete interface of the released `minictr` binary.

```
minictr run (--rootfs DIR | --image REF) [options] -- CMD [ARG...]
minictr pull REF
minictr images
```

### `minictr run` — start a container

Creates the namespaces, builds the root filesystem, and replaces PID 1 with
`CMD`. The container's exit status becomes `minictr`'s exit status.

| Option | Argument | Default | Effect |
| ------ | -------- | ------- | ------ |
| `--rootfs` | directory | — | Use this directory as the container's `/`. Mutually exclusive with `--image`. |
| `--image` | reference | — | Resolve an image (built-in name, archive, or directory), fetching it on first use. Mutually exclusive with `--rootfs`. |
| `--hostname` | name | `minictr` | Hostname inside the new UTS namespace. The host's hostname is unaffected. |
| `--memory` | MiB | unlimited | cgroup v2 `memory.max`. The container is OOM-killed past this limit. |
| `--pids` | count | unlimited | cgroup v2 `pids.max`. Caps processes and threads in the container. |
| `--cpu` | percent | unlimited | cgroup v2 `cpu.max` quota, as a percentage of one core (`50` = half a core). |
| `--` | — | — | Everything after it is the command and its arguments, verbatim. |

Notes:

* `--rootfs` and `--image` are alternatives; giving both is an error.
* The command must come after `--`, and its path is resolved **inside** the
  container (`/bin/sh`, not `./sh`).
* Resource limits need permission to create a cgroup under `/sys/fs/cgroup`.
  Without it the container still runs, and a note says the limits were skipped.
* Signals sent to `minictr` are not forwarded to the container payload; the
  runtime simply waits for PID 1 to exit.

### `minictr pull` — fetch without running

Resolves the reference exactly like `--image` and prints the resulting
directory. Useful in CI, or to separate a large download from the run:

```console
$ ./minictr pull ubuntu:24.04.5
minictr: downloading https://cdimage.ubuntu.com/ubuntu-base/releases/24.04/release/ubuntu-base-24.04.5-base-amd64.tar.gz
minictr: checksum ok
minictr: image ubuntu:24.04.5 ready at ~/.cache/minictr/images/ubuntu-24.04.5-amd64
/home/you/.cache/minictr/images/ubuntu-24.04.5-amd64
```

### `minictr images` — list the cache

Prints one directory name per cached image. It never touches the network and
exits 0 even when the cache is empty.

```console
$ ./minictr images
alpine-3.25.0-x86_64
ubuntu-24.04.5-amd64
custom-9f2c1d4be7a05e63
```

### Image references

| Reference | Meaning |
| --------- | ------- |
| `alpine` | built-in Alpine minirootfs, pinned version |
| `alpine:3.25.0` | the same, with the version spelled out |
| `ubuntu` / `ubuntu:24.04.5` | built-in Ubuntu base image |
| `./rootfs.tar.gz` | custom archive, unpacked once and cached by content digest |
| `./some-dir/` | existing directory used directly as `/` |

Only versions listed in the table below are accepted for built-in names; an
unknown name prints the supported list instead of downloading something
unverified.

| Image | Version | Archive | Verified |
| ----- | ------- | ------- | -------- |
| `alpine` | 3.25.0 | Alpine minirootfs | SHA-256 pinned |
| `ubuntu` | 24.04.5 | Ubuntu base | SHA-256 pinned |

### Environment variables

| Variable | Default | Meaning |
| -------- | ------- | ------- |
| `MINICTR_IMAGE_DIR` | unset | Cache directory for images. Overrides the two fallbacks below. |
| `XDG_CACHE_HOME` | unset | Second choice: images go to `$XDG_CACHE_HOME/minictr/images`. |
| `HOME` | unset | Third choice: `$HOME/.cache/minictr/images`; `/tmp/minictr/images` if unset. |

### Exit status

| Code | Meaning |
| ---- | ------- |
| 0–255 | the container's own exit status |
| 128 + N | the container's PID 1 was killed by signal N (e.g. 137 = `SIGKILL`) |
| 1 | runtime failure (bad image, mount error, …) |
| 2 | usage error (bad options, unknown image name) |

### External tools

`minictr` itself is a single binary. Only image mode shells out:

| Tool | Used for | If missing |
| ---- | -------- | ---------- |
| `curl`, else `wget` | downloading images | a clear error; `--rootfs` still works |
| `tar` | unpacking archives | a clear error after the download is verified |
| `sha256sum`, else `shasum` | verifying downloads | a warning that verification was skipped |

### Common examples

```console
# tiny bundled image, with a hostname
$ ./minictr run --rootfs ./rootfs --hostname demo -- /init 0

# exit status crosses the namespace boundary
$ ./minictr run --rootfs ./rootfs -- /init 7 ; echo "host saw $?"
host saw 7

# a real distribution, fetched on first use and then cached
$ ./minictr run --image alpine -- /bin/sh
$ ./minictr run --image ubuntu:24.04.5 -- /bin/bash

# a custom root filesystem from a tarball you built yourself
$ tar -czf my-rootfs.tar.gz -C ./my-rootfs .
$ ./minictr run --image ./my-rootfs.tar.gz -- /bin/sh

# the same, pre-fetched, then reused with limits
$ ./minictr pull ./my-rootfs.tar.gz
$ ./minictr run --image ./my-rootfs.tar.gz --memory 128 --pids 32 -- /bin/sh
```

## Built-in images and custom root filesystems

The tiny `rootfs/` in the archive is only a placeholder. Three ways to get a
real userland:

### Alpine (small, fast)

```console
$ ./minictr run --image alpine -- /bin/sh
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

### Custom root filesystems

Any directory works as a root filesystem, and any tarball is unpacked into the
cache keyed by its SHA-256 — the same archive always maps to the same cache
entry, a different one never overwrites it:

```console
$ ./minictr run --image ./my-rootfs/ -- /bin/sh          # directory, used in place
$ ./minictr run --image ./my-rootfs.tar.gz -- /bin/sh    # archive, unpacked once
minictr: unpacking custom rootfs ./my-rootfs.tar.gz
minictr: custom image ready at ~/.cache/minictr/images/custom-9f2c1d4be7a05e63
```

A custom image is not verified against a pinned digest — it is your own
archive, so the trust decision is yours. Everything else (staging extraction,
atomic rename, cache reuse) behaves exactly like the built-in images.

### How the image cache works

| Thing | Value |
| ----- | ----- |
| Cache location | `$MINICTR_IMAGE_DIR`, else `$XDG_CACHE_HOME/minictr/images`, else `~/.cache/minictr/images` |
| Directory names | `<image>-<version>-<arch>/` for built-ins, `custom-<digest>/` for archives |
| Also kept | the source archive as `<image>-<version>-<arch>.tgz` |
| Integrity | SHA-256 pinned per version and architecture; a mismatch aborts and deletes the download |
| Re-download | delete the `.tgz` (or the whole cache directory) and pull again |
| Offline use | once cached, running needs no network |

Downloads use `curl`, falling back to `wget`; unpacking uses `tar`. The archive
is written to a temporary name and renamed only once complete, and extraction
happens in a staging directory that is renamed into place, so an interrupted run
never leaves a half-populated image that later looks valid.

### make targets for the same thing

| Target | Equivalent |
| ------ | ---------- |
| `make alpine` | `minictr pull alpine:3.25.0` |
| `make alpine-demo` | run Alpine with `/bin/sh` |
| `make alpine-check` | seven assertions against Alpine |
| `make ubuntu` | `minictr pull ubuntu:24.04.5` |
| `make ubuntu-demo` | run Ubuntu with `/bin/bash` |
| `make ubuntu-check` | seven assertions against Ubuntu |
| `make image-check` | both of the above |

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
