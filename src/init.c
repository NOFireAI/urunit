// Copyright (c) 2023-2026, Nubificus LTD
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//     http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

// Early userspace of a generic container boot.
//
// urunc boots an unmodified OCI image with a host kernel and an initrd that
// holds this binary. The kernel runs it as PID 1, as /init. It mounts the
// container root at /newroot, prepares it and switches to it. Then it
// becomes the supervisor of the application in the same process.
//
// A failed step that the workload depends on ends the boot: PID 1 exits and
// the kernel panics. urunc passes panic=-1, so the guest resets and the
// monitor exits. On Vz, which boots a reset guest again, it passes panic=0
// and the guest stops. The container fails instead of hanging. The clock,
// the host name, the embedded program, the network files and cgroup2 are
// logged and skipped when they fail.
//
// The root is the first of:
//
// - /urunc-rootfs-lower: the read-only disk it names, found by serial. A
//   root on the kernel command line next to it is refused.
// - root=, rootfstype= and rootflags= on the kernel command line. hull
//   names the virtiofs tag rootfs this way.
// - hull's block rootfs /dev/vda (ext4), when hull's files are present.
//
// The root is mounted under an overlay with /urunc-rootfs-lower,
// /urunc-overlay or /urunc-rootfs-upper, and directly otherwise.
// /urunc-rootfs-upper names the upper layer: a disk, the virtiofs tag
// rootfs-upper, or a tmpfs without the marker.
//
// hull's files are /urunc-cmd and /urunc-env. hull writes them on every
// container boot, and a Linux host writes neither. A Linux host appends
// /urunit.conf to the initrd, and the /urunc-rootfs-* markers and
// /urunc-mounts for an overlay-block root. hull has no bind mounts to
// prepare the root with, so it appends the other /urunc-* files too. A step
// named after a file runs only when that file is present.
//
//   /proc /sys /dev    mount
//   /urunc-epoch       set the clock
//   /urunc-hostname    set the host name
//   /urunc-rosetta     register Rosetta
//   root               see above
//   /urunc-env         exported
//   /newroot/tmp       a tmpfs 1777 with /urunit.conf and no hull files,
//                      chmod 1777 otherwise
//   network files      /urunc-resolv.conf, /urunc-hosts and /urunc-hostname
//                      into /newroot/etc. With hull's files and no
//                      /urunc-resolv.conf, the resolver lines of
//                      /proc/net/pnp.
//   default /etc/hosts when the image and hull provide none
//   /urunc-mounts      virtiofs mounts
//   /run/urunc         copy of this binary, an urunit-agent symlink and a
//                      copy of /urunit.conf, which URUNIT_CONFIG names
//   /dev /proc /sys    moved into /newroot, with devpts, /dev/shm and the
//                      links to /proc/self/fd, logged when one fails
//   cgroup2            /newroot/sys/fs/cgroup, logged when it fails
//   URUNIT_POWEROFF    set with hull's files, unless already set
//   command            /urunc-cmd or argv, bare names looked up in /newroot
//   switch_root        /newroot
//
// /tmp and the network files come before the exports, so an export over
// /tmp or /etc receives neither the chmod nor the files. The binary is
// staged after the exports, so an export over /run cannot hide it.

#define _GNU_SOURCE

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <unistd.h>

#include "sysops.h"
#include "urunit.h"

#define INIT_NEWROOT "/newroot"
#define INIT_LOWERROOT "/lowerroot"
#define INIT_OVERLAY_DIR "/run/urunc-overlay"
#define INIT_BINFMT_DIR "/proc/sys/fs/binfmt_misc"

// The binfmt_misc record that runs amd64 ELF binaries with Rosetta. It is
// text: the kernel decodes the \x escapes itself. The F flag opens the
// interpreter at registration, so it survives switch_root.
static const char init_rosetta_register[] =
	":rosetta:M::"
	"\\x7fELF\\x02\\x01\\x01\\x00\\x00\\x00\\x00\\x00\\x00\\x00\\x00\\x00"
	"\\x02\\x00\\x3e\\x00"
	":"
	"\\xff\\xff\\xff\\xff\\xff\\xfe\\xfe\\x00\\xff\\xff\\xff\\xff\\xff\\xff"
	"\\xff\\xff\\xfe\\xff\\xff\\xff"
	":/mnt/rosetta/rosetta:OCF";

static const char *const init_path_dirs[] = {
	"/usr/local/sbin", "/usr/local/bin", "/usr/sbin",
	"/usr/bin",        "/sbin",          "/bin",
};

struct init_ctx {
	const struct sysops *ops;
	const char *prefix;
	// Whether hull's files, /urunc-cmd or /urunc-env, are in the initrd.
	int hull;
};

static void init_log(const struct init_ctx *c, const char *fmt, ...)
	__attribute__((format(printf, 2, 3)));

static void init_log(const struct init_ctx *c, const char *fmt, ...)
{
	char msg[512];
	va_list ap;

	va_start(ap, fmt);
	vsnprintf(msg, sizeof(msg), fmt, ap);
	va_end(ap);
	c->ops->log("%s%s\n", c->prefix, msg);
}

// Logs msg with errno when rc reports a failure. Returns non-zero when it
// does, and the caller ends the boot.
static int init_failed(const struct init_ctx *c, int rc, const char *msg)
{
	if (rc == 0)
		return 0;
	init_log(c, "%s: %s", msg, strerror(errno));
	return 1;
}

static char *init_strndup(const char *s, size_t n)
{
	char *d = malloc(n + 1);

	if (d == NULL)
		return NULL;
	memcpy(d, s, n);
	d[n] = '\0';
	return d;
}

// Returns the contents of path, or NULL when it is absent. The test of the
// scripts was [ -f path ].
static char *init_slurp(const struct init_ctx *c, const char *path,
			size_t *len)
{
	size_t n = 0;
	char *buf = c->ops->read_file(path, &n);

	if (len != NULL)
		*len = buf != NULL ? n : 0;
	return buf;
}

static int init_exists(const struct init_ctx *c, const char *path)
{
	char *buf = init_slurp(c, path, NULL);
	int found = buf != NULL;

	free(buf);
	return found;
}

// Returns whether path is present and not empty, the [ -s path ] test.
static int init_nonempty(const struct init_ctx *c, const char *path)
{
	size_t len;
	char *buf = init_slurp(c, path, &len);
	int found = buf != NULL && len > 0;

	free(buf);
	return found;
}

