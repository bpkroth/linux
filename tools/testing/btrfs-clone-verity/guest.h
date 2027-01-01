/* SPDX-License-Identifier: GPL-2.0-only */
/* Guest-only helpers for private Btrfs ioctls. */
#ifndef CLONE_VERITY_GUEST_H
#define CLONE_VERITY_GUEST_H
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/btrfs.h>
#include <linux/fs.h>
#include <linux/fsverity.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define GET_BLOB_ID _IOR(BTRFS_IOCTL_MAGIC, 246, unsigned char[16])
#define SEAL_BLOB _IO(BTRFS_IOCTL_MAGIC, 247)
#define FICLONE_SEALED _IOW(BTRFS_IOCTL_MAGIC, 248, int)
#define FICLONE_VERITY _IOW(BTRFS_IOCTL_MAGIC, 249, int)
#define BIND_CACHE _IOW(BTRFS_IOCTL_MAGIC, 250, int)
#define KIB 1024UL
#define MIB (KIB * KIB)
#define BLOCK 4096

/* Do not accept a partial run even if the VM powers off successfully. */
static void fail(const char *what, int line)
{
	printf("FAIL %d %s errno=%d (%s)\n", line, what, errno, strerror(errno));
	usleep(120000);
	if (getpid() == 1)
		reboot(RB_POWER_OFF);
	_exit(1);
}

#define CHECK(x) do { if (!(x)) fail(#x, __LINE__); } while (0)

/* Read the directory once, outside per-object operations. */
static int directory(const char *path)
{
	int fd = open(path, O_RDONLY | O_DIRECTORY);

	CHECK(fd >= 0);
	return fd;
}

/* Reopening is intentional, including after every remount. */
static int reader(int dir, const char *name)
{
	int fd = openat(dir, name, O_RDONLY);

	CHECK(fd >= 0);
	return fd;
}

/* A negative source creates an empty root. Otherwise take a read-only snapshot. */
static inline void make_root(int top, const char *name, int src)
{
	struct btrfs_ioctl_vol_args_v2 a = { 0 };

	CHECK(strlen(name) < sizeof(a.name));
	strcpy(a.name, name);
	if (src >= 0) {
		a.fd = src;
		a.flags = BTRFS_SUBVOL_RDONLY;
		CHECK(!ioctl(top, BTRFS_IOC_SNAP_CREATE_V2, &a));
	} else {
		CHECK(!ioctl(top, BTRFS_IOC_SUBVOL_CREATE_V2, &a));
	}
}

/* Take a snapshot whose directories remain writable. */
static inline void make_writable_snapshot(int top, const char *name, int src)
{
	struct btrfs_ioctl_vol_args_v2 a = { .fd = src };

	CHECK(strlen(name) < sizeof(a.name));
	strcpy(a.name, name);
	CHECK(!ioctl(top, BTRFS_IOC_SNAP_CREATE_V2, &a));
}

/* Enable a real per-inode seal, optionally salted. */
static inline void seal(int fd, const char *salt, int alg)
{
	struct fsverity_enable_arg a = {
		.version = 1,
		.hash_algorithm = alg,
		.block_size = BLOCK,
		.salt_size = strlen(salt),
		.salt_ptr = (uintptr_t)salt,
	};

	CHECK(!ioctl(fd, FS_IOC_ENABLE_VERITY, &a));
}

/* Re-read the kernel ID on each alias, including after unmount. */
static inline void same_id(int a, int b)
{
	unsigned char x[16], y[16];

	CHECK(!ioctl(a, GET_BLOB_ID, x) && !ioctl(b, GET_BLOB_ID, y));
	CHECK(!memcmp(x, y, sizeof(x)));
}

/* Compare kernel measurements with explicit algorithm and digest length. */
static inline void same_digest(int a, int b)
{
	struct measurement {
		struct fsverity_digest d;
		unsigned char digest[64];
	} x = { .d.digest_size = 64 }, y = { .d.digest_size = 64 };

	CHECK(!ioctl(a, FS_IOC_MEASURE_VERITY, &x.d));
	CHECK(!ioctl(b, FS_IOC_MEASURE_VERITY, &y.d));
	CHECK(x.d.digest_algorithm == y.d.digest_algorithm);
	CHECK(x.d.digest_size && x.d.digest_size == y.d.digest_size);
	CHECK(!memcmp(x.digest, y.digest, x.d.digest_size));
}

/* Subvolumes can assign the same inode number independently. */
static inline void check_identity(int a, int b, int linked)
{
	struct stat x, y;

	CHECK(!fstat(a, &x) && !fstat(b, &y));
	CHECK(x.st_size == y.st_size);
	if (linked)
		CHECK(x.st_dev == y.st_dev && x.st_ino == y.st_ino);
	else
		CHECK(x.st_dev != y.st_dev);
}

/* Evict the whole filesystem without relying on DONTNEED. */
static void remount(void)
{
	CHECK(!chdir("/") && !umount("/mnt"));
	CHECK(!mount("/dev/vda", "/mnt", "btrfs", 0, "nodiscard"));
	CHECK(!chdir("/mnt"));
}

/* Keep all devices, filesystems and memory controls in the disposable VM. */
static void setup(void)
{
	CHECK(getpid() == 1 && sysconf(_SC_PAGESIZE) == BLOCK);
	setbuf(stdout, NULL);
	CHECK(!mount("devtmpfs", "/dev", "devtmpfs", 0, NULL));
	CHECK(!mount("proc", "/proc", "proc", 0, NULL));
	CHECK(!mount("sysfs", "/sys", "sysfs", 0, NULL));
	CHECK(!mount("/dev/vda", "/mnt", "btrfs", 0, "nodiscard"));
	CHECK(!chdir("/mnt"));
}

/* Require a clean final unmount. */
static void finish(const char *mode)
{
	CHECK(!chdir("/") && !umount("/mnt"));
	printf("PASS %s\n", mode);
	usleep(100000);
	reboot(RB_POWER_OFF);
	_exit(1);
}
#endif
