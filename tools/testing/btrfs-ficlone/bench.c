// SPDX-License-Identifier: GPL-2.0-only
/* Guest PID 1. All data is synthetic and lives on the disposable virtio disk. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/fiemap.h>
#include <linux/fs.h>
#include <linux/mman.h>
#include <openssl/sha.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#define MIB (1024UL * 1024)
#define CAPACITY (64 * MIB)
#define PAGE_BYTES 4096
#define SECTOR_BYTES 512
#define REPEATS 5
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))

static unsigned char data[CAPACITY], buf[CAPACITY];
static const char *variant;

/* Do not leave the VM running after a bad result. */
static void fail(const char *what, int line)
{
	printf("FAIL line=%d %s errno=%d\n", line, what, errno);
	reboot(RB_POWER_OFF);
	_exit(1);
}

#define CHECK(cond) do { if (!(cond)) fail(#cond, __LINE__); } while (0)

/* Time the syscalls separately from the residency and disk probes. */
static uint64_t now(void)
{
	struct timespec t;

	CHECK(clock_gettime(CLOCK_MONOTONIC, &t) == 0);
	return (uint64_t)t.tv_sec * 1000000000 + t.tv_nsec;
}

/* Read sectors completed on the guest device, including metadata I/O. */
static unsigned long long read_bytes(void)
{
	unsigned long long sectors;
	FILE *f = fopen("/sys/block/vda/stat", "r");

	CHECK(f && fscanf(f, "%*s %*s %llu", &sectors) == 1);
	CHECK(fclose(f) == 0);
	return sectors * SECTOR_BYTES;
}

/* Caller owns both files. mincore reports pages without faulting them in. */
static size_t resident(int fd, size_t n)
{
	unsigned char vec[CAPACITY / PAGE_BYTES];
	void *addr = mmap(NULL, n, PROT_READ, MAP_PRIVATE, fd, 0);
	size_t count = 0;

	CHECK(addr != MAP_FAILED && n <= CAPACITY);
	CHECK(mincore(addr, n, vec) == 0);
	CHECK(munmap(addr, n) == 0);
	for (size_t i = 0; i < (n + PAGE_BYTES - 1) / PAGE_BYTES; i++)
		count += vec[i] & 1;
	return count * PAGE_BYTES;
}

/* Create a distinct, empty inode for every clone. */
static int create_file(const char *name)
{
	int fd = open(name, O_RDWR | O_CREAT | O_EXCL, 0600);

	CHECK(fd >= 0);
	return fd;
}

/* Free space and cached pages before the next trial. */
static void cleanup(int src, int dst)
{
	CHECK(close(dst) == 0 && close(src) == 0);
	CHECK(unlink("dst") == 0 && unlink("src") == 0);
}

/* Read the first shared extent on disk to check the clone really is a reflink. */
static uint64_t physical(int fd)
{
	struct {
		struct fiemap map;
		struct fiemap_extent extent;
	} r = { .map = { .fm_length = ~0ULL, .fm_extent_count = 1,
			 .fm_flags = FIEMAP_FLAG_SYNC } };

	CHECK(ioctl(fd, FS_IOC_FIEMAP, &r) == 0);
	CHECK(r.map.fm_mapped_extents && (r.extent.fe_flags & FIEMAP_EXTENT_SHARED));
	return r.extent.fe_physical;
}

/* Charge the two advice syscalls to the transfer variant. */
static void clone_file(int src, int dst, size_t n)
{
	if (!strcmp(variant, "move")) {
		CHECK(posix_fadvise(src, 0, n, POSIX_FADV_NOREUSE) == 0);
		CHECK(posix_fadvise(dst, 0, n, POSIX_FADV_WILLNEED) == 0);
	}
	CHECK(ioctl(dst, FICLONE, src) == 0);
}

/* Copied clean pages must not start independent data writeback. */
static void check_clean(int fd)
{
	struct cachestat_range range = { 0 };
	struct cachestat stats;

	CHECK(syscall(SYS_cachestat, fd, &range, &stats, 0) == 0);
	CHECK(!stats.nr_dirty && !stats.nr_writeback);
}

