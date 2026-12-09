/*
 * minictr.h - shared declarations for the minictr container runtime.
 *
 * Only two things cross file boundaries: the description of a container run
 * (struct container) and the small set of functions each source file exports.
 * Keeping this header tiny is deliberate - it is the map of the whole program.
 */
#ifndef MINICTR_H
#define MINICTR_H

#include <sys/types.h>

/* Emit a diagnostic and exit(1). */
void die(const char *msg);

/* Emit a diagnostic that includes the current errno and exit(1). */
void die_errno(const char *msg);

/* Stack for the clone(2) child; allocated on the heap before cloning. */
#define CHILD_STACK_SIZE (1024 * 1024)

/* One complete description of a container run, filled in from the CLI. */
struct container {
	char *rootfs;    /* host path used as the container's root filesystem */
	char *image;     /* named image to resolve into rootfs, or NULL */
	char *hostname;  /* UTS namespace hostname */
	char **argv;     /* command to run inside the container, argv[0] first */
	int   mem_mb;    /* cgroup v2 memory.max limit in MiB, 0 = unlimited */
	int   pids;      /* cgroup v2 pids.max limit, 0 = unlimited */
	int   cpu_pct;   /* cpu.max quota as percent of one core, 0 = unlimited */
};

/*
 * The child must not touch the file system before the parent has written the
 * UID/GID maps, otherwise it still runs with the unmapped caller credentials
 * and every mount fails with EPERM. A pipe carries that ordering: the parent
 * holds the write end and closes it when it is done, the child blocks reading
 * the read end until it sees EOF. Exposing the two ends as globals keeps
 * clone(2)'s child function signature to the single void* argument the kernel
 * gives it.
 */
extern int sync_fd;
extern int sync_write_fd;

/* netns.c: bring up the loopback interface of the current net namespace. */
void net_setup_loopback(void);

/* cgroup.c: apply and remove the cgroup v2 limits for a host-side PID. */
int cgroup_limit(pid_t pid, const struct container *c);
void cgroup_release(pid_t pid);

/* container.c: PID 1 bootstrap; never returns on success. */
int container_child(void *arg);

/*
 * image.c: turn "alpine:3.25.0" into a cached directory holding a ready root
 * filesystem, downloading and unpacking it on first use. Returns a malloc'ed
 * path the caller owns.
 */
char *image_resolve(const char *ref);

/* image.c: print the cached images, one per line. */
void image_list(void);

#endif /* MINICTR_H */