int init_parse_cmdline_root(const char *cmdline, char **root, char **fstype,
			    char **flags)
{
	static const struct {
		const char *key;
		size_t len;
	} keys[] = {
		{ "root=", 5 },
		{ "rootfstype=", 11 },
		{ "rootflags=", 10 },
	};
	char **out[3];
	const char *p = cmdline;
	size_t i;

	out[0] = root;
	out[1] = fstype;
	out[2] = flags;
	for (i = 0; i < 3; i++)
		*out[i] = NULL;
	if (p == NULL)
		return 0;

	while (*p != '\0') {
		const char *start;
		size_t n;

		while (*p == ' ' || *p == '\t' || *p == '\n')
			p++;
		start = p;
		while (*p != '\0' && *p != ' ' && *p != '\t' && *p != '\n')
			p++;
		n = (size_t)(p - start);
		if (n == 0)
			break;
		if (n == 2 && start[0] == '-' && start[1] == '-')
			break;
		for (i = 0; i < 3; i++) {
			if (n < keys[i].len ||
			    strncmp(start, keys[i].key, keys[i].len) != 0)
				continue;
			// A later parameter overrides an earlier one.
			free(*out[i]);
			*out[i] = init_strndup(start + keys[i].len,
					       n - keys[i].len);
			if (*out[i] == NULL)
				return -1;
			break;
		}
	}
	return 0;
}

char **init_read_lines(const char *buf, size_t len)
{
	size_t count = 0;
	size_t i;
	size_t start = 0;
	size_t k = 0;
	char **lines;

	for (i = 0; i < len; i++)
		if (buf[i] == '\n')
			count++;
	if (len > 0 && buf[len - 1] != '\n')
		count++;

	lines = calloc(count + 1, sizeof(*lines));
	if (lines == NULL)
		return NULL;
	for (i = 0; i <= len && k < count; i++) {
		if (i < len && buf[i] != '\n')
			continue;
		lines[k] = init_strndup(buf + start, i - start);
		if (lines[k] == NULL) {
			init_free_lines(lines);
			return NULL;
		}
		k++;
		start = i + 1;
	}
	return lines;
}

void init_free_lines(char **lines)
{
	size_t i;

	if (lines == NULL)
		return;
	for (i = 0; lines[i] != NULL; i++)
		free(lines[i]);
	free(lines);
}

// Returns the next tab separated field of *p and moves *p past it. Runs of
// tabs count as one separator, as with IFS=<tab> in the shell. The field
// is NUL terminated in place.
static char *init_next_field(char **p)
{
	char *s = *p;
	char *start;

	while (*s == '\t')
		s++;
	if (*s == '\0')
		return NULL;
	start = s;
	while (*s != '\0' && *s != '\t')
		s++;
	if (*s == '\t')
		*s++ = '\0';
	*p = s;
	return start;
}

struct init_mount *init_parse_mounts_tsv(const char *buf, size_t len)
{
	char **lines = init_read_lines(buf, len);
	struct init_mount *mounts;
	size_t i;
	size_t k = 0;

	if (lines == NULL)
		return NULL;
	for (i = 0; lines[i] != NULL; i++)
		;
	mounts = calloc(i + 1, sizeof(*mounts));
	if (mounts == NULL) {
		init_free_lines(lines);
		return NULL;
	}
	for (i = 0; lines[i] != NULL; i++) {
		char *p = lines[i];
		char *tag = init_next_field(&p);
		char *dest = init_next_field(&p);
		char *mode = init_next_field(&p);

		if (tag == NULL || dest == NULL)
			continue;
		mounts[k].tag = strdup(tag);
		mounts[k].dest = strdup(dest);
		mounts[k].ro = mode != NULL && strcmp(mode, "ro") == 0;
		if (mounts[k].tag == NULL || mounts[k].dest == NULL) {
			free(mounts[k].tag);
			free(mounts[k].dest);
			mounts[k].tag = NULL;
			init_free_mounts(mounts);
			init_free_lines(lines);
			return NULL;
		}
		k++;
	}
	init_free_lines(lines);
	return mounts;
}

void init_free_mounts(struct init_mount *mounts)
{
	size_t i;

	if (mounts == NULL)
		return;
	for (i = 0; mounts[i].tag != NULL; i++) {
		free(mounts[i].tag);
		free(mounts[i].dest);
	}
	free(mounts);
}

static int init_has_prefix(const char *s, const char *prefix)
{
	return strncmp(s, prefix, strlen(prefix)) == 0;
}

char *init_pnp_resolv(const char *buf, size_t len)
{
	char **lines = init_read_lines(buf, len);
	char *out;
	size_t used = 0;
	size_t i;
	int nameserver = 0;

	if (lines == NULL)
		return NULL;
	out = malloc(len + 2);
	if (out == NULL) {
		init_free_lines(lines);
		return NULL;
	}
	// Only the resolver lines are taken. pnp also carries "bootserver"
	// and a "#PROTO:" line.
	for (i = 0; lines[i] != NULL; i++) {
		size_t n = strlen(lines[i]);

		if (init_has_prefix(lines[i], "nameserver"))
			nameserver = 1;
		else if (!init_has_prefix(lines[i], "domain") &&
			 !init_has_prefix(lines[i], "search"))
			continue;
		memcpy(out + used, lines[i], n);
		used += n;
		out[used++] = '\n';
	}
	out[used] = '\0';
	init_free_lines(lines);
	if (!nameserver) {
		free(out);
		return NULL;
	}
	return out;
}

char *init_resolve_command(const struct sysops *ops, const char *newroot,
			   const char *cmd)
{
	size_t i;

	if (cmd[0] == '/' || cmd[0] == '\0')
		return strdup(cmd);
	for (i = 0; i < sizeof(init_path_dirs) / sizeof(init_path_dirs[0]);
	     i++) {
		const char *dir = init_path_dirs[i];
		size_t n = strlen(newroot) + strlen(dir) + strlen(cmd) + 2;
		char *path = malloc(n);
		int found;

		if (path == NULL)
			return NULL;
		snprintf(path, n, "%s%s/%s", newroot, dir, cmd);
		found = ops->access_x(path) == 0;
		free(path);
		if (found) {
			n = strlen(dir) + strlen(cmd) + 2;
			path = malloc(n);
			if (path != NULL)
				snprintf(path, n, "%s/%s", dir, cmd);
			return path;
		}
	}
	return strdup(cmd);
}

