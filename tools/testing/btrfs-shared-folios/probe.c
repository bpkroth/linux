// SPDX-License-Identifier: GPL-2.0-only
/* PID 1 in a disposable Btrfs guest. No writes after publication except in the isolation test. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/btrfs.h>
#include <linux/fiemap.h>
#include <linux/fs.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define PAGE_BYTES 4096
#define MAX_BYTES (8UL << 20)
#define MAX_WIDTH 8
#define COPIES 8
#define SECTOR_BYTES 512
#define PFN_MASK ((1ULL << 55) - 1)

#define MAX_FILES (MAX_WIDTH * (COPIES + 1) * (COPIES + 2) / 2)

static size_t file_bytes = MAX_BYTES;
static int width = 1;
static int sizes;
static unsigned char data[(COPIES + 1) * MAX_BYTES], buf[MAX_BYTES];
static uint64_t frames[MAX_FILES][MAX_BYTES / PAGE_BYTES];
static const char *mode;
static const char *scenario;
static int top;

/* Each object in a batch owns a different slice of the test pattern. */
static unsigned char *content(int obj)
{
	return data + obj * file_bytes;
}

/* A growing history adds one batch and inherits all previous objects. */
static int last_object(int gen)
{
	if (sizes || !strcmp(scenario, "incremental") || !strcmp(scenario, "fresh"))
		return (gen + 1) * width - 1;
	return 0;
}

/* A failed assertion ends the guest. The launcher requires a PASS record. */
static void fail(const char *what, int line)
{
	printf("FAIL line=%d %s errno=%d\n", line, what, errno);
	reboot(RB_POWER_OFF);
	_exit(1);
}

#define CHECK(c) do { if (!(c)) fail(#c, __LINE__); } while (0)

/* Measure only clone and read work, excluding verification and counter probes. */
static uint64_t now(void)
{
	struct timespec ts;

	CHECK(clock_gettime(CLOCK_MONOTONIC, &ts) == 0);
	return (uint64_t)ts.tv_sec * 1000000000 + ts.tv_nsec;
}

/* The guest's only disk includes metadata I/O. */
static unsigned long long disk(void)
{
	FILE *f = fopen("/sys/block/vda/stat", "r");
	unsigned long long sectors;

	CHECK(f && fscanf(f, "%*s %*s %llu", &sectors) == 1);
	CHECK(fclose(f) == 0);
	return sectors * SECTOR_BYTES;
}

/* A new pathname, directory and independently opened file for each generation. */
static int payload(int i, int obj, int flags)
{
	char path[64];
	int fd;

	snprintf(path, sizeof(path), "gen%d/data%d", i, obj);
	fd = open(path, flags, 0600);
	CHECK(fd >= 0);
	return fd;
}

/* Hold no writable descriptor after the single initial write. */
static void publish(int obj)
{
	struct btrfs_ioctl_vol_args args = { 0 };
	unsigned char *original = content(obj);
	int fd;

	snprintf(args.name, sizeof(args.name), "gen%d", obj / width);
	if (!strcmp(scenario, "subvol"))
		CHECK(ioctl(top, BTRFS_IOC_SUBVOL_CREATE, &args) == 0);
	else if (!(obj % width))
		CHECK(!mkdir(args.name, 0700));
	fd = payload(obj / width, obj, O_CREAT | O_EXCL | O_RDWR);
	CHECK(write(fd, original, file_bytes) == (ssize_t)file_bytes);
	/* Let the ordinary reflink path handle any outstanding writeback. */
	if (sizes || !strcmp(scenario, "fresh")) {
		CHECK(!close(fd));
		return;
	}
	CHECK(fdatasync(fd) == 0);
	CHECK(close(fd) == 0);
	fd = payload(obj / width, obj, O_RDONLY);
	CHECK(pread(fd, buf, file_bytes, 0) == (ssize_t)file_bytes);
	CHECK(!memcmp(buf, original, file_bytes));
	if (!strcmp(scenario, "cold"))
		CHECK(!posix_fadvise(fd, 0, 0, POSIX_FADV_DONTNEED));
	CHECK(!close(fd));
}

