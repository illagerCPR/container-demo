/*
 * main.c - command line front end for minictr.
 *
 * Usage:
 *   minictr run --rootfs DIR [--hostname NAME] [--memory MiB]
 *               [--pids N] [--cpu PERCENT] -- CMD [ARG...]
 *
 * The parent process stays in the host namespaces. It clones one child that
 * owns the new namespaces, hands the child a user/group mapping, waits for the
 * child to die, then forwards the container's exit status.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#include "minictr.h"

/* Read end of the user-namespace gate pipe; -1 when the child is not gated. */
int sync_fd = -1;
int sync_write_fd = -1;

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

/*
 * Permission for unprivileged user namespaces has two gates: the sysctl
 * kernel.unprivileged_userns_clone, and a per-process "setgroups" policy. When
 * the latter is active the kernel rejects the setgroups(2) call, which also
 * blocks writing gid_map. Saying "deny" up front opts out of that path and
 * makes the namespace usable. Old kernels have no such file; ignore the error.
 */
static void drop_setgroups_permission(void)
{
	FILE *f = fopen("/proc/self/setgroups", "w");

	if (f == NULL)
		return; /* older kernels: nothing to do here */
	fputs("deny", f);
	fclose(f);
}

/* Resource limits are optional: a failure here downgrades to a warning. */
static void configure_cgroups(pid_t pid, const struct container *c)
{
	if (c->mem_mb == 0 && c->pids == 0 && c->cpu_pct == 0)
		return;
	cgroup_limit(pid, c);
}

/* Write a literal string into a /proc file (no path formatting). */
static void write_plain(const char *path, const char *value)
{
	FILE *f = fopen(path, "w");

	if (f == NULL)
		return; /* setgroups may not exist on very old kernels */
	fputs(value, f);
	fclose(f);
}

