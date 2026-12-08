/*
 * cgroup.c - apply resource limits through the cgroup v2 unified hierarchy.
 *
 * A cgroup is a directory under /sys/fs/cgroup. Writing a PID into cgroup.procs
 * moves it (and its future children) into that group; writing to memory.max,
 * pids.max and cpu.max then constrains it. Creating a cgroup requires root,
 * so the runtime tries and simply warns when the host forbids it. That keeps
 * the demo usable on machines where cgroup delegation is not enabled.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "minictr.h"

#define CGROUP_MOUNT "/sys/fs/cgroup"
#define CGROUP_NAME  "minictr"

static char cgroup_path[128];

static int write_file(const char *path, const char *value)
{
	int fd = open(path, O_WRONLY);
	ssize_t len = (ssize_t)strlen(value);

	if (fd < 0)
		return -1;
	if (write(fd, value, (size_t)len) != len) {
		close(fd);
		return -1;
	}
	close(fd);
	return 0;
}

int cgroup_limit(pid_t pid, const struct container *c)
{
	char path[160];
	char buf[64];

	snprintf(cgroup_path, sizeof(cgroup_path), "%s/%s.%d",
		 CGROUP_MOUNT, CGROUP_NAME, (int)pid);

	if (mkdir(cgroup_path, 0755) < 0) {
		/*
		 * Without write access to /sys/fs/cgroup (no sudo, or no cgroup
		 * delegation) the limits simply do not apply. Say so once and
		 * keep the container running: isolation still works.
		 */
		fprintf(stderr,
			"minictr: note: cgroup v2 not writable (%s); "
			"limits skipped\n", strerror(errno));
		cgroup_path[0] = '\0';
		return -1;
	}

	if (c->mem_mb > 0) {
		snprintf(buf, sizeof(buf), "%d", c->mem_mb * 1024 * 1024);
		snprintf(path, sizeof(path), "%s/memory.max", cgroup_path);
		if (write_file(path, buf) < 0)
			fprintf(stderr, "minictr: warning: memory.max: %s\n",
				strerror(errno));
	}
	if (c->pids > 0) {
		snprintf(buf, sizeof(buf), "%d", c->pids);
		snprintf(path, sizeof(path), "%s/pids.max", cgroup_path);
		if (write_file(path, buf) < 0)
			fprintf(stderr, "minictr: warning: pids.max: %s\n",
				strerror(errno));
	}
	if (c->cpu_pct > 0) {
		snprintf(buf, sizeof(buf), "%d 100000", c->cpu_pct * 1000);
		snprintf(path, sizeof(path), "%s/cpu.max", cgroup_path);
		if (write_file(path, buf) < 0)
			fprintf(stderr, "minictr: warning: cpu.max: %s\n",
				strerror(errno));
	}

	/* Finally move the container process into the group. */
	snprintf(path, sizeof(path), "%s/cgroup.procs", cgroup_path);
	snprintf(buf, sizeof(buf), "%d", (int)pid);
	if (write_file(path, buf) < 0)
		fprintf(stderr, "minictr: warning: cgroup.procs: %s\n",
			strerror(errno));
	return 0;
}

void cgroup_release(pid_t pid)
{
	if (cgroup_path[0] == '\0')
		return;
	(void)pid;

	/* rmdir fails while the group is populated; retry a few times. */
	for (int i = 0; i < 50; i++) {
		if (rmdir(cgroup_path) == 0)
			return;
		if (errno != EBUSY && errno != ENOTEMPTY)
			return;
		usleep(10 * 1000);
	}
	fprintf(stderr, "minictr: warning: cgroup %s left behind\n", cgroup_path);
}