/* Check partial-page EOF, independent edits to hot pages, and cold readback. */
static void check_cow(void)
{
	const size_t n = MIB + 123;
	int src = create_file("src"), dst = create_file("dst");
	unsigned char changed = data[0] ^ 0xff;
	struct stat st;

	CHECK(write(src, data, n) == (ssize_t)n);
	clone_file(src, dst, n);
	CHECK(fstat(dst, &st) == 0 && st.st_size == (off_t)n);
	check_clean(dst);
	printf("COW variant=%s resident=%zu size=%zu\n", variant, resident(dst, n), n);
	CHECK(physical(src) == physical(dst));
	CHECK(pwrite(src, &changed, 1, 0) == 1);
	CHECK(pread(dst, buf, n, 0) == (ssize_t)n && !memcmp(buf, data, n));
	CHECK(pwrite(dst, &changed, 1, PAGE_BYTES) == 1);
	CHECK(pread(src, buf, n, 0) == (ssize_t)n && buf[0] == changed);
	CHECK(!memcmp(buf + 1, data + 1, n - 1));
	CHECK(fsync(dst) == 0 && fsync(src) == 0);
	CHECK(posix_fadvise(dst, 0, 0, POSIX_FADV_DONTNEED) == 0);
	CHECK(resident(dst, n) == 0);
	CHECK(pread(dst, buf, n, 0) == (ssize_t)n && buf[PAGE_BYTES] == changed);
	buf[PAGE_BYTES] = data[PAGE_BYTES];
	CHECK(!memcmp(buf, data, n));
	cleanup(src, dst);
}

/* Exercise sparse holes, overwrite of a populated target and a mapped source. */
static void check_edges(void)
{
	int src = create_file("src"), dst = create_file("dst");
	const size_t n = 3 * PAGE_BYTES;
	unsigned char *map;

	CHECK(write(src, data, PAGE_BYTES) == PAGE_BYTES);
	CHECK(pwrite(src, data, PAGE_BYTES, 2 * PAGE_BYTES) == PAGE_BYTES);
	clone_file(src, dst, n);
	CHECK(pread(dst, buf, n, 0) == (ssize_t)n);
	CHECK(!memcmp(buf, data, PAGE_BYTES) && !memcmp(buf + 2 * PAGE_BYTES, data, PAGE_BYTES));
	for (size_t i = PAGE_BYTES; i < 2 * PAGE_BYTES; i++)
		CHECK(buf[i] == 0);
	CHECK(pwrite(src, data, n, 0) == (ssize_t)n);
	clone_file(src, dst, n);
	CHECK(!resident(dst, n));
	CHECK(pread(dst, buf, n, 0) == (ssize_t)n && !memcmp(buf, data, n));
	CHECK(ftruncate(dst, 0) == 0);
	map = mmap(NULL, n, PROT_WRITE | PROT_READ, MAP_SHARED, src, 0);
	CHECK(map != MAP_FAILED);
	map[0] ^= 1;
	clone_file(src, dst, n);
	CHECK(!resident(dst, n));
	map[0] ^= 1;
	CHECK(pread(dst, buf, n, 0) == (ssize_t)n && buf[0] == (data[0] ^ 1));
	CHECK(!memcmp(buf + 1, data + 1, n - 1));
	CHECK(munmap(map, n) == 0);
	cleanup(src, dst);
}

/* Read actual guest page frame numbers, then drop the mapping before cloning. */
static void frames(int fd, uint64_t *pfns, size_t pages)
{
	const size_t n = pages * PAGE_BYTES;
	unsigned char *map = mmap(NULL, n, PROT_READ, MAP_SHARED, fd, 0);
	int pm = open("/proc/self/pagemap", O_RDONLY);

	CHECK(map != MAP_FAILED && pm >= 0);
	CHECK(!memcmp(map, data, n));
	for (size_t i = 0; i < pages; i++) {
		off_t off = ((uintptr_t)map / PAGE_BYTES + i) * sizeof(*pfns);

		CHECK(pread(pm, &pfns[i], sizeof(*pfns), off) == sizeof(*pfns));
		CHECK(pfns[i] & (1ULL << 63));
		pfns[i] &= (1ULL << 55) - 1;
		CHECK(pfns[i]);
	}
	CHECK(close(pm) == 0 && munmap(map, n) == 0);
}

