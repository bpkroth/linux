// SPDX-License-Identifier: GPL-2.0-only
/* Single-user test payload for disposable Btrfs guests only. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/btrfs.h>
#include <linux/fs.h>
#include <linux/fsverity.h>
#include <pthread.h>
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

#define BIND_CACHE _IOW(BTRFS_IOCTL_MAGIC, 250, int)
#define MIB (1UL << 20)
#define MAX_BYTES (8 * MIB)
#define PAGE_BYTES 4096
#define GENERATIONS 9
#define WIDTH 4
#define MAX_OBJECTS (WIDTH * GENERATIONS)
#define MAX_PATHS (MAX_OBJECTS * (GENERATIONS + 1) / 2)
#define GROUP "/cg/bench/"

static const char *mode;
static int sealed, shared, linked;
static unsigned char pattern[MAX_BYTES * GENERATIONS], buf[MAX_BYTES];
static size_t bytes;
static int width, npaths;

/* A clone's parent is the previous generation. The donor is always the original. */
static struct entry {
	int fd;
	int original;
	int parent;
	char path[64];
} paths[MAX_PATHS];

/* Never return success after an incomplete boot or a byte mismatch. */
static void fail(const char *what, int line)
{
	printf("FAIL %d %s errno=%d\n", line, what, errno);
	_exit(1);
}

#define CHECK(x) do { if (!(x)) fail(#x, __LINE__); } while (0)

/* Guest monotonic time includes the system calls but excludes byte verification. */
static uint64_t now(void)
{
	struct timespec ts;

	CHECK(!clock_gettime(CLOCK_MONOTONIC, &ts));
	return ts.tv_sec * 1000000000ULL + ts.tv_nsec;
}

/* The only guest block device also carries filesystem metadata. */
static unsigned long disk(void)
{
	FILE *f = fopen("/sys/block/vda/stat", "r");
	unsigned long sectors;

	CHECK(f && fscanf(f, "%*s %*s %lu", &sectors) == 1);
	CHECK(!fclose(f));
	return sectors * 512;
}

/* Keep memory limits and pressure inside the guest's test cgroup. */
static void control(const char *path, const char *value)
{
	int fd = open(path, O_WRONLY);
	ssize_t len = strlen(value);

	CHECK(fd >= 0 && write(fd, value, len) == len && !close(fd));
}

/* Read an exact cumulative cgroup counter. */
static unsigned long stat_value(const char *key)
{
	FILE *f = fopen(GROUP "memory.stat", "r");
	char name[96];
	unsigned long value;

	CHECK(f);
	while (fscanf(f, "%95s %lu", name, &value) == 2) {
		if (!strcmp(name, key)) {
			CHECK(!fclose(f));
			return value;
		}
	}
	fail(key, __LINE__);
	return 0;
}

/* Read-only descriptor with no other writable handle. */
static void seal(int fd)
{
	struct fsverity_enable_arg a = {
		.version = 1,
		.hash_algorithm = FS_VERITY_HASH_ALG_SHA256,
		.block_size = PAGE_BYTES,
	};

	CHECK(!ioctl(fd, FS_IOC_ENABLE_VERITY, &a));
}

/* Observe the standard per-inode mappings without faulting any data in. */
static unsigned long resident(int fd)
{
	unsigned char v[MAX_BYTES / PAGE_BYTES];
	void *p = mmap(NULL, bytes, PROT_NONE, MAP_PRIVATE, fd, 0);
	unsigned long count = 0;

	CHECK(p != MAP_FAILED && !mincore(p, bytes, v));
	for (size_t i = 0; i < (bytes + PAGE_BYTES - 1) / PAGE_BYTES; i++)
		count += v[i] & 1;
	CHECK(!munmap(p, bytes));
	return count;
}

/* Record observed cache residency separately from timed operations. */
static void report(const char *stage, unsigned long ns, unsigned long io)
{
	unsigned long originals = 0, aliases = 0, before = disk();

	for (int i = 0; i < npaths; i++) {
		if (paths[i].parent >= 0 && !strcmp(stage, "source"))
			continue;
		if (paths[i].parent < 0)
			originals += resident(paths[i].fd);
		else
			aliases += resident(paths[i].fd);
	}
	printf("ROW %zu %s %lu %lu %lu %lu %lu %lu %lu %lu\n", bytes, stage, ns, io,
	       originals, aliases, stat_value("pgscan"), stat_value("pgsteal"),
	       stat_value("workingset_refault_file"), disk() - before);
}