/* Publish each object once. The synced batch flushes once per generation. */
static void add_generation(int gen)
{
	int start = gen ? last_object(gen - 1) + 1 : 0;

	for (int obj = start; obj <= last_object(gen); obj++)
		publish(obj);
	if (!strcmp(scenario, "sizes-sync"))
		CHECK(!syncfs(top));
}

/* Ordinary file clones stay in one subvolume. A separate control snapshots a whole root. */
static uint64_t clone_one(int i, int obj)
{
	int parent = last_object(i) || !strcmp(scenario, "chain") ? i - 1 : 0;
	struct btrfs_ioctl_vol_args_v2 args = { 0 };
	int src, dst;
	uint64_t start, ns;

	snprintf(args.name, sizeof(args.name), "gen%d", i);
	if (!strcmp(scenario, "subvol")) {
		src = open("gen0", O_RDONLY | O_DIRECTORY);
		CHECK(src >= 0);
		args.fd = src;
		start = now();
		CHECK(!ioctl(top, BTRFS_IOC_SNAP_CREATE_V2, &args));
		ns = now() - start;
	} else {
		if (!last_object(i))
			CHECK(!mkdir(args.name, 0700));
		src = payload(parent, obj, O_RDONLY);
		dst = payload(i, obj, O_RDWR | O_CREAT | O_EXCL);
		start = now();
		if (!strcmp(mode, "move")) {
			CHECK(!posix_fadvise(src, 0, file_bytes, POSIX_FADV_NOREUSE));
			CHECK(!posix_fadvise(dst, 0, file_bytes, POSIX_FADV_WILLNEED));
		}
		CHECK(!ioctl(dst, FICLONE, src));
		ns = now() - start;
		CHECK(!close(dst));
	}
	CHECK(!close(src));
	return ns;
}

/* Reopen the path for buffered reads. Verify every byte independently of the timing. */
static uint64_t read_one(int i, int obj)
{
	unsigned char *original = content(obj);
	int fd = payload(i, obj, O_RDONLY);
	uint64_t start = now(), ns;

	CHECK(pread(fd, buf, file_bytes, 0) == (ssize_t)file_bytes);
	ns = now() - start;
	CHECK(!memcmp(buf, original, file_bytes));
	CHECK(!close(fd));
	return ns;
}

/* Sort the simultaneously mapped PFNs to count physical storage once per frame. */
static int compare(const void *a, const void *b)
{
	uint64_t x = *(const uint64_t *)a;
	uint64_t y = *(const uint64_t *)b;

	return (x > y) - (x < y);
}

/* Sampling follows all buffered I/O so the faults cannot warm the measured reads. */
static void check_frames(int last)
{
	void *maps[MAX_FILES];
	size_t pages = (file_bytes + PAGE_BYTES - 1) / PAGE_BYTES;
	int pm = open("/proc/self/pagemap", O_RDONLY);
	uint64_t *all = malloc(sizeof(frames));
	size_t count = 0, common = 0, unique = 0;
	unsigned long long before = disk();
	int slot = 0;

	CHECK(pm >= 0 && all);
	for (int obj = 0; obj <= last_object(last); obj++) {
		int base = slot;

		for (int i = obj / width; i <= last; i++, slot++) {
			int fd = payload(i, obj, O_RDONLY);
			uint64_t *row = frames[slot];
			off_t offset;

			maps[slot] = mmap(NULL, file_bytes, PROT_READ, MAP_SHARED, fd, 0);
			CHECK(maps[slot] != MAP_FAILED);
			CHECK(!memcmp(maps[slot], content(obj), file_bytes));
			offset = (uintptr_t)maps[slot] / PAGE_BYTES * sizeof(*row);
			CHECK(pread(pm, row, pages * sizeof(*row), offset) ==
			      (ssize_t)(pages * sizeof(*row)));
			for (size_t j = 0; j < pages; j++) {
				CHECK(row[j] & (1ULL << 63));
				row[j] &= PFN_MASK;
				CHECK(row[j]);
				all[count++] = row[j];
				if (i != obj / width && row[j] == frames[base][j])
					common++;
			}
			CHECK(!close(fd));
		}
	}
	qsort(all, count, sizeof(*all), compare);
	for (size_t j = 0; j < count; j++)
		unique += !j || all[j] != all[j - 1];
	printf("FRAMES mapped=%zu unique=%zu matching_source=%zu probe_io=%llu\n",
	       count, unique, common, disk() - before);
	for (int i = 0; i < slot; i++)
		CHECK(!munmap(maps[i], file_bytes));
	CHECK(!close(pm));
	free(all);
}

