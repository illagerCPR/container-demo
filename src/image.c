/*
 * image.c - named images: fetch a real distribution rootfs and cache it.
 *
 * The runtime itself knows nothing about HTTP or tarballs; this file is the
 * small convenience layer that turns "alpine" into a directory on disk:
 *
 *   $ minictr pull alpine:3.25.0
 *   $ minictr run --image alpine -- /bin/sh
 *
 * The download is done with whatever is available (curl, else wget) and the
 * unpacking with tar. That keeps the runtime free of third-party libraries -
 * the container mechanics themselves never touch this code - while still
 * giving the demo a one-command path to a genuine Linux userland.
 *
 * Layout of the cache (default $XDG_CACHE_HOME/minictr, overridable with
 * MINICTR_IMAGE_DIR):
 *
 *   images/alpine-3.25.0-x86_64/     extracted root filesystem
 *   images/alpine-3.25.0-x86_64.tgz  the downloaded archive (kept for re-extract)
 */
#define _GNU_SOURCE
#include <errno.h>
#include <limits.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <unistd.h>

#include "minictr.h"

#define DEFAULT_ALPINE_VERSION "3.25.0"
#define ALPINE_MIRROR \
	"https://dl-cdn.alpinelinux.org/alpine/v%s/releases/%s/alpine-minirootfs-%s-%s.tar.gz"

/*
 * Digests of the archives this build knows about. Anything not listed here is
 * downloaded but cannot be verified, and the user is told so.
 */
static const struct pinned_image {
	const char *name;    /* image name, e.g. "alpine" */
	const char *version; /* exact version */
	const char *arch;    /* uname -m value */
	const char *sha256;
} pinned[] = {
	{"alpine", "3.25.0", "x86_64",
	 "2ca566adec81d9e0002c2a50366c3a139236bfc9b5763165fd02809613bab568"},
};

/*
 * Build a path into out, aborting if it would be truncated. Keeping the format
 * non-literal stops the compiler from trying to prove truncation at each call
 * site; the check below is the real guarantee.
 */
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

/* Run argv, return its exit status, or -1 if it could not be started. */
static int run_program(char *const argv[])
{
	pid_t pid;
	int status;

	pid = fork();
	if (pid < 0)
		die_errno("fork");
	if (pid == 0) {
		execvp(argv[0], argv);
		/* 127 is the shell convention for "command not found". */
		_exit(127);
	}
	if (waitpid(pid, &status, 0) < 0)
		die_errno("waitpid");
	if (WIFEXITED(status))
		return WEXITSTATUS(status);
	return -1;
}

/* Run argv and capture its first stdout line into out. */
static int run_capture(char *const argv[], char *out, size_t outlen)
{
	int fds[2];
	pid_t pid;
	int status;
	ssize_t n;

	if (pipe(fds) < 0)
		die_errno("pipe");
	pid = fork();
	if (pid < 0)
		die_errno("fork");
	if (pid == 0) {
		close(fds[0]);
		dup2(fds[1], STDOUT_FILENO);
		close(fds[1]);
		execvp(argv[0], argv);
		_exit(127);
	}
	close(fds[1]);
	n = read(fds[0], out, outlen - 1);
	close(fds[0]);
	if (n < 0)
		n = 0;
	out[n] = '\0';
	if (waitpid(pid, &status, 0) < 0)
		die_errno("waitpid");
	if (WIFEXITED(status) && WEXITSTATUS(status) == 127)
		return -1;
	return 0;
}

/* Split "alpine:3.25.0" into name and version, filling in the default. */
static void parse_ref(const char *ref, char *name, size_t name_len,
		      char *version, size_t version_len)
{
	const char *colon = strchr(ref, ':');
	size_t n;

	if (colon == NULL) {
		snprintf(name, name_len, "%s", ref);
		snprintf(version, version_len, "%s", DEFAULT_ALPINE_VERSION);
		return;
	}
	n = (size_t)(colon - ref);
	if (n >= name_len)
		n = name_len - 1;
	memcpy(name, ref, n);
	name[n] = '\0';

	if (strcmp(colon + 1, "latest") == 0)
		snprintf(version, version_len, "%s", DEFAULT_ALPINE_VERSION);
	else
		snprintf(version, version_len, "%s", colon + 1);
}

