/*
 * init.c - PID 1 inside the container.
 *
 * A container's first process has an unusual job: as long as it lives, the
 * container lives. This tiny init proves the isolation by printing what it can
 * see, then exits with a code the host shell receives unchanged.
 *
 * Usage inside the image:  /init [exit-code]
 */
#define _GNU_SOURCE
#include <errno.h>
#include <net/if.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

/* Read one field out of /proc/self/status into buf. */
static void status_field(const char *name, char *buf, size_t len)
{
	FILE *f = fopen("/proc/self/status", "r");
	char line[256];
	size_t n = strlen(name);

	if (f == NULL)
		return;
	while (fgets(line, sizeof(line), f) != NULL) {
		if (strncmp(line, name, n) == 0) {
			snprintf(buf, len, "%s", line + n);
			buf[strcspn(buf, "\n")] = '\0';
			break;
		}
	}
	fclose(f);
}

int main(int argc, char **argv)
{
	char line[128];
	char host[64] = "(unknown)";
	int exit_code = 0;

	setvbuf(stdout, NULL, _IONBF, 0);

	if (argc > 1)
		exit_code = atoi(argv[1]);

	printf("=== inside the container ===\n");
	printf("PID            : %d\n", (int)getpid());
	if (gethostname(host, sizeof(host)) == 0)
		printf("hostname       : %s\n", host);
	printf("uid/gid        : %d/%d\n", (int)getuid(), (int)getgid());

	status_field("NSpid:", line, sizeof(line));
	{
		/*
		 * NSpid: lists the PID in every namespace level, outermost
		 * first. With one PID namespace there are two numbers: the host
		 * PID and this one, which must be 1.
		 */
		char *last = strrchr(line, '\t');
		printf("NSpid          :%s\n", line);
		printf("PID == 1       : %s\n",
		       (last && atoi(last + 1) == 1) ? "yes" : "no");
	}
	status_field("CapEff:", line, sizeof(line));
	printf("capabilities   : %s\n", line[0] ? line : "n/a");

	/* Only the image is visible: no host paths, no host /home, no shell. */
	printf("root            : ");
	{
		struct stat st;
		if (stat("/init", &st) == 0)
			printf("/init exists, %ld bytes\n", (long)st.st_size);
		else
			printf("missing /init!\n");
	}
	printf("host /home     : %s\n",
	       access("/home", F_OK) == 0 ? "VISIBLE (bad)" : "not visible (good)");
	printf("host /etc/passwd: %s\n",
	       access("/etc/passwd", F_OK) == 0 ? "VISIBLE" : "not visible (good)");

	/* procfs must come from the new PID namespace, which has PID 1 == us. */
	printf("/proc/1        : %s\n",
	       access("/proc/1", F_OK) == 0 ? "ok" : "missing");

	/* Loopback was brought up by the runtime through netlink. */
	{
		struct ifreq ifr;
		int fd = socket(AF_INET, SOCK_DGRAM, 0);

		memset(&ifr, 0, sizeof(ifr));
		snprintf(ifr.ifr_name, sizeof(ifr.ifr_name), "lo");
		if (fd >= 0 && ioctl(fd, SIOCGIFFLAGS, &ifr) == 0)
			printf("loopback       : %s\n",
			       (ifr.ifr_flags & IFF_UP) ? "UP" : "DOWN");
		else
			printf("loopback       : unknown\n");
		if (fd >= 0)
			close(fd);
	}

	printf("exiting with   : %d\n", exit_code);
	return exit_code;
}