/* This control alone mutates published files, in a separate boot. */
static void isolation(void)
{
	unsigned char *original = content(0);
	unsigned char a = original[0] ^ 0xff, b = original[PAGE_BYTES] ^ 0x55;
	int src, first;

	for (int i = 1; i <= 2; i++) {
		clone_one(i, 0);
		read_one(i, 0);
	}
	check_frames(2);
	src = payload(0, 0, O_RDWR);
	first = payload(1, 0, O_RDWR);
	CHECK(pwrite(first, &a, 1, 0) == 1);
	read_one(0, 0);
	read_one(2, 0);
	CHECK(pwrite(src, &b, 1, PAGE_BYTES) == 1);
	CHECK(!fsync(first) && !fsync(src));
	CHECK(!close(first) && !close(src));
	for (int pass = 0; pass < 2; pass++) {
		for (int i = 0; i <= 2; i++) {
			int fd = payload(i, 0, O_RDONLY);

			CHECK(pread(fd, buf, file_bytes, 0) == (ssize_t)file_bytes);
			if (i == 0) {
				CHECK(buf[PAGE_BYTES] == b);
				buf[PAGE_BYTES] = original[PAGE_BYTES];
			}
			if (i == 1) {
				CHECK(buf[0] == a);
				buf[0] = original[0];
			}
			CHECK(!memcmp(buf, original, file_bytes));
			CHECK(!close(fd));
		}
		if (pass == 0) {
			CHECK(!close(top) && !chdir("/") && !umount("/mnt"));
			CHECK(!mount("/dev/vda", "/mnt", "btrfs", 0, "nodiscard"));
			CHECK(!chdir("/mnt"));
			top = open(".", O_RDONLY | O_DIRECTORY);
			CHECK(top >= 0);
		}
	}
}

/* Compare immediate readers with a batch created before any destination is read. */
static void unchanged(void)
{
	unsigned long long clone_io = 0, first_io = 0, again_io, source_io, prev;
	uint64_t clone_ns = 0, first_ns = 0, again_ns = 0;
	int deferred = !strcmp(scenario, "deferred");

	for (int i = 1; i <= COPIES; i++) {
		if (last_object(i))
			add_generation(i);
		for (int obj = 0; obj <= last_object(i - 1); obj++) {
			prev = disk();
			clone_ns += clone_one(i, obj);
			clone_io += disk() - prev;
			if (!deferred) {
				prev = disk();
				first_ns += read_one(i, obj);
				first_io += disk() - prev;
			}
		}
	}
	if (deferred) {
		prev = disk();
		for (int i = 1; i <= COPIES; i++)
			first_ns += read_one(i, 0);
		first_io = disk() - prev;
	}
	prev = disk();
	for (int obj = 0; obj <= last_object(COPIES); obj++)
		read_one(obj / width, obj);
	source_io = disk() - prev;
	prev = disk();
	for (int i = COPIES; i > 0; i--)
		for (int obj = 0; obj <= last_object(i - 1); obj++)
			again_ns += read_one(i, obj);
	again_io = disk() - prev;
	printf("ROW %s %s %llu %llu %llu %llu %lu %lu %lu\n", mode, scenario,
	       clone_io, first_io, source_io, again_io, clone_ns, first_ns, again_ns);
	check_frames(COPIES);
}