/* Use the same data for all modes, distinct for each original. */
static unsigned char *payload(int i)
{
	return pattern + paths[i].original * bytes;
}

/* Open a logical reader. Binding is per open file description. */
static void open_entry(int i)
{
	struct entry *e = &paths[i];

	e->fd = open(e->path, O_RDONLY);
	CHECK(e->fd >= 0);
}

/* Reuse the canonical original across generations, without building a chain. */
static void bind_entry(int i)
{
	struct entry *e = &paths[i];

	if (shared && e->parent >= 0)
		CHECK(!ioctl(e->fd, BIND_CACHE, &paths[e->original].fd));
}

/* Put originals first so the test can close and reopen the full history. */
static void layout(int kib)
{
	int last[MAX_OBJECTS];
	int objects = 0;

	bytes = kib * 1024UL;
	width = bytes == MAX_BYTES ? 1 : WIDTH;
	npaths = width * GENERATIONS;
	for (int gen = 0; gen < GENERATIONS; gen++) {
		char dir[32];

		snprintf(dir, sizeof(dir), "s%d-g%d", kib, gen);
		CHECK(!mkdir(dir, 0700));
		for (int obj = 0; obj < objects + width; obj++) {
			int i = obj < objects ? npaths++ : obj;
			struct entry *e = &paths[i];

			e->original = obj;
			e->parent = obj < objects ? last[obj] : -1;
			last[obj] = i;
			snprintf(e->path, sizeof(e->path), "%s/f%d", dir, obj);
		}
		objects += width;
	}
}

/* Separate per-clone sealing from FICLONE, including setup I/O. */
static void publish(void)
{
	unsigned long start, before = disk(), ns = 0;
	unsigned long clone_ns = 0, bind_ns = 0, seal_ns = 0, seal_io = 0;
	int first = GENERATIONS * width;

	for (int i = 0; i < first; i++) {
		int fd = open(paths[i].path, O_CREAT | O_EXCL | O_WRONLY, 0600);

		CHECK(fd >= 0 && write(fd, payload(i), bytes) == (ssize_t)bytes);
		CHECK(!close(fd));
		open_entry(i);
		if (sealed) {
			start = now();
			seal(paths[i].fd);
			ns += now() - start;
		}
	}
	report("source", ns, disk() - before);
	before = disk();
	for (int i = first; i < npaths; i++) {
		struct entry *e = &paths[i];
		int fd;

		if (linked) {
			start = now();
			CHECK(!link(paths[e->parent].path, e->path));
			clone_ns += now() - start;
			open_entry(i);
			continue;
		}
		fd = open(e->path, O_RDWR | O_CREAT | O_EXCL, 0600);

		CHECK(fd >= 0);
		start = now();
		CHECK(!ioctl(fd, FICLONE, paths[e->parent].fd));
		clone_ns += now() - start;
		CHECK(!close(fd));
		open_entry(i);
		if (sealed) {
			struct fsverity_digest d = { 0 };
			unsigned long prev;

			CHECK(ioctl(e->fd, FS_IOC_MEASURE_VERITY, &d) < 0 && errno == ENODATA);
			prev = disk();
			start = now();
			seal(e->fd);
			seal_ns += now() - start;
			seal_io += disk() - prev;
		}
		if (shared) {
			start = now();
			bind_entry(i);
			CHECK(!posix_fadvise(e->fd, 0, 0, POSIX_FADV_DONTNEED));
			bind_ns += now() - start;
		}
	}
	printf("SETUP %zu %lu %lu %lu %lu\n", bytes, clone_ns, seal_ns, seal_io, bind_ns);
	report("publish", clone_ns + seal_ns + bind_ns, disk() - before);
}

