/*
 * container.c - root filesystem setup inside the new namespaces.
 *
 * This runs as the first process of the new PID namespace and performs the
 * textbook container bootstrap, using system calls only:
 *
 *   1. wait for the parent's UID/GID mapping (see main.c)
 *   2. private mount namespace  (nothing we mount leaks back to the host)
 *   3. bind mount + pivot_root(2)  (the image becomes "/", host root is gone)
 *   4. fresh procfs              (/proc must show the new PID namespace)
 *   5. loopback up               (a new net namespace starts with lo down)
 *   6. execve(2)                 (PID 1 becomes the requested command)
 */
#define _GNU_SOURCE
#include <errno.h>
#include <limits.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

#include "minictr.h"

/*
 * Temporary host directory used as the bind mount point for the image. /tmp is
 * the one place an unprivileged user can create directories in. The directory
 * lives outside the image on purpose: after pivot_root(2) it is simply gone.
 */
#define WORKDIR_TEMPLATE "/tmp/minictr.XXXXXX"
#define OLD_ROOT_SUBDIR ".minictr-old"

/*
 * pivot_root(2) is not wrapped by glibc, so call it through syscall(2). It
 * moves the current root under new_root, then makes new_root the new "/".
 * put_old must be a directory below new_root; the host's root ends up there
 * and is detached immediately afterwards.
 */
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

	/* The host root is now mounted at /.minictr-old; detach it for good. */
	if (umount2("/" OLD_ROOT_SUBDIR, MNT_DETACH) < 0)
		die_errno("umount2 old root");

	if (rmdir("/" OLD_ROOT_SUBDIR) < 0 && errno != ENOENT)
		die_errno("rmdir old root");
}

int container_child(void *arg)
{
	const struct container *c = arg;
	char workdir[] = WORKDIR_TEMPLATE;
	char gate;

	/*
	 * Wait until the parent finished writing /proc/<pid>/uid_map. Without
	 * this gate the child could touch the filesystem while it is still the
	 * unmapped user, and every mount would fail with EPERM.
	 */
	if (sync_fd >= 0) {
		/* Drop our own copy of the write end first, or we never see EOF. */
		close(sync_write_fd);
		while (read(sync_fd, &gate, 1) < 0 && errno == EINTR)
			;
		close(sync_fd);
	}

	/* UTS namespace: only this process tree sees the new hostname. */
	if (sethostname(c->hostname, strlen(c->hostname)) < 0)
		die_errno("sethostname");

	/*
	 * Mount propagation is "shared" by default: every mount performed here
	 * would be forwarded back to the host. Make the whole tree private.
	 */
	if (mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL) < 0)
		die_errno("mount MS_PRIVATE");

	/*
	 * The image must be a mount point before pivot_root(2) accepts it, so
	 * bind-mount it onto a disposable directory first.
	 */
	if (mkdtemp(workdir) == NULL)
		die_errno("mkdtemp");
	if (mount(c->rootfs, workdir, NULL, MS_BIND, NULL) < 0)
		die_errno("bind mount rootfs");

	pivot_into(workdir);

	/*
	 * A fresh procfs is required: the host's /proc shows the host PID
	 * namespace, where this process has a different number than 1.
	 */
	if (mkdir("/proc", 0755) < 0 && errno != EEXIST)
		die_errno("mkdir /proc");
	if (mount("proc", "/proc", "proc", 0, NULL) < 0)
		die_errno("mount proc");

	/* A new net namespace starts with loopback administratively down. */
	net_setup_loopback();

	execv(c->argv[0], c->argv);
	die_errno(c->argv[0]);
	return 1; /* not reached */
}
