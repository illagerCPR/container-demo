/*
 * image.c - images: turn a reference into a directory holding a root filesystem.
 *
 * Three kinds of reference are understood:
 *
 *   alpine            a built-in named image, downloaded and verified
 *   ubuntu:24.04.5    the same, for a different distribution
 *   ./my-rootfs.tar.gz  a custom archive: unpacked once and cached by digest
 *   ./my-rootfs/        an existing directory, used in place
 *
 * The runtime itself knows nothing about HTTP or tarballs; this file is the
 * convenience layer around download/unpack. Downloads use curl (falling back to
 * wget) and unpacking uses tar, so the runtime needs no third-party libraries
 * while still offering a one-command path to a genuine Linux userland.
 *
 * Cache layout (default ~/.cache/minictr/images, see cache_root()):
 *
 *   alpine-3.25.0-x86_64/            extracted root filesystem
 *   alpine-3.25.0-x86_64.tgz         the downloaded archive
 *   ubuntu-24.04.5-amd64/
 *   custom-<sha256 prefix>/          a custom archive, keyed by its content
 */
#define _GNU_SOURCE
#include <dirent.h>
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

#define ALPINE_MIRROR \
	"https://dl-cdn.alpinelinux.org/alpine/v%s/releases/%s/alpine-minirootfs-%s-%s.tar.gz"
#define UBUNTU_MIRROR \
	"https://cdimage.ubuntu.com/ubuntu-base/releases/%s/release/ubuntu-base-%s-base-%s.tar.gz"

enum image_kind { KIND_ALPINE, KIND_UBUNTU };

/*
 * The images this build knows how to fetch, with their pinned digests. A
 * reference not listed here is rejected rather than downloaded unverified:
 * a root filesystem is the most security-sensitive thing this program handles.
 */