/* Read the clones in generation order, leaving original mappings untouched. */
static void sweep(const char *name)
{
	unsigned long start, before = disk(), ns = 0;

	for (int i = GENERATIONS * width; i < npaths; i++) {
		start = now();
		CHECK(pread(paths[i].fd, buf, bytes, 0) == (ssize_t)bytes);
		ns += now() - start;
		CHECK(!memcmp(buf, payload(i), bytes));
	}
	report(name, ns, disk() - before);
}

/* Discard the entire filesystem instance between trials. */
static void remount(void)
{
	for (int i = 0; i < npaths; i++)
		CHECK(!close(paths[i].fd));
	CHECK(!chdir("/") && !umount("/mnt"));
	CHECK(!mount("/dev/vda", "/mnt", "btrfs", 0, "nodiscard"));
	CHECK(!chdir("/mnt"));
}

/* Compare a cold set of logical files to repeated reads under real reclaim. */
static void trial(int kib)
{
	unsigned long before, start;
	unsigned char *load;

	layout(kib);
	publish();
	sweep("first");
	sweep("warm");
	remount();
	before = disk();
	start = now();
	for (int i = 0; i < npaths; i++) {
		open_entry(i);
		bind_entry(i);
	}
	report("reopen", now() - start, disk() - before);
	sweep("cold");
	sweep("again");
	if (bytes == MAX_BYTES) {
		control(GROUP "memory.max", "134217728");
		sweep("limit");
		sweep("repeat");
		load = mmap(NULL, 80 * MIB, PROT_READ | PROT_WRITE,
			    MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
		CHECK(load != MAP_FAILED);
		for (size_t i = 0; i < 80 * MIB; i += PAGE_BYTES)
			load[i] = 1;
		sweep("tight");
		sweep("tight2");
		for (size_t i = 0; i < 80 * MIB; i += PAGE_BYTES)
			CHECK(load[i] == 1);
		CHECK(!munmap(load, 80 * MIB));
		sweep("recover");
		sweep("recovered");
		control(GROUP "memory.max", "max");
	}
	remount();
}

/* Pre-touch the expected bytes outside the limited group, then run one guest. */
int main(int argc, char **argv)
{
	static const int sizes[] = { 1, 2, 3, 4, 6, 16, 64, 8192 };
	unsigned int x = 17;
	int status;
	pid_t child;

	if (argc != 3 || getpid() != 1)
		return 2;
	setbuf(stdout, NULL);
	mode = argv[1];
	sealed = strcmp(mode, "plain") && strcmp(mode, "stock");
	shared = !strcmp(mode, "shared");
	linked = !strcmp(mode, "linked");
	printf("BEGIN %s %s\n", mode, argv[2]);
	CHECK(!mount("devtmpfs", "/dev", "devtmpfs", 0, NULL));
	CHECK(!mount("proc", "/proc", "proc", 0, NULL));
	CHECK(!mount("sysfs", "/sys", "sysfs", 0, NULL));
	CHECK(!mount("cgroup2", "/cg", "cgroup2", 0, NULL));
	CHECK(!mkdir("/cg/bench", 0700));
	control("/cg/cgroup.subtree_control", "+memory");
	CHECK(!mount("/dev/vda", "/mnt", "btrfs", 0, "nodiscard"));
	CHECK(!chdir("/mnt") && sysconf(_SC_PAGESIZE) == PAGE_BYTES);
	for (size_t i = 0; i < sizeof(pattern); i++) {
		x ^= x << 13;
		x ^= x >> 17;
		x ^= x << 5;
		pattern[i] = x;
	}
	CHECK(!chdir("/"));
	child = fork();
	CHECK(child >= 0);
	if (!child) {
		control(GROUP "cgroup.procs", "0");
		CHECK(!chdir("/mnt"));
		if (!strcmp(argv[2], "all")) {
			for (size_t i = 0; i < sizeof(sizes) / sizeof(*sizes); i++)
				trial(sizes[i]);
		} else {
			trial(atoi(argv[2]));
		}
		_exit(0);
	}
	CHECK(waitpid(child, &status, 0) == child);
	if (!status && !umount("/mnt"))
		printf("PASS %s %s\n", mode, argv[2]);
	else
		printf("FAIL status=%d errno=%d\n", status, errno);
	usleep(100000);
	reboot(RB_POWER_OFF);
	return 1;
}