/* Transfer keeps the same physical pages. Copying keeps two distinct sets. */
static void check_frames(void)
{
	uint64_t before[16], after[16];
	const size_t pages = ARRAY_SIZE(before), n = pages * PAGE_BYTES;
	int src = create_file("src"), dst = create_file("dst");
	int moving = !strcmp(variant, "move");

	CHECK(write(src, data, n) == (ssize_t)n && !fdatasync(src));
	frames(src, before, pages);
	clone_file(src, dst, n);
	CHECK(resident(src, n) == (moving ? 0 : n));
	CHECK(resident(dst, n) == n);
	frames(dst, after, pages);
	for (size_t i = 0; i < pages; i++)
		CHECK((before[i] == after[i]) == moving);
	printf("FRAMES same=%zu total=%zu\n", moving ? pages : 0, pages);
	cleanup(src, dst);
}

/* Missing, partial, reset, consumed and independently opened hints must not move pages. */
static void check_advice(void)
{
	const size_t n = 2 * PAGE_BYTES;
	int src = create_file("src"), dst = create_file("dst");
	int other = open("dst", O_RDWR);

	CHECK(other >= 0 && write(src, data, n) == (ssize_t)n);
	for (int i = 0; i < 6; i++) {
		CHECK(ftruncate(dst, 0) == 0);
		if (i != 1)
			CHECK(!posix_fadvise(src, 0, n, POSIX_FADV_NOREUSE));
		if (i == 1)
			CHECK(!posix_fadvise(src, 0, n, POSIX_FADV_NORMAL));
		if (i == 1 || i == 3 || i == 4)
			CHECK(!posix_fadvise(dst, 0, i == 3 ? n - 1 : n, POSIX_FADV_WILLNEED));
		if (i == 4)
			CHECK(!posix_fadvise(dst, 0, n, POSIX_FADV_NORMAL));
		if (i == 5)
			CHECK(!posix_fadvise(other, 0, n, POSIX_FADV_WILLNEED));
		CHECK(ioctl(dst, FICLONE, src) == 0);
		CHECK(resident(src, n) == n && !resident(dst, n));
		CHECK(pread(dst, buf, n, 0) == (ssize_t)n && !memcmp(buf, data, n));
	}
	CHECK(close(other) == 0);
	cleanup(src, dst);
}

/* A splice pipe holds an extra reference. Its page must stay in the source. */
static void check_busy(void)
{
	const size_t n = 3 * PAGE_BYTES;
	int src = create_file("src"), dst = create_file("dst");
	int pipefd[2];
	loff_t off = PAGE_BYTES;

	CHECK(write(src, data, n) == (ssize_t)n && !fdatasync(src));
	CHECK(pipe(pipefd) == 0);
	CHECK(splice(src, &off, pipefd[1], NULL, PAGE_BYTES, 0) == PAGE_BYTES);
	clone_file(src, dst, n);
	CHECK(resident(src, n) == PAGE_BYTES && resident(dst, n) == n - PAGE_BYTES);
	CHECK(read(pipefd[0], buf, PAGE_BYTES) == PAGE_BYTES);
	CHECK(!memcmp(buf, data + PAGE_BYTES, PAGE_BYTES));
	CHECK(close(pipefd[0]) == 0 && close(pipefd[1]) == 0);
	CHECK(pread(dst, buf, n, 0) == (ssize_t)n && !memcmp(buf, data, n));
	cleanup(src, dst);
}