/* mkdir -p for the cache directory. */
static void make_dirs(const char *path)
{
	char tmp[PATH_MAX];
	size_t i;

	if (strlen(path) >= sizeof(tmp))
		die("cache path too long");
	snprintf(tmp, sizeof(tmp), "%s", path);
	for (i = 1; tmp[i] != '\0'; i++) {
		if (tmp[i] != '/')
			continue;
		tmp[i] = '\0';
		if (mkdir(tmp, 0755) < 0 && errno != EEXIST)
			die_errno(tmp);
		tmp[i] = '/';
	}
	if (mkdir(tmp, 0755) < 0 && errno != EEXIST)
		die_errno(tmp);
}

/* Base directory for cached images. */
static void cache_root(char *out, size_t outlen)
{
	const char *env = getenv("MINICTR_IMAGE_DIR");
	const char *xdg = getenv("XDG_CACHE_HOME");
	const char *home = getenv("HOME");

	if (env != NULL && env[0] != '\0') {
		snprintf(out, outlen, "%s", env);
		return;
	}
	if (xdg != NULL && xdg[0] != '\0') {
		snprintf(out, outlen, "%s/minictr/images", xdg);
		return;
	}
	if (home != NULL && home[0] != '\0') {
		snprintf(out, outlen, "%s/.cache/minictr/images", home);
		return;
	}
	snprintf(out, outlen, "/tmp/minictr/images");
}

static void detect_arch(char *out, size_t outlen)
{
	struct utsname u;

	if (uname(&u) < 0)
		die_errno("uname");
	snprintf(out, outlen, "%.*s", (int)(outlen - 1), u.machine);
}

/*
 * Alpine publishes releases under the major.minor branch (v3.25), not the full
 * patch version (v3.25.0), so the download URL needs the shortened form.
 */
static void branch_of(const char *version, char *out, size_t outlen)
{
	char tmp[64];
	char *second;

	snprintf(tmp, sizeof(tmp), "%s", version);
	second = strchr(tmp, '.');
	if (second != NULL) {
		second = strchr(second + 1, '.');
		if (second != NULL)
			*second = '\0';
	}
	snprintf(out, outlen, "%.*s", (int)(outlen - 1), tmp);
}

/* The pinned digest for this name/version/arch, or NULL. */
static const char *pinned_digest(const char *name, const char *version,
				 const char *arch)
{
	size_t i;

	for (i = 0; i < sizeof(pinned) / sizeof(pinned[0]); i++) {
		if (strcmp(pinned[i].name, name) == 0 &&
		    strcmp(pinned[i].version, version) == 0 &&
		    strcmp(pinned[i].arch, arch) == 0)
			return pinned[i].sha256;
	}
	return NULL;
}

static void download(const char *url, const char *dest)
{
	char *const curl[] = {
		"curl", "-fsSL", "--retry", "3", "-o", (char *)dest,
		(char *)url, NULL
	};
	char *const wget[] = {
		"wget", "-q", "-O", (char *)dest, (char *)url, NULL
	};
	int rc;

	fprintf(stderr, "minictr: downloading %s\n", url);
	rc = run_program(curl);
	if (rc == 0)
		return;
	if (rc != 127)
		die("download failed (curl)");

	rc = run_program(wget);
	if (rc == 0)
		return;
	if (rc == 127)
		die("neither curl nor wget is installed, cannot download the image");
	die("download failed (wget)");
}

/*
 * Verify the archive against a pinned digest. A mismatch is fatal: a corrupted
 * or substituted root filesystem must never become the container's "/".
 */
static void verify(const char *file, const char *expected)
{
	char digest[128];
	char *const argv[] = { "sha256sum", (char *)file, NULL };
	char *const shasum[] = { "shasum", "-a", "256", (char *)file, NULL };
	char *space;

	if (run_capture(argv, digest, sizeof(digest)) < 0) {
		if (run_capture(shasum, digest, sizeof(digest)) < 0) {
			fprintf(stderr,
				"minictr: warning: no sha256 tool found, "
				"skipping verification\n");
			return;
		}
	}
	space = strchr(digest, ' ');
	if (space != NULL)
		*space = '\0';

	if (strcmp(digest, expected) != 0) {
		unlink(file);
		fprintf(stderr, "minictr: checksum mismatch\n"
			"  expected %s\n  actual   %s\n", expected, digest);
		die("refusing to use a corrupted image");
	}
	fprintf(stderr, "minictr: checksum ok\n");
}