int init_env_export(const struct sysops *ops, const char *buf)
{
	char **lines = init_read_lines(buf, strlen(buf));
	size_t i;
	int rc = 0;

	if (lines == NULL)
		return -1;
	for (i = 0; lines[i] != NULL; i++) {
		char *eq;

		if (lines[i][0] == '\0' || lines[i][0] == '#')
			continue;
		eq = strchr(lines[i], '=');
		if (eq == NULL || eq == lines[i])
			continue;
		*eq = '\0';
		if (ops->setenv(lines[i], eq + 1) != 0)
			rc = -1;
	}
	init_free_lines(lines);
	return rc;
}

char *init_mount_opts(const char *opts, unsigned long *flags)
{
	static const struct {
		const char *name;
		unsigned long set;
		unsigned long clear;
	} known[] = {
		{ "ro", MS_RDONLY, 0 },
		{ "rw", 0, MS_RDONLY },
		{ "nosuid", MS_NOSUID, 0 },
		{ "nodev", MS_NODEV, 0 },
		{ "noexec", MS_NOEXEC, 0 },
		{ "sync", MS_SYNCHRONOUS, 0 },
		{ "dirsync", MS_DIRSYNC, 0 },
		{ "noatime", MS_NOATIME, 0 },
		{ "nodiratime", MS_NODIRATIME, 0 },
		{ "relatime", MS_RELATIME, 0 },
	};
	char *data;
	size_t used = 0;
	const char *p = opts;

	if (opts == NULL)
		return NULL;
	data = malloc(strlen(opts) + 1);
	if (data == NULL)
		return NULL;
	while (*p != '\0') {
		const char *end = strchr(p, ',');
		size_t n = end != NULL ? (size_t)(end - p) : strlen(p);
		size_t i;

		for (i = 0; i < sizeof(known) / sizeof(known[0]); i++) {
			if (strlen(known[i].name) == n &&
			    strncmp(p, known[i].name, n) == 0)
				break;
		}
		if (i < sizeof(known) / sizeof(known[0])) {
			*flags |= known[i].set;
			*flags &= ~known[i].clear;
		} else if (n > 0) {
			if (used > 0)
				data[used++] = ',';
			memcpy(data + used, p, n);
			used += n;
		}
		p += n;
		if (*p == ',')
			p++;
	}
	data[used] = '\0';
	if (used == 0) {
		free(data);
		return NULL;
	}
	return data;
}