/* A bad checksum must leave just its own page for the normal read path. */
static void check_mismatch(void)
{
	const size_t n = 3 * PAGE_BYTES;
	int src = create_file("src"), dst = create_file("dst");
	unsigned long long before, delta;
	unsigned char vec[3];
	void *map;

	CHECK(!strcmp(variant, "checked") || !strcmp(variant, "move"));
	CHECK(write(src, data, n) == (ssize_t)n);
	clone_file(src, dst, n);
	check_clean(dst);
	if (!strcmp(variant, "move"))
		CHECK(resident(src, n) == PAGE_BYTES);
	map = mmap(NULL, n, PROT_READ, MAP_PRIVATE, dst, 0);
	CHECK(map != MAP_FAILED && mincore(map, n, vec) == 0);
	CHECK(munmap(map, n) == 0);
	CHECK((vec[0] & 1) && !(vec[1] & 1) && (vec[2] & 1));
	before = read_bytes();
	CHECK(pread(dst, buf, n, 0) == (ssize_t)n && !memcmp(buf, data, n));
	delta = read_bytes() - before;
	CHECK(delta == PAGE_BYTES);
	printf("MISMATCH cached=101 read_bytes=%llu bytes_match=yes\n", delta);
	cleanup(src, dst);
}

/* A file without data checksums must get no speculative pages in checked mode. */
static void check_nodatasum(void)
{
	int src = create_file("src"), dst = create_file("dst");
	int flags = FS_NOCOW_FL;

	CHECK(ioctl(src, FS_IOC_SETFLAGS, &flags) == 0);
	CHECK(ioctl(dst, FS_IOC_SETFLAGS, &flags) == 0);
	CHECK(write(src, data, MIB) == MIB);
	clone_file(src, dst, MIB);
	CHECK(resident(dst, MIB) == 0);
	CHECK(pread(dst, buf, MIB, 0) == MIB && !memcmp(buf, data, MIB));
	cleanup(src, dst);
}

/* Each row measures FICLONE, read plus SHA-256, then a read without networking. */
static void trial(const char *state, size_t n, int rep)
{
	int src = create_file("src"), dst = create_file("dst");
	unsigned char expected[SHA256_DIGEST_LENGTH], got[SHA256_DIGEST_LENGTH];
	uint64_t start, clone_ns, read_ns, hash_ns, again_ns, revisit_ns;
	unsigned long long before, cloned, verified, again;
	size_t src_hot, dst_hot, src_left;

	CHECK(write(src, data, n) == (ssize_t)n);
	if (strcmp(state, "fresh"))
		CHECK(fdatasync(src) == 0);
	if (!strcmp(state, "cold"))
		CHECK(posix_fadvise(src, 0, 0, POSIX_FADV_DONTNEED) == 0);
	else if (!strcmp(state, "half"))
		CHECK(posix_fadvise(src, n / 2, 0, POSIX_FADV_DONTNEED) == 0);
	if (strcmp(state, "cold") && strcmp(state, "half")) {
		CHECK(pread(src, buf, n, 0) == (ssize_t)n);
		CHECK(SHA256(buf, n, expected));
	} else {
		CHECK(SHA256(data, n, expected));
	}
	src_hot = resident(src, n);
	before = read_bytes();
	start = now();
	clone_file(src, dst, n);
	clone_ns = now() - start;
	cloned = read_bytes();
	dst_hot = resident(dst, n);
	src_left = resident(src, n);
	check_clean(dst);

	start = now();
	CHECK(pread(dst, buf, n, 0) == (ssize_t)n);
	read_ns = now() - start;
	CHECK(SHA256(buf, n, got));
	hash_ns = now() - start - read_ns;
	CHECK(!memcmp(got, expected, sizeof(got)));
	verified = read_bytes();
	start = now();
	CHECK(pread(dst, buf, n, 0) == (ssize_t)n);
	again_ns = now() - start;
	again = read_bytes();
	CHECK(!memcmp(buf, data, n));
	start = now();
	CHECK(pread(src, buf, n, 0) == (ssize_t)n);
	revisit_ns = now() - start;
	CHECK(!memcmp(buf, data, n));
	printf("ROW,%s,%s,%zu,%d,%zu,%zu,%llu,%llu,%llu,%lu,%lu,%lu,%lu,%zu,%llu,%lu\n",
	       variant, state, n, rep, src_hot, dst_hot, cloned - before,
	       verified - cloned, again - verified, clone_ns, read_ns, hash_ns, again_ns,
	       src_left, read_bytes() - again, revisit_ns);
	cleanup(src, dst);
}