/* Unpack the archive into dest. Returns 0 if dest looks usable. */
static int unpack(const char *archive, const char *dest)
{
	char probe[PATH_MAX];
	struct stat st;
	char *const root_tar[] = {
		"tar", "-xzf", (char *)archive, "-C", (char *)dest, NULL
	};
	char *const user_tar[] = {
		"tar", "-xzf", (char *)archive, "-C", (char *)dest,
		"--no-same-owner", NULL
	};

	/*
	 * The tarball contains device nodes and setuid binaries. Only root can
	 * recreate those; as a normal user tar reports errors for them and
	 * carries on with the rest of the tree, which is what the demo needs.
	 */
	run_program(geteuid() == 0 ? root_tar : user_tar);

	path_printf(probe, sizeof(probe), "%s/bin/busybox", dest);
	return stat(probe, &st) == 0 ? 0 : -1;
}

/*
 * Resolve an image reference to a directory holding a ready root filesystem,
 * downloading and unpacking it on first use.
 */
char *image_resolve(const char *ref)
{
	char name[64];
	char version[64];
	char arch[128];
	char root[PATH_MAX];
	/* Each of these adds fixed suffixes to a PATH_MAX-sized root. */
	char dir[PATH_MAX + 256];
	char archive[PATH_MAX + 256];
	char staging[PATH_MAX + 288];
	char probe[PATH_MAX + 256];
	char url[1024];
	char part[PATH_MAX + 288];
	char branch[64];
	struct stat st;
	const char *digest;

	parse_ref(ref, name, sizeof(name), version, sizeof(version));
	detect_arch(arch, sizeof(arch));

	if (strcmp(name, "alpine") != 0) {
		fprintf(stderr, "minictr: unknown image '%s' "
			"(known images: alpine)\n", name);
		exit(2);
	}

	cache_root(root, sizeof(root));
	make_dirs(root);

	path_printf(dir, sizeof(dir), "%s/%s-%s-%s", root, name, version, arch);
	path_printf(probe, sizeof(probe), "%s/bin/busybox", dir);
	if (stat(probe, &st) == 0)
		return strdup(dir); /* already cached */

	path_printf(archive, sizeof(archive), "%s/%s-%s-%s.tgz", root, name,
		    version, arch);
	branch_of(version, branch, sizeof(branch));
	snprintf(url, sizeof(url), ALPINE_MIRROR, branch, arch, version, arch);

	if (stat(archive, &st) != 0) {
		/*
		 * Download beside the final name and rename afterwards: a partial
		 * archive must never be mistaken for a usable cached download.
		 */
		path_printf(part, sizeof(part), "%s.part", archive);
		unlink(part);
		download(url, part);
		if (rename(part, archive) < 0)
			die_errno("rename downloaded archive");
	}

	digest = pinned_digest(name, version, arch);
	if (digest != NULL)
		verify(archive, digest);
	else
		fprintf(stderr, "minictr: note: no pinned checksum for "
			"%s:%s on %s, using the download as-is\n",
			name, version, arch);

	/*
	 * Unpack into a staging directory and rename it into place, so an
	 * interrupted extraction never leaves a half-populated image behind.
	 */
	path_printf(staging, sizeof(staging), "%s.tmp.%d", dir, (int)getpid());
	unlink(staging);
	if (mkdir(staging, 0755) < 0)
		die_errno("mkdir staging image");
	if (unpack(archive, staging) < 0) {
		fprintf(stderr, "minictr: %s did not unpack into %s\n",
			archive, staging);
		die("image extraction failed");
	}
	if (rename(staging, dir) < 0)
		die_errno("rename image into place");

	fprintf(stderr, "minictr: image %s:%s ready at %s\n", name, version,
		dir);
	return strdup(dir);
}