static const struct image_def {
	const char *name;    /* "alpine", "ubuntu" */
	const char *version; /* exact release */
	enum image_kind kind;
	const char *sha256;  /* pinned digest of the archive */
	const char *probe;   /* file that must exist for the image to be usable */
} images[] = {
	{"alpine", "3.25.0", KIND_ALPINE,
	 "2ca566adec81d9e0002c2a50366c3a139236bfc9b5763165fd02809613bab568",
	 "/bin/busybox"},
	{"ubuntu", "24.04.5", KIND_UBUNTU,
	 "e77b6f10c2590cef872b33ee9f635a0e3fd1f57fb074c0e52b5c7f56147a0c86",
	 "/bin/bash"},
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
 * patch version (v3.25.0); Ubuntu uses the major.minor too. The archive can
 * only be built for the architecture the host actually is, so the uname name
 * is translated into each project's spelling.
 */
static int arch_for(enum image_kind kind, const char *uname_arch, char *out,
		    size_t outlen)
{
	if (strcmp(uname_arch, "x86_64") == 0) {
		snprintf(out, outlen, "%s",
			 kind == KIND_ALPINE ? "x86_64" : "amd64");
		return 0;
	}
	if (strcmp(uname_arch, "aarch64") == 0 || strcmp(uname_arch, "arm64") == 0) {
		snprintf(out, outlen, "%s",
			 kind == KIND_ALPINE ? "aarch64" : "arm64");
		return 0;
	}
	return -1;
}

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

/* Look up a built-in image; a NULL version selects the default one. */
static const struct image_def *find_def(const char *name, const char *version,
					const char **supported)
{
	size_t i;

	for (i = 0; i < sizeof(images) / sizeof(images[0]); i++) {
		if (strcmp(images[i].name, name) != 0)
			continue;
		if (version == NULL || strcmp(images[i].version, version) == 0)
			return &images[i];
	}
	/* Build a list of what this build supports, for the error message. */
	static char list[256];
	size_t used = 0;

	list[0] = '\0';
	for (i = 0; i < sizeof(images) / sizeof(images[0]); i++) {
		int n = snprintf(list + used, sizeof(list) - used, "%s%s:%s",
				 used ? ", " : "", images[i].name,
				 images[i].version);
		if (n > 0)
			used += (size_t)n;
	}
	*supported = list;
	return NULL;
}

/* arch is already translated into this project's spelling by the caller. */
static void build_url(const struct image_def *def, const char *version,
		      const char *arch, char *out, size_t outlen)
{
	char branch[64];

	branch_of(version, branch, sizeof(branch));

	switch (def->kind) {
	case KIND_ALPINE:
		snprintf(out, outlen, ALPINE_MIRROR, branch, arch, version, arch);
		break;
	case KIND_UBUNTU:
		snprintf(out, outlen, UBUNTU_MIRROR, branch, version, arch);
		break;
	}
}

/* Split "alpine:3.25.0" into name and version; version is optional. */
static void parse_ref(const char *ref, char *name, size_t name_len,
		      char *version, size_t version_len)
{
	const char *colon = strchr(ref, ':');
	size_t n;

	version[0] = '\0';
	if (colon == NULL) {
		snprintf(name, name_len, "%.*s", (int)(name_len - 1), ref);
		return;
	}
	n = (size_t)(colon - ref);
	if (n >= name_len)
		n = name_len - 1;
	memcpy(name, ref, n);
	name[n] = '\0';
	snprintf(version, version_len, "%s", colon + 1);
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

/* Hex digest of a file, or an empty string when no sha256 tool is available. */
static void file_digest(const char *file, char *out, size_t outlen)
{
	char *const sha256sum[] = { "sha256sum", (char *)file, NULL };
	char *const shasum[] = { "shasum", "-a", "256", (char *)file, NULL };
	char *space;

	out[0] = '\0';
	if (run_capture(sha256sum, out, outlen) < 0 &&
	    run_capture(shasum, out, outlen) < 0)
		return;
	space = strchr(out, ' ');
	if (space != NULL)
		*space = '\0';
}

/*
 * Verify a downloaded archive against its pinned digest. A mismatch is fatal:
 * a corrupted or substituted root filesystem must never become the
 * container's "/", and the archive is removed so a retry re-downloads it.
 */
static void verify(const char *file, const char *expected)
{
	char digest[128];

	file_digest(file, digest, sizeof(digest));
	if (digest[0] == '\0') {
		fprintf(stderr, "minictr: warning: no sha256 tool found, "
			"skipping verification\n");
		return;
	}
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
	DIR *dir;
	struct dirent *ent;
	int nonempty = 0;

	/*
	 * The tarball contains device nodes and setuid binaries. Only root can
	 * recreate those; as a normal user tar reports errors for them and
	 * carries on with the rest of the tree, which is what the demo needs.
	 */
	run_program(geteuid() == 0 ? root_tar : user_tar);

	path_printf(probe, sizeof(probe), "%s/bin", dest);
	if (stat(probe, &st) == 0)
		return 0; /* every real rootfs has /bin */

	dir = opendir(dest);
	if (dir == NULL)
		return -1;
	while ((ent = readdir(dir)) != NULL) {
		if (strcmp(ent->d_name, ".") != 0 &&
		    strcmp(ent->d_name, "..") != 0) {
			nonempty = 1;
			break;
		}
	}
	closedir(dir);
	return nonempty ? 0 : -1;
}

/*
 * Unpack an archive into its final place through a staging directory, so an
 * interrupted extraction never leaves something that later looks valid.
 */
static void extract_into(const char *archive, const char *dir)
{
	char staging[PATH_MAX + 288];

	path_printf(staging, sizeof(staging), "%s.tmp.%d", dir, (int)getpid());
	unlink(staging);
	if (mkdir(staging, 0755) < 0 && errno != EEXIST)
		die_errno("mkdir staging image");
	if (unpack(archive, staging) < 0) {
		fprintf(stderr, "minictr: %s did not unpack into %s\n",
			archive, staging);
		die("image extraction failed");
	}
	if (rename(staging, dir) < 0)
		die_errno("rename image into place");
}

/*
 * A custom root filesystem given as an archive. It is cached by content digest,
 * so the same tarball always maps to the same cache entry and a different one
 * never overwrites it.
 */
static char *custom_archive(const char *archive)
{
	char root[PATH_MAX];
	char digest[128];
	char dir[PATH_MAX + 288];
	char key[32];
	struct stat st;

	file_digest(archive, digest, sizeof(digest));
	if (digest[0] != '\0') {
		snprintf(key, sizeof(key), "%.16s", digest);
	} else {
		/* No sha256 tool: fall back to the name plus modification time. */
		if (stat(archive, &st) < 0)
			die_errno(archive);
		snprintf(key, sizeof(key), "m%lx", (unsigned long)st.st_mtime);
	}


	cache_root(root, sizeof(root));
	make_dirs(root);
	path_printf(dir, sizeof(dir), "%s/custom-%s", root, key);
	if (stat(dir, &st) == 0)
		return strdup(dir);

	fprintf(stderr, "minictr: unpacking custom rootfs %s\n", archive);
	extract_into(archive, dir);
	fprintf(stderr, "minictr: custom image ready at %s\n", dir);
	return strdup(dir);
}

/*
 * Resolve any image reference to a directory holding a ready root filesystem,
 * downloading, verifying and unpacking it on first use.
 */
char *image_resolve(const char *ref)
{
	char name[64];
	char version[64];
	char arch[64];
	char root[PATH_MAX];
	char dir[PATH_MAX + 288];
	char archive[PATH_MAX + 288];
	char part[PATH_MAX + 296];
	char probe[PATH_MAX + 288];
	char url[1024];
	struct stat st;
	const struct image_def *def;
	const char *supported = "";

	/* An existing directory is used as-is, and an archive is unpacked. */
	if (stat(ref, &st) == 0) {
		if (S_ISDIR(st.st_mode))
			return strdup(ref);
		if (S_ISREG(st.st_mode))
			return custom_archive(ref);
	}

	parse_ref(ref, name, sizeof(name), version, sizeof(version));
	def = find_def(name, version[0] ? version : NULL, &supported);
	if (def == NULL) {
		fprintf(stderr, "minictr: unknown image '%s'%s%s\n"
			"supported images: %s\n", name,
			version[0] ? ": " : "",
			version[0] ? version : "", supported);
		exit(2);
	}

	detect_arch(arch, sizeof(arch));
	if (arch_for(def->kind, arch, arch, sizeof(arch)) < 0)
		die("unsupported architecture for this image");

	cache_root(root, sizeof(root));
	make_dirs(root);
	path_printf(dir, sizeof(dir), "%s/%s-%s-%s", root, def->name,
		    def->version, arch);
	if (stat(dir, &st) == 0)
		return strdup(dir); /* already cached */

	path_printf(archive, sizeof(archive), "%s/%s-%s-%s.tgz", root,
		    def->name, def->version, arch);
	build_url(def, def->version, arch, url, sizeof(url));

	if (stat(archive, &st) != 0) {
		/*
		 * Download beside the final name and rename afterwards: a partial
		 * archive must never look like a usable cached download.
		 */
		path_printf(part, sizeof(part), "%s.part", archive);
		unlink(part);
		download(url, part);
		if (rename(part, archive) < 0)
			die_errno("rename downloaded archive");
	}

	verify(archive, def->sha256);
	extract_into(archive, dir);

	path_printf(probe, sizeof(probe), "%s%s", dir, def->probe);
	if (stat(probe, &st) != 0) {
		fprintf(stderr, "minictr: image is missing %s\n", def->probe);
		die("image is not usable");
	}
	fprintf(stderr, "minictr: image %s:%s ready at %s\n", def->name,
		def->version, dir);
	return strdup(dir);
}

/* Print the cache contents, one per line. */
void image_list(void)
{
	char root[PATH_MAX];
	DIR *dir;
	struct dirent *ent;

	cache_root(root, sizeof(root));
	dir = opendir(root);
	if (dir == NULL) {
		fprintf(stderr, "minictr: no cached images in %s\n", root);
		return;
	}
	while ((ent = readdir(dir)) != NULL) {
		if (ent->d_name[0] == '.')
			continue;
		if (strstr(ent->d_name, ".tgz") != NULL ||
		    strstr(ent->d_name, ".part") != NULL ||
		    strstr(ent->d_name, ".tmp.") != NULL)
			continue;
		printf("%s\n", ent->d_name);
	}
	closedir(dir);
}