/* Identify the actual booted implementation rather than trusting a run label. */
static const char *implementation(void)
{
	FILE *f = fopen("/sys/module/btrfs/parameters/clone_cache_copy", "r");
	int flag;

	if (!f && errno == ENOENT)
		return "stock";
	CHECK(f);
	flag = fgetc(f);
	CHECK(fclose(f) == 0 && (flag == 'Y' || flag == 'N'));
	if (flag == 'N') {
		f = fopen("/sys/module/btrfs/parameters/clone_cache_move", "r");
		if (!f && errno == ENOENT)
			return "off";
		CHECK(f);
		flag = fgetc(f);
		CHECK(fclose(f) == 0 && (flag == 'Y' || flag == 'N'));
		return flag == 'Y' ? "move" : "off";
	}
	f = fopen("/sys/module/btrfs/parameters/clone_cache_verify", "r");
	if (!f && errno == ENOENT)
		return "on";
	CHECK(f);
	flag = fgetc(f);
	CHECK(fclose(f) == 0 && (flag == 'Y' || flag == 'N'));
	return flag == 'Y' ? "checked" : "on";
}

/* Run only as PID 1 on a newly formatted, disposable guest disk. */
int main(int argc, char **argv)
{
	static const size_t sizes[] = { 65536, MIB, 16 * MIB, CAPACITY };
	uint32_t x = 1;

	if (getpid() != 1)
		return 2;
	setbuf(stdout, NULL);
	CHECK(mount("devtmpfs", "/dev", "devtmpfs", 0, NULL) == 0);
	CHECK(mount("sysfs", "/sys", "sysfs", 0, NULL) == 0);
	CHECK(mount("proc", "/proc", "proc", 0, NULL) == 0);
	CHECK(mount("/dev/vda", "/mnt", "btrfs", 0, "nodiscard") == 0);
	CHECK(chdir("/mnt") == 0 && sysconf(_SC_PAGESIZE) == PAGE_BYTES);
	variant = implementation();
	printf("BEGIN %s\n", variant);
	for (size_t i = 0; i < CAPACITY; i++) {
		x = x * 1664525U + 1013904223U;
		data[i] = x >> 24;
	}
	memset(buf, 1, sizeof(buf));
	if (argc == 2 && !strcmp(argv[1], "mismatch")) {
		check_mismatch();
		CHECK(chdir("/") == 0 && umount("/mnt") == 0);
		puts("PASS mismatch");
		reboot(RB_POWER_OFF);
		return 1;
	}
	if (!strcmp(variant, "move")) {
		check_advice();
		check_busy();
	}
	if (!strcmp(variant, "checked") || !strcmp(variant, "move"))
		check_nodatasum();
	if (strcmp(variant, "stock") && strcmp(variant, "off"))
		check_frames();
	check_cow();
	check_edges();
	trial("warmup", MIB, 0);
	for (int rep = 1; rep <= REPEATS; rep++) {
		for (size_t j = 0; j < ARRAY_SIZE(sizes); j++) {
			size_t n = sizes[(j + rep) % ARRAY_SIZE(sizes)];

			trial("fresh", n, rep);
			trial("synced", n, rep);
		}
		trial("cold", 16 * MIB, rep);
		trial("half", 16 * MIB, rep);
	}
	CHECK(chdir("/") == 0 && umount("/mnt") == 0);
	printf("PASS %s\n", variant);
	reboot(RB_POWER_OFF);
	return 1;
}