/* Query inline storage after the measured phases and frame sampling. */
static void inspect_extents(void)
{
	struct fiemap *fm = calloc(1, sizeof(*fm) + sizeof(struct fiemap_extent));
	int inlined = 0, files = 0;

	CHECK(fm && !syncfs(top));
	for (int i = 0; i <= COPIES; i++) {
		for (int obj = 0; obj <= last_object(i); obj++) {
			int fd = payload(i, obj, O_RDONLY);

			fm->fm_start = 0;
			fm->fm_length = file_bytes;
			fm->fm_flags = 0;
			fm->fm_extent_count = 1;
			CHECK(!ioctl(fd, FS_IOC_FIEMAP, fm));
			CHECK(fm->fm_mapped_extents == 1);
			if (fm->fm_extents[0].fe_flags & FIEMAP_EXTENT_DATA_INLINE)
				inlined++;
			files++;
			CHECK(!close(fd));
		}
	}
	printf("LAYOUT files=%d inline=%d\n", files, inlined);
	free(fm);
}

/* Each size starts a new history. Rotate through distinct objects in each cohort. */
static void run_case(unsigned int *seed)
{
	CHECK(width * file_bytes <= MAX_BYTES);
	for (int obj = 0; obj <= last_object(COPIES); obj++) {
		for (size_t i = 0; i < file_bytes; i++) {
			*seed ^= *seed << 13;
			*seed ^= *seed >> 17;
			*seed ^= *seed << 5;
			content(obj)[i] = *seed;
		}
	}
	add_generation(0);
	if (!strcmp(scenario, "isolation"))
		isolation();
	else
		unchanged();
}

/* All state is synthetic. Formatting and lifetime of the raw disk belong to run.sh. */
int main(int argc, char **argv)
{
	char line[128];
	FILE *f;
	unsigned int x = 1;

	if (getpid() != 1 || argc != 3)
		return 2;
	setbuf(stdout, NULL);
	mode = argv[1];
	scenario = argv[2];
	printf("BEGIN %s %s\n", mode, scenario);
	CHECK(!mount("devtmpfs", "/dev", "devtmpfs", 0, NULL));
	CHECK(!mount("proc", "/proc", "proc", 0, NULL));
	CHECK(!mount("sysfs", "/sys", "sysfs", 0, NULL));
	CHECK(!mount("/dev/vda", "/mnt", "btrfs", 0, "nodiscard"));
	CHECK(!chdir("/mnt") && sysconf(_SC_PAGESIZE) == PAGE_BYTES);
	top = open(".", O_RDONLY | O_DIRECTORY);
	CHECK(top >= 0);
	sizes = !strcmp(scenario, "sizes") || !strcmp(scenario, "sizes-sync");
	if (sizes) {
		static const int kib[] = { 1, 2, 3, 4, 6, 16, 64, 8192 };

		for (size_t i = 0; i < sizeof(kib) / sizeof(*kib); i++) {
			char dir[32];

			file_bytes = kib[i] * 1024UL;
			width = file_bytes == MAX_BYTES ? 1 : MAX_WIDTH;
			printf("SIZE kib=%d width=%d\n", kib[i], width);
			snprintf(dir, sizeof(dir), "size%d", kib[i]);
			CHECK(!mkdir(dir, 0700) && !chdir(dir));
			run_case(&x);
			inspect_extents();
			CHECK(!fchdir(top));
		}
	} else {
		run_case(&x);
	}
	f = fopen("/proc/filecow_stats", "r");
	if (f) {
		while (fgets(line, sizeof(line), f))
			printf("%s", line);
		CHECK(!fclose(f));
	}
	CHECK(!close(top) && !chdir("/") && !umount("/mnt"));
	printf("PASS %s %s\n", mode, scenario);
	/* Let the virtual serial console drain before the shutdown message. */
	usleep(50000);
	reboot(RB_POWER_OFF);
	return 1;
}