// Returns whether s is a disk serial as hull assigns them (disk<N>): not
// empty, at most the 20 bytes virtio-blk carries, and nothing that could
// break a marker field.
static int init_valid_serial(const char *s, size_t n)
{
	size_t i;

	if (n == 0 || n > 20)
		return 0;
	for (i = 0; i < n; i++) {
		char ch = s[i];

		if (!((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
		      (ch >= '0' && ch <= '9') || ch == '.' || ch == '_' ||
		      ch == '-'))
			return 0;
	}
	return 1;
}

// Returns the length of line without trailing white space.
static size_t init_trimmed_len(const char *line)
{
	size_t n = strlen(line);

	while (n > 0 && (line[n - 1] == '\n' || line[n - 1] == '\r' ||
			 line[n - 1] == ' ' || line[n - 1] == '\t'))
		n--;
	return n;
}

int init_parse_lower(const char *line, char **serial, char **fstype)
{
	size_t n = init_trimmed_len(line);
	const char *rest;
	const char *colon;
	size_t i;

	if (n < 6 || strncmp(line, "block:", 6) != 0)
		return -1;
	rest = line + 6;
	colon = memchr(rest, ':', n - 6);
	if (colon == NULL ||
	    !init_valid_serial(rest, (size_t)(colon - rest)) ||
	    colon + 1 == line + n)
		return -1;
	for (i = (size_t)(colon + 1 - line); i < n; i++)
		if (!((line[i] >= 'a' && line[i] <= 'z') ||
		      (line[i] >= '0' && line[i] <= '9')))
			return -1;
	*serial = init_strndup(rest, (size_t)(colon - rest));
	*fstype = init_strndup(colon + 1, (size_t)(line + n - colon - 1));
	if (*serial == NULL || *fstype == NULL) {
		free(*serial);
		free(*fstype);
		*serial = NULL;
		*fstype = NULL;
		return -1;
	}
	return 0;
}

int init_parse_upper(const char *line, enum init_upper_kind *kind,
		     char **serial)
{
	size_t n = init_trimmed_len(line);

	*serial = NULL;
	if (n == 0) {
		*kind = INIT_UPPER_TMPFS;
		return 0;
	}
	if (n == 8 && strncmp(line, "virtiofs", 8) == 0) {
		*kind = INIT_UPPER_VIRTIOFS;
		return 0;
	}
	if (n == 5 && strncmp(line, "block", 5) == 0) {
		*kind = INIT_UPPER_BLOCK;
		return 0;
	}
	if (n > 6 && strncmp(line, "block:", 6) == 0 &&
	    init_valid_serial(line + 6, n - 6)) {
		*serial = init_strndup(line + 6, n - 6);
		if (*serial == NULL)
			return -1;
		*kind = INIT_UPPER_BLOCK;
		return 0;
	}
	return -1;
}

// hull knows the serial of every disk it attaches, so nothing here depends
// on the order the guest probed them in. The kernel cuts the serial at 20
// bytes and drops the NUL padding; virtio probing is done before init runs,
// and the retries only cover a slow disk.
char *init_dev_by_serial(const struct sysops *ops, const char *serial,
			 int tries)
{
	char path[64];
	char dev[16];
	int t;
	char d;

	for (t = 0; t < tries; t++) {
		if (t > 0)
			ops->nap(100);
		for (d = 'a'; d <= 'z'; d++) {
			size_t len = 0;
			char *got;
			int match;

			snprintf(path, sizeof(path), "/sys/block/vd%c/serial", d);
			got = ops->read_file(path, &len);
			if (got == NULL)
				continue;
			while (len > 0 && (got[len - 1] == '\n' ||
					   got[len - 1] == ' '))
				got[--len] = '\0';
			match = strcmp(got, serial) == 0;
			free(got);
			snprintf(dev, sizeof(dev), "/dev/vd%c", d);
			if (match && ops->exists(dev) == 0)
				return strdup(dev);
		}
	}
	return NULL;
}

static void init_set_clock(const struct init_ctx *c)
{
	size_t len;
	char *buf = init_slurp(c, "/urunc-epoch", &len);
	time_t epoch = 0;
	size_t i;

	if (buf == NULL)
		return;
	// $(cat) dropped the trailing newlines.
	while (len > 0 && buf[len - 1] == '\n')
		len--;
	for (i = 0; i < len; i++) {
		if (buf[i] < '0' || buf[i] > '9')
			break;
		epoch = epoch * 10 + (buf[i] - '0');
	}
	free(buf);
	// 18 digits cannot overflow a 64-bit time_t.
	if (len == 0 || len > 18 || i != len) {
		init_log(c, "ignoring a malformed /urunc-epoch");
		return;
	}
	// A clock that cannot be set does not stop the boot.
	if (c->ops->set_clock(epoch) != 0)
		init_log(c, "could not set the clock: %s", strerror(errno));
}

// Sets the kernel's host name from /urunc-hostname, up to the first blank.
// The kernel takes it from ip= on a static network only; with ip=dhcp or no
// network it is the address or "(none)". A name the kernel refuses does not
// stop the boot.
static void init_set_hostname(const struct init_ctx *c)
{
	size_t len;
	char *buf = init_slurp(c, "/urunc-hostname", &len);
	size_t n = 0;

	if (buf == NULL)
		return;
	while (n < len && buf[n] != '\n' && buf[n] != ' ' && buf[n] != '\t')
		n++;
	if (n == 0 || n > 64)
		init_log(c, "ignoring a malformed /urunc-hostname");
	else if (c->ops->set_hostname(buf, n) != 0)
		init_log(c, "could not set the host name: %s", strerror(errno));
	free(buf);
}

static int init_rosetta(const struct init_ctx *c)
{
	const struct sysops *ops = c->ops;

	if (!init_exists(c, "/urunc-rosetta"))
		return 0;
	ops->mkdir_p("/mnt/rosetta", 0755);
	ops->mkdir_p(INIT_BINFMT_DIR, 0755);
	if (init_failed(c, ops->mount("rosetta", "/mnt/rosetta", "virtiofs", 0,
				      NULL),
			"could not mount the rosetta share"))
		return 1;
	if (init_failed(c, ops->mount("none", INIT_BINFMT_DIR, "binfmt_misc",
				      0, NULL),
			"could not mount binfmt_misc"))
		return 1;
	if (init_failed(c, ops->write_file(INIT_BINFMT_DIR "/register",
					   init_rosetta_register,
					   strlen(init_rosetta_register)),
			"could not register the rosetta handler"))
		return 1;
	ops->umount(INIT_BINFMT_DIR);
	return 0;
}

// The upper layer of the overlay: what to mount on /run/urunc-overlay.
struct init_upper {
	const char *src;
	const char *type;
	const char *what;
};

static const struct init_upper init_upper_tmpfs = { "tmpfs", "tmpfs",
						    "tmpfs" };

// Mounts the root at /newroot, under an overlay with the upper layer upper
// when overlay is set. A direct mount after a failed overlay would let the
// guest write into the root itself, so a failed overlay ends the boot too.
static int init_mount_root(const struct init_ctx *c, const char *root,
			   const char *fstype, const char *opts, int overlay,
			   const struct init_upper *upper)
{
	const struct sysops *ops = c->ops;
	const char *lower = overlay ? INIT_LOWERROOT : INIT_NEWROOT;
	unsigned long flags = 0;
	char *data = init_mount_opts(opts, &flags);
	char msg[256];
	int rc;

	ops->mkdir_p(lower, 0755);
	rc = ops->mount(root, lower, fstype, flags, data);
	if (rc != 0) {
		snprintf(msg, sizeof(msg), "could not mount %s root %s", fstype,
			 root);
		init_failed(c, rc, msg);
		free(data);
		return 1;
	}
	if (!overlay) {
		free(data);
		return 0;
	}

	ops->mkdir_p(INIT_NEWROOT, 0755);
	ops->mkdir_p(INIT_OVERLAY_DIR, 0755);
	free(data);
	rc = ops->mount(upper->src, INIT_OVERLAY_DIR, upper->type, 0, NULL);
	if (rc != 0) {
		snprintf(msg, sizeof(msg), "could not mount the %s upper layer",
			 upper->what);
		init_failed(c, rc, msg);
		return 1;
	}
	ops->mkdir_p(INIT_OVERLAY_DIR "/upper", 0755);
	ops->mkdir_p(INIT_OVERLAY_DIR "/work", 0755);
	rc = ops->mount("overlay", INIT_NEWROOT, "overlay", 0,
			"lowerdir=" INIT_LOWERROOT
			",upperdir=" INIT_OVERLAY_DIR "/upper"
			",workdir=" INIT_OVERLAY_DIR "/work");
	if (rc != 0) {
		snprintf(msg, sizeof(msg), "could not mount the overlay over %s",
			 root);
		init_failed(c, rc, msg);
		return 1;
	}
	return 0;
}

// Copies this binary and urunit.conf into /newroot/run/urunc. switch_root
// deletes the initramfs, so nothing may stay there.
static int init_stage(const struct init_ctx *c)
{
	const struct sysops *ops = c->ops;
	char bin[64];
	char conf[64];

	snprintf(bin, sizeof(bin), INIT_NEWROOT "%s", URUNIT_STAGED_BIN);
	snprintf(conf, sizeof(conf), INIT_NEWROOT "%s", URUNIT_STAGED_CONF);

	if (init_failed(c, ops->mkdir_p(INIT_NEWROOT "/run/urunc", 0755),
			"could not create " INIT_NEWROOT "/run/urunc"))
		return 1;
	// /proc/self/exe is the binary that runs now. It has to be read
	// before /proc moves into the new root.
	if (init_failed(c, ops->copy_file("/proc/self/exe", bin, 0755),
			"could not copy urunit into the new root"))
		return 1;
	if (init_failed(c, ops->symlink("urunit", INIT_NEWROOT
				       "/run/urunc/urunit-agent"),
			"could not link urunit-agent to urunit"))
		return 1;

	if (!init_exists(c, "/urunit.conf")) {
		// hull carries the environment in /urunc-env instead.
		if (!c->hull)
			init_log(c, "no urunit.conf in the initrd; urunit runs "
				    "the command as root with no environment");
		return 0;
	}
	if (init_failed(c, ops->copy_file("/urunit.conf", conf, 0600),
			"could not copy urunit.conf into the new root"))
		return 1;
	return init_failed(c, ops->setenv("URUNIT_CONFIG", URUNIT_STAGED_CONF),
			   "could not set URUNIT_CONFIG");
}

// Prepares /newroot/tmp:
// - A Linux host boot (urunit.conf, no hull files) gets an empty tmpfs, as
//   urunit mounted before the early init existed.
// - Every other boot, including hull, keeps the image's /tmp and sets it to a
//   mode of 1777, which containers expect. Images unpacked on macOS often
//   have a 0755 /tmp. A chmod that fails is logged.
// hull's urunit.conf only carries resource limits, so it does not change /tmp.
static int init_tmp(const struct init_ctx *c)
{
	const struct sysops *ops = c->ops;

	if (init_failed(c, ops->mkdir_p(INIT_NEWROOT "/tmp", 0755),
			"could not create " INIT_NEWROOT "/tmp"))
		return 1;
	if (init_exists(c, "/urunit.conf") && !c->hull)
		return init_failed(c, ops->mount("tmpfs", INIT_NEWROOT "/tmp",
						 "tmpfs", MS_NOSUID | MS_NODEV,
						 "mode=1777"),
				   "could not mount a tmpfs on " INIT_NEWROOT
				   "/tmp");
	if (ops->chmod(INIT_NEWROOT "/tmp", 01777) != 0)
		init_log(c, "could not set the mode of " INIT_NEWROOT "/tmp: %s",
			 strerror(errno));
	return 0;
}

// Mounts every virtiofs export of /urunc-mounts under /newroot.
static int init_extra_mounts(const struct init_ctx *c)
{
	const struct sysops *ops = c->ops;
	size_t len;
	char *buf = init_slurp(c, "/urunc-mounts", &len);
	struct init_mount *mounts;
	size_t i;
	int rc = 0;

	if (buf == NULL)
		return 0;
	mounts = init_parse_mounts_tsv(buf, len);
	free(buf);
	if (mounts == NULL)
		return init_failed(c, -1, "could not parse /urunc-mounts");

	for (i = 0; mounts[i].tag != NULL && rc == 0; i++) {
		const char *sep = mounts[i].dest[0] == '/' ? "" : "/";
		size_t n = strlen(INIT_NEWROOT) + strlen(mounts[i].dest) + 2;
		char *dst = malloc(n);
		char msg[256];

		if (dst == NULL) {
			rc = init_failed(c, -1, "out of memory");
			break;
		}
		snprintf(dst, n, INIT_NEWROOT "%s%s", sep, mounts[i].dest);
		ops->mkdir_p(dst, 0755);
		snprintf(msg, sizeof(msg), "could not mount export %s at %s",
			 mounts[i].tag, mounts[i].dest);
		rc = init_failed(c, ops->mount(mounts[i].tag, dst, "virtiofs",
					       mounts[i].ro ? MS_RDONLY : 0,
					       NULL),
				 msg);
		free(dst);
	}
	init_free_mounts(mounts);
	return rc;
}

// Installs the network files that Linux hosts bind-mount into the root. With
// hull's files and no /urunc-resolv.conf, the resolver comes from
// /proc/net/pnp. A Linux host's root keeps its own. A failure here never
// stops the boot.
static void init_network_files(const struct init_ctx *c)
{
	static const struct {
		const char *src;
		const char *dst;
	} files[] = {
		{ "/urunc-resolv.conf", INIT_NEWROOT "/etc/resolv.conf" },
		{ "/urunc-hosts", INIT_NEWROOT "/etc/hosts" },
		{ "/urunc-hostname", INIT_NEWROOT "/etc/hostname" },
	};
	const struct sysops *ops = c->ops;
	size_t n = sizeof(files) / sizeof(files[0]);
	int present[3];
	int any = 0;
	size_t i;

	for (i = 0; i < n; i++) {
		present[i] = init_nonempty(c, files[i].src);
		any |= present[i];
	}
	if (!any && !c->hull)
		return;

	ops->mkdir_p(INIT_NEWROOT "/etc", 0755);
	for (i = 0; i < n; i++) {
		if (present[i]) {
			if (ops->copy_file(files[i].src, files[i].dst, 0644))
				init_log(c, "could not copy %s: %s",
					 files[i].src, strerror(errno));
			continue;
		}
		// DHCP leaves the resolver in /proc/net/pnp. procfs reports
		// size 0 for that file, so its contents decide.
		if (i == 0 && c->hull) {
			size_t len;
			char *pnp = init_slurp(c, "/proc/net/pnp", &len);
			char *resolv = pnp != NULL ? init_pnp_resolv(pnp, len)
						   : NULL;

			if (resolv != NULL &&
			    ops->write_file(files[i].dst, resolv,
					    strlen(resolv)) != 0)
				init_log(c, "could not write %s: %s",
					 files[i].dst, strerror(errno));
			free(resolv);
			free(pnp);
		}
	}
	// hull archives these files as root-only. A workload that drops to
	// another user, such as apt's _apt, still has to read them.
	for (i = 0; i < n; i++)
		ops->chmod(files[i].dst, 0644);
}

// Writes an /etc/hosts with the loopback names when the image has none and
// hull sent none, as hull's vz-init script did. Without it nothing in the guest
// resolves localhost.
static void init_default_hosts(const struct init_ctx *c)
{
	const struct sysops *ops = c->ops;
	char buf[256];
	char *name;
	size_t len = 0;
	size_t i;
	int n;

	if (init_nonempty(c, "/urunc-hosts") ||
	    init_nonempty(c, INIT_NEWROOT "/etc/hosts"))
		return;
	name = init_slurp(c, "/proc/sys/kernel/hostname", &len);
	for (i = 0; name != NULL && i < len; i++) {
		if (name[i] == '\n' || name[i] == ' ' || name[i] == '\t') {
			name[i] = '\0';
			break;
		}
	}
	if (name != NULL && name[0] != '\0')
		n = snprintf(buf, sizeof(buf),
			     "127.0.0.1\tlocalhost\n"
			     "::1\tlocalhost ip6-localhost ip6-loopback\n"
			     "127.0.1.1\t%.64s\n", name);
	else
		n = snprintf(buf, sizeof(buf),
			     "127.0.0.1\tlocalhost\n"
			     "::1\tlocalhost ip6-localhost ip6-loopback\n");
	free(name);
	ops->mkdir_p(INIT_NEWROOT "/etc", 0755);
	if (ops->write_file(INIT_NEWROOT "/etc/hosts", buf, (size_t)n) != 0) {
		init_log(c, "could not write a default /etc/hosts: %s",
			 strerror(errno));
		return;
	}
	ops->chmod(INIT_NEWROOT "/etc/hosts", 0644);
}

// Links /dev/fd and the standard streams to /proc/self/fd. An OCI runtime
// makes these in every container and devtmpfs has none of them, so an image
// takes them for granted: a shell's <(...) opens /dev/fd/63, and an image
// that logs to /dev/stdout would write a regular file there instead. An
// image that uses none of them boots on without one.
static void init_dev_links(const struct init_ctx *c)
{
	static const struct {
		const char *target;
		const char *path;
	} links[] = {
		{ "/proc/self/fd", INIT_NEWROOT "/dev/fd" },
		{ "/proc/self/fd/0", INIT_NEWROOT "/dev/stdin" },
		{ "/proc/self/fd/1", INIT_NEWROOT "/dev/stdout" },
		{ "/proc/self/fd/2", INIT_NEWROOT "/dev/stderr" },
	};
	size_t i;

	for (i = 0; i < sizeof(links) / sizeof(links[0]); i++)
		if (c->ops->symlink(links[i].target, links[i].path) != 0)
			init_log(c, "could not link %s to %s: %s",
				 links[i].path, links[i].target,
				 strerror(errno));
}

static int init_move_mounts(const struct init_ctx *c)
{
	const struct sysops *ops = c->ops;
	static const char *const moved[] = { "/dev", "/proc", "/sys" };
	size_t i;

	for (i = 0; i < sizeof(moved) / sizeof(moved[0]); i++) {
		char dst[64];
		char msg[96];

		snprintf(dst, sizeof(dst), INIT_NEWROOT "%s", moved[i]);
		snprintf(msg, sizeof(msg), "could not move %s into the new root",
			 moved[i]);
		ops->mkdir_p(dst, 0755);
		if (init_failed(c, ops->mount(moved[i], dst, NULL, MS_MOVE,
					      NULL),
				msg))
			return 1;
		if (i != 0)
			continue;
		init_dev_links(c);
		// The agent's tty sessions need /dev/pts.
		ops->mkdir_p(INIT_NEWROOT "/dev/pts", 0755);
		ops->mkdir_p(INIT_NEWROOT "/dev/shm", 0755);
		if (init_failed(c, ops->mount("devpts", INIT_NEWROOT "/dev/pts",
					      "devpts", MS_NOSUID | MS_NOEXEC,
					      "gid=5,mode=0620,ptmxmode=0666"),
				"could not mount devpts"))
			return 1;
		if (init_failed(c, ops->mount("shm", INIT_NEWROOT "/dev/shm",
					      "tmpfs",
					      MS_NOSUID | MS_NODEV,
					      "mode=1777"),
				"could not mount /dev/shm"))
			return 1;
	}
	// Workloads expect the unified cgroup hierarchy, as hull's vz-init
	// script mounted it. A kernel without cgroup2 boots on without it.
	ops->mkdir_p(INIT_NEWROOT "/sys/fs/cgroup", 0755);
	if (ops->mount("cgroup2", INIT_NEWROOT "/sys/fs/cgroup", "cgroup2",
		       MS_NOSUID | MS_NODEV | MS_NOEXEC, NULL) != 0)
		init_log(c, "could not mount cgroup2: %s", strerror(errno));
	return 0;
}

// The block device behind a root= reaches devtmpfs a moment after the
// kernel probed its disk, and on a virtio-pci disk (Vz) that can be after
// init starts. Waits up to 3 s for path, and reports whether it is there.
static int init_wait_dev(const struct init_ctx *c, const char *path)
{
	int t;

	for (t = 0; t < 30; t++) {
		if (c->ops->exists(path) == 0)
			return 1;
		c->ops->nap(100);
	}
	return 0;
}

// Tells whether this is hull's block rootfs with no root= on the kernel
// command line: hull's per-instance files are in the initrd and the guest has
// a /dev/vda. hull before the single binary named no root and relied on the
// script init mounting /dev/vda, an ext4 image hull builds.
static int init_hull_block(const struct init_ctx *c)
{
	if (!c->hull)
		return 0;
	if (!init_wait_dev(c, "/dev/vda"))
		return 0;
	init_log(c, "no root= on the kernel command line; "
		    "taking hull's block rootfs /dev/vda (ext4)");
	return 1;
}

// Builds the argv for supervise_main: "urunit", the command and its
// arguments. /urunc-cmd, one argument per line, replaces argv[1..], since
// the kernel command line splits on whitespace. With neither, a urunit.conf
// in the initrd carries the command (ARC/ARV), and the supervisor, started
// with no arguments, takes it from there.
static char **init_command(const struct init_ctx *c, int argc, char **argv,
			   int *out_argc)
{
	size_t len;
	char *buf = init_slurp(c, "/urunc-cmd", &len);
	char **cmd = NULL;
	char **out;
	size_t n = 0;
	size_t i;

	if (buf != NULL) {
		cmd = init_read_lines(buf, len);
		free(buf);
		if (cmd == NULL)
			return NULL;
		while (cmd[n] != NULL)
			n++;
	} else if (argc > 1) {
		n = (size_t)argc - 1;
	} else if (init_exists(c, "/urunit.conf")) {
		out = calloc(2, sizeof(*out));
		if (out == NULL || (out[0] = strdup("urunit")) == NULL) {
			init_log(c, "out of memory");
			free(out);
			return NULL;
		}
		*out_argc = 1;
		return out;
	}
	if (n == 0 || (cmd != NULL ? cmd[0][0] : argv[1][0]) == '\0') {
		init_log(c, "no command to run");
		init_free_lines(cmd);
		return NULL;
	}

	out = calloc(n + 2, sizeof(*out));
	if (out == NULL) {
		init_free_lines(cmd);
		return NULL;
	}
	out[0] = strdup("urunit");
	// switch_root is followed by an exec of the command, so a bare name
	// such as "bash" is looked up in the new root first.
	out[1] = init_resolve_command(c->ops, INIT_NEWROOT,
				      cmd != NULL ? cmd[0] : argv[1]);
	for (i = 1; i < n; i++)
		out[i + 1] = strdup(cmd != NULL ? cmd[i] : argv[i + 1]);
	init_free_lines(cmd);
	for (i = 0; i < n + 1; i++) {
		if (out[i] == NULL)
			break;
	}
	if (i < n + 1) {
		init_log(c, "out of memory");
		for (i = 0; i < n + 1; i++)
			free(out[i]);
		free(out);
		return NULL;
	}
	*out_argc = (int)n + 1;
	return out;
}

// Sets the root from /urunc-rootfs-lower: the disk it names, found by
// serial and mounted read-only. A missing disk or a marker that does not
// parse ends the boot.
static int init_lower(const struct init_ctx *c, char **root, char **fstype,
		      char **flags)
{
	char *lower = init_slurp(c, "/urunc-rootfs-lower", NULL);
	char *serial = NULL;
	int rc = 1;

	if (lower == NULL)
		return 1;
	if (init_parse_lower(lower, &serial, fstype) != 0) {
		init_log(c, "cannot parse /urunc-rootfs-lower: '%.*s'",
			 (int)init_trimmed_len(lower), lower);
		goto out;
	}
	*root = init_dev_by_serial(c->ops, serial, 20);
	if (*root == NULL) {
		init_log(c, "no virtio-blk disk with serial %s for the lower "
			    "layer", serial);
		goto out;
	}
	*flags = strdup("ro");
	if (*flags == NULL) {
		init_log(c, "out of memory");
		goto out;
	}
	rc = 0;
out:
	free(lower);
	free(serial);
	return rc;
}

// Sets the upper layer of the overlay from /urunc-rootfs-upper: a disk, the
// virtiofs tag rootfs-upper, or a tmpfs without the marker. A missing disk,
// a disk that is also the root, or a marker that does not parse ends the
// boot.
static int init_upper(const struct init_ctx *c, const char *root,
		      struct init_upper *upper, char **upper_dev)
{
	char *line = init_slurp(c, "/urunc-rootfs-upper", NULL);
	char *serial = NULL;
	enum init_upper_kind kind;
	int rc = 1;

	if (line == NULL)
		return 0;
	if (init_parse_upper(line, &kind, &serial) != 0) {
		init_log(c, "cannot parse /urunc-rootfs-upper: '%.*s'",
			 (int)init_trimmed_len(line), line);
		goto out;
	}
	switch (kind) {
	case INIT_UPPER_TMPFS:
		break;
	case INIT_UPPER_VIRTIOFS:
		upper->src = "rootfs-upper";
		upper->type = "virtiofs";
		upper->what = "virtiofs";
		break;
	case INIT_UPPER_BLOCK:
		*upper_dev = serial != NULL
				     ? init_dev_by_serial(c->ops, serial, 20)
				     : strdup("/dev/vda");
		if (*upper_dev == NULL) {
			init_log(c, "no virtio-blk disk with serial %s for the "
				    "upper layer", serial);
			goto out;
		}
		if (strcmp(*upper_dev, root) == 0) {
			init_log(c, "the upper layer %s is also the lower layer",
				 *upper_dev);
			goto out;
		}
		upper->src = *upper_dev;
		upper->type = "ext4";
		upper->what = "block";
		break;
	}
	rc = 0;
out:
	free(line);
	free(serial);
	return rc;
}

// A program built into this binary (make EMBED=<path>), started before the
// root is mounted, so the root mount and the workload run after it: a tracing
// or monitoring helper that has to be in place first, without adding a file to
// the initrd. A build without EMBED leaves the weak symbols null and nothing
// starts.
//
// It runs from a memfd through fexecve, as a child of PID 1 that the reaping
// loop collects, while this initramfs is still the root; switch_root does not
// touch a process that is already running. Its stdout and stderr go to
// /dev/kmsg. tracefs is mounted at /sys/kernel/tracing first, since a tracing
// helper is the usual reason to start something this early.
//
// The build fixes when and how it runs:
//   EMBED_NAME   its argv[0] (default "embedded")
//   EMBED_WHEN   a path that must exist for it to start, e.g. a device the
//                kernel offers only when the feature is there; unset, it
//                always starts
//   EMBED_READY  a flag that takes a file descriptor, e.g. --ready-fd. When
//                set, the program gets the write end of a pipe through it and
//                the init waits, bounded, for one byte before going on; a
//                program that exits first or stalls is logged and the boot
//                goes on.
extern const unsigned char urunit_embed_blob[] __attribute__((weak));
extern const unsigned char urunit_embed_blob_end[] __attribute__((weak));

#ifndef URUNIT_EMBED_NAME
#define URUNIT_EMBED_NAME "embedded"
#endif
#ifndef URUNIT_EMBED_WHEN
#define URUNIT_EMBED_WHEN ""
#endif
#ifndef URUNIT_EMBED_READY
#define URUNIT_EMBED_READY ""
#endif

#define INIT_TRACEFS "/sys/kernel/tracing"
// How long the init waits for the readiness byte. A boot should not hang on a
// program that never reports.
#define INIT_EMBED_READY_MS 3000

int init_embed_wait_ready(int fd, int timeout_ms)
{
	struct pollfd pfd = { .fd = fd, .events = POLLIN };
	unsigned char byte;
	ssize_t n;
	int rc;

	do {
		rc = poll(&pfd, 1, timeout_ms);
	} while (rc < 0 && errno == EINTR);
	if (rc <= 0)
		return -1;
	do {
		n = read(fd, &byte, 1);
	} while (n < 0 && errno == EINTR);
	if (n < 0)
		return -1;
	return n == 1;
}

// Returns a memfd holding the embedded bytes, or -1 with errno set.
static int init_embed_fd(void)
{
	const unsigned char *p = urunit_embed_blob;
	size_t left = (size_t)(urunit_embed_blob_end - p);
	int fd;

	fd = memfd_create(URUNIT_EMBED_NAME, MFD_CLOEXEC);
	if (fd < 0)
		return -1;
	while (left > 0) {
		ssize_t n = write(fd, p, left);

		if (n < 0 && errno == EINTR)
			continue;
		if (n <= 0) {
			close(fd);
			return -1;
		}
		p += n;
		left -= (size_t)n;
	}
	return fd;
}

static void init_start_embedded(const struct init_ctx *c)
{
	const char *name = URUNIT_EMBED_NAME;
	const char *when = URUNIT_EMBED_WHEN;
	const char *ready_flag = URUNIT_EMBED_READY;
	int wait = ready_flag[0] != '\0';
	char ready_arg[16];
	char *argv[4] = { (char *)name, NULL, NULL, NULL };
	int ready[2] = { -1, -1 };
	int fd;
	int kmsg;
	pid_t pid;
	const unsigned char *begin = urunit_embed_blob;
	const unsigned char *end = urunit_embed_blob_end;

	if (begin == NULL || end <= begin)
		return;
	if (when[0] != '\0' && c->ops->exists(when) != 0)
		return;
	fd = init_embed_fd();
	if (fd < 0) {
		init_log(c, "could not stage %s: %s", name, strerror(errno));
		return;
	}
	if (c->ops->mount("tracefs", INIT_TRACEFS, "tracefs",
			  MS_NOSUID | MS_NODEV | MS_NOEXEC, NULL) != 0 &&
	    errno != EBUSY)
		init_log(c, "could not mount tracefs: %s", strerror(errno));
	if (wait && pipe2(ready, O_CLOEXEC) != 0) {
		init_log(c, "could not make the readiness pipe for %s: %s",
			 name, strerror(errno));
		close(fd);
		return;
	}
	pid = fork();
	if (pid < 0) {
		init_log(c, "could not fork for %s: %s", name, strerror(errno));
		if (wait) {
			close(ready[0]);
			close(ready[1]);
		}
		close(fd);
		return;
	}
	if (pid == 0) {
		if (wait) {
			// The write end crosses the exec; the program closes it
			// once it is ready.
			fcntl(ready[1], F_SETFD, 0);
			snprintf(ready_arg, sizeof(ready_arg), "%d", ready[1]);
			argv[1] = (char *)ready_flag;
			argv[2] = ready_arg;
		}
		kmsg = open("/dev/kmsg", O_WRONLY | O_CLOEXEC);
		if (kmsg >= 0) {
			dup2(kmsg, 1);
			dup2(kmsg, 2);
		}
		fexecve(fd, argv, environ);
		_exit(127);
	}
	close(fd);
	if (!wait) {
		init_log(c, "%s started (pid %d)", name, (int)pid);
		return;
	}
	close(ready[1]);
	switch (init_embed_wait_ready(ready[0], INIT_EMBED_READY_MS)) {
	case 1:
		init_log(c, "%s ready (pid %d)", name, (int)pid);
		break;
	case 0:
		init_log(c, "%s (pid %d) exited before it was ready", name,
			 (int)pid);
		break;
	default:
		init_log(c, "%s (pid %d) not ready after %d ms; going on without "
			    "waiting", name, (int)pid, INIT_EMBED_READY_MS);
		break;
	}
	close(ready[0]);
}

int init_run(const struct sysops *ops, int argc, char **argv,
	     const char *cmdline, int *out_argc, char ***out_argv)
{
	struct init_ctx c;
	char *cmdline_buf = NULL;
	char *root = NULL;
	char *fstype = NULL;
	char *flags = NULL;
	char *upper_dev = NULL;
	struct init_upper upper = init_upper_tmpfs;
	char **out;
	char *env;
	size_t len;
	int overlay;
	int named;
	int lower;
	int rc = 1;

	c.ops = ops;
	c.prefix = "init: ";
	c.hull = init_exists(&c, "/urunc-cmd") || init_exists(&c, "/urunc-env");

	if (init_failed(&c, ops->mount("proc", "/proc", "proc",
				       MS_NOSUID | MS_NODEV | MS_NOEXEC, NULL),
			"could not mount /proc"))
		return 1;
	if (init_failed(&c, ops->mount("sysfs", "/sys", "sysfs",
				       MS_NOSUID | MS_NODEV | MS_NOEXEC, NULL),
			"could not mount /sys"))
		return 1;
	if (init_failed(&c, ops->mount("dev", "/dev", "devtmpfs", MS_NOSUID,
				       NULL),
			"could not mount /dev"))
		return 1;

	// The clock comes first, before anything checks a certificate.
	init_set_clock(&c);
	init_set_hostname(&c);
	// Then the embedded program, so the root mount and the workload start
	// after it.
	init_start_embedded(&c);
	if (init_rosetta(&c))
		return 1;

	// The root comes from the lower marker, then the kernel command line,
	// then hull's block rootfs. See the top of the file.
	if (cmdline == NULL) {
		cmdline_buf = ops->read_file("/proc/cmdline", NULL);
		cmdline = cmdline_buf;
	}
	if (init_parse_cmdline_root(cmdline, &root, &fstype, &flags)) {
		init_log(&c, "out of memory");
		goto out;
	}
	named = root != NULL || fstype != NULL || flags != NULL;
	lower = init_exists(&c, "/urunc-rootfs-lower");
	if (lower && named) {
		init_log(&c, "/urunc-rootfs-lower and a root on the kernel "
			     "command line are both present");
		goto out;
	}
	if (lower) {
		if (init_lower(&c, &root, &fstype, &flags))
			goto out;
	} else {
		if (!named && init_hull_block(&c)) {
			root = strdup("/dev/vda");
			fstype = strdup("ext4");
			if (root == NULL || fstype == NULL) {
				init_log(&c, "out of memory");
				goto out;
			}
		}
		if (root == NULL || root[0] == '\0' || fstype == NULL ||
		    fstype[0] == '\0') {
			init_log(&c, "no root= and rootfstype= on the kernel "
				     "command line");
			goto out;
		}
		if (strncmp(root, "/dev/", 5) == 0 && !init_wait_dev(&c, root))
			init_log(&c, "%s did not appear", root);
	}
	overlay = lower || init_exists(&c, "/urunc-overlay") ||
		  init_exists(&c, "/urunc-rootfs-upper");
	if (overlay && init_upper(&c, root, &upper, &upper_dev))
		goto out;

	if (init_mount_root(&c, root, fstype, flags, overlay, &upper))
		goto out;

	// Only hull appends /urunc-env; a Linux host carries the environment
	// in urunit.conf.
	env = init_slurp(&c, "/urunc-env", &len);
	if (env != NULL && init_env_export(ops, env) != 0)
		init_log(&c, "could not export every line of /urunc-env");
	free(env);
	if (init_tmp(&c))
		goto out;
	init_network_files(&c);
	init_default_hosts(&c);
	if (init_extra_mounts(&c))
		goto out;
	if (init_stage(&c))
		goto out;
	if (init_move_mounts(&c))
		goto out;

	// hull's container boots power the guest off when the application ends.
	// A reset reboots a Virtualization.framework VM, so the command would
	// run again and again; hvi exits on either. A Linux host sets
	// URUNIT_POWEROFF itself where it needs it.
	if (getenv("URUNIT_POWEROFF") == NULL && c.hull)
		ops->setenv("URUNIT_POWEROFF", "1");

	out = init_command(&c, argc, argv, out_argc);
	if (out == NULL)
		goto out;
	if (ops->switch_root(INIT_NEWROOT) != 0) {
		// There is no root to go on with.
		init_log(&c, "could not switch to " INIT_NEWROOT ": %s",
			 strerror(errno));
		init_free_lines(out);
		goto out;
	}
	*out_argv = out;
	rc = 0;
out:
	free(cmdline_buf);
	free(upper_dev);
	free(root);
	free(fstype);
	free(flags);
	return rc;
}

int init_main(int argc, char **argv)
{
	int app_argc = 0;
	char **app_argv = NULL;

	if (init_run(&sysops_real, argc, argv, NULL, &app_argc, &app_argv) != 0)
		return 1;
	return supervise_main(app_argc, app_argv);
}