/* Write a "0 <host_uid> 1" mapping into /proc/<pid>/<file>. */
static void write_map(pid_t pid, const char *file, unsigned int inside,
		      unsigned int outside)
{
	char path[64];
	char line[64];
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

/*
 * Give the child root inside its own user namespace while keeping the parent's
 * UID on the host side of the mapping. From here on the child may mount its own
 * procfs and pivot_root, but it cannot touch host files as root.
 */
static void configure_userns(pid_t pid)
{
	char path[64];

	write_map(pid, "uid_map", 0, (unsigned int)getuid());

	/*
	 * The kernel only accepts a gid_map written by an unprivileged process
	 * when the target namespace has already dropped the setgroups(2) right.
	 * Without this the write fails with EPERM and the container keeps gid
	 * 65534 ("nogroup"), which also breaks file ownership inside the image.
	 */
	snprintf(path, sizeof(path), "/proc/%d/setgroups", pid);
	write_plain(path, "deny\n");
	write_map(pid, "gid_map", 0, (unsigned int)getgid());
}

static void usage(void)
{
	fprintf(stderr,
		"usage: minictr run (--rootfs DIR | --image REF) [options] -- CMD [ARG...]\n"
		"       minictr pull REF\n"
		"       minictr images\n"
		"\n"
		"options:\n"
		"  --rootfs DIR      directory used as the container root\n"
		"  --image REF       image reference: a built-in name (alpine, ubuntu),\n"
		"                    an archive to unpack, or an existing directory.\n"
		"                    Exactly one of --rootfs/--image is required\n"
		"  --hostname NAME   hostname inside the UTS namespace (default: minictr)\n"
		"  --memory MiB      memory limit via cgroup v2 (default: unlimited)\n"
		"  --pids N          process limit via cgroup v2 (default: unlimited)\n"
		"  --cpu PERCENT     CPU quota in percent of one core (default: unlimited)\n"
		"\n"
		"images are cached under $MINICTR_IMAGE_DIR, $XDG_CACHE_HOME/minictr/images\n"
		"or ~/.cache/minictr/images, in that order.\n"
		"\n"
		"examples:\n"
		"  minictr run --rootfs ./rootfs --hostname demo -- /init\n"
		"  minictr run --image alpine -- /bin/sh\n"
		"  minictr run --image ubuntu:24.04.5 -- /bin/bash\n"
		"  minictr run --image ./my-rootfs.tar.gz -- /bin/sh\n"
		"  minictr pull ubuntu\n"
		"  minictr images\n");
	exit(2);
}

static void parse_args(int argc, char **argv, struct container *c)
{
	int i;
	int have_rootfs = 0;
	int have_image = 0;

	memset(c, 0, sizeof(*c));
	c->hostname = "minictr";

	for (i = 2; i < argc; i++) {
		if (strcmp(argv[i], "--") == 0) {
			i++;
			break;
		} else if (strcmp(argv[i], "--rootfs") == 0 && i + 1 < argc) {
			c->rootfs = argv[++i];
			have_rootfs = 1;
		} else if (strcmp(argv[i], "--image") == 0 && i + 1 < argc) {
			c->image = argv[++i];
			have_image = 1;
		} else if (strcmp(argv[i], "--hostname") == 0 && i + 1 < argc) {
			c->hostname = argv[++i];
		} else if (strcmp(argv[i], "--memory") == 0 && i + 1 < argc) {
			c->mem_mb = atoi(argv[++i]);
		} else if (strcmp(argv[i], "--pids") == 0 && i + 1 < argc) {
			c->pids = atoi(argv[++i]);
		} else if (strcmp(argv[i], "--cpu") == 0 && i + 1 < argc) {
			c->cpu_pct = atoi(argv[++i]);
		} else {
			usage();
		}
	}

	if (have_rootfs && have_image) {
		fprintf(stderr, "minictr: --rootfs and --image are mutually exclusive\n");
		exit(2);
	}
	if (!have_rootfs && !have_image)
		usage();
	if (i >= argc)
		usage(); /* no command after "--" */
	c->argv = &argv[i];
}

int main(int argc, char **argv)
{
	struct container c;
	char *stack;
	int flags;
	int status;
	int sync_pipe[2];
	pid_t pid = -1;
	int child_reaped = 0;
	int root_mode = 0;

	/* Read end of the parent->child gate; the child inherits this global. */
	sync_fd = -1;

	if (argc < 2)
		usage();

	/* "images" lists the cache without touching the network. */
	if (strcmp(argv[1], "images") == 0) {
		image_list();
		return 0;
	}

	/* "pull" only populates the image cache; it never starts a container. */
	if (strcmp(argv[1], "pull") == 0) {
		char *path;

		if (argc < 3)
			usage();
		path = image_resolve(argv[2]);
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

	/*
	 * Only these namespaces are requested; the parent stays untouched.
	 *
	 * SIGCHLD lives in the low byte of the flags word and tells the kernel to
	 * keep the child waitable. With a low byte of 0 the kernel auto-reaps it
	 * and waitpid(2) can only fail with ECHILD - which is also how the exit
	 * status would get lost.
	 *
	 * CLONE_NEWUSER is requested only when we are not already root: as root
	 * there is no mapping to write, and skipping the user namespace leaves the
	 * child with the full capability set, which is what lets an image like
	 * Alpine be used unmodified (setuid binaries, mknod, real file owners).
	 */
	flags = SIGCHLD | CLONE_NEWPID | CLONE_NEWNS | CLONE_NEWUTS |
		CLONE_NEWIPC | CLONE_NEWNET;
	root_mode = (geteuid() == 0);
	if (!root_mode)
		flags |= CLONE_NEWUSER;

	/*
	 * The child must not touch its filesystem until the parent has written
	 * the UID/GID maps, otherwise it is still running with the caller's
	 * (unmapped) credentials. A pipe closed by the parent acts as the
	 * "mapping is ready" gate the child waits on in container_child().
	 */
	if (pipe(sync_pipe) < 0)
		die_errno("pipe");
	sync_fd = sync_pipe[0];
	sync_write_fd = sync_pipe[1];

	stack = malloc(CHILD_STACK_SIZE);
	if (stack == NULL)
		die_errno("malloc");

	/* clone(2) with CLONE_VM unset = the same as fork(2) for memory. */
	pid = clone(container_child, stack + CHILD_STACK_SIZE, flags, &c);
	if (pid < 0)
		die_errno("clone");

	if (!root_mode)
		configure_userns(pid);
	configure_cgroups(pid, &c);

	/* Release the child: close the writing end, it unblocks on EOF. */
	close(sync_pipe[1]);

	/*
	 * Wait for the container to exit. EINTR is not an error: a signal to
	 * this interactive shell simply means "try again", and ECHILD means
	 * the child is already gone (SIGCHLD reaped by something else).
	 */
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

	cgroup_release(pid);

	if (child_reaped)
		return 1;
	if (WIFEXITED(status))
		return WEXITSTATUS(status);
	if (WIFSIGNALED(status))
		return 128 + WTERMSIG(status);
	return 1;
}
