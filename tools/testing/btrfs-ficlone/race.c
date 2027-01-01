// SPDX-License-Identifier: GPL-2.0-only
/* Separate guest workload. Race buffered source reads with transfers and destination writes. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/fs.h>
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <unistd.h>

#define BYTES (1024UL * 1024)
#define ROUNDS 96
#define PAGE_BYTES 4096

static unsigned char original[BYTES], changed[BYTES], scratch[BYTES], concurrent[BYTES];
static atomic_uint reads;
static atomic_bool done;
static int src;

/* A failure on either thread must terminate the disposable guest. */
static void fail(const char *what, int line)
{
	printf("FAIL line=%d %s errno=%d\n", line, what, errno);
	reboot(RB_POWER_OFF);
	_exit(1);
}

#define CHECK(cond) do { if (!(cond)) fail(#cond, __LINE__); } while (0)

/* A reader with no inode lock must never see the destination's new bytes. */
static void *read_source(void *unused)
{
	(void)unused;
	while (!atomic_load(&done)) {
		CHECK(pread(src, concurrent, BYTES, 0) == BYTES);
		CHECK(!memcmp(concurrent, original, BYTES));
		atomic_fetch_add(&reads, 1);
	}
	return NULL;
}

/* The destination has no other reader, so residency counts actual transfers. */
static size_t transferred(int dst)
{
	unsigned char vec[BYTES / PAGE_BYTES];
	void *map = mmap(NULL, BYTES, PROT_READ, MAP_PRIVATE, dst, 0);
	size_t pages = 0;

	CHECK(map != MAP_FAILED && !mincore(map, BYTES, vec));
	CHECK(!munmap(map, BYTES));
	for (size_t i = 0; i < sizeof(vec); i++)
		pages += vec[i] & 1;
	return pages;
}

/* Repeatedly clone one immutable source, overwrite the clone and drop it. */
int main(void)
{
	pthread_t reader;
	size_t moved = 0;

	if (getpid() != 1)
		return 2;
	setbuf(stdout, NULL);
	CHECK(!mount("devtmpfs", "/dev", "devtmpfs", 0, NULL));
	CHECK(!mount("/dev/vda", "/mnt", "btrfs", 0, "nodiscard"));
	CHECK(!chdir("/mnt") && sysconf(_SC_PAGESIZE) == PAGE_BYTES);
	src = open("src", O_RDWR | O_CREAT | O_EXCL, 0600);
	CHECK(src >= 0);
	for (size_t i = 0; i < BYTES; i++)
		original[i] = i ^ (i >> 12);
	memset(changed, 0x59, BYTES);
	CHECK(write(src, original, BYTES) == BYTES && !fdatasync(src));
	CHECK(!posix_fadvise(src, 0, 0, POSIX_FADV_NOREUSE));
	CHECK(!pthread_create(&reader, NULL, read_source, NULL));
	while (!atomic_load(&reads))
		sched_yield();
	for (int i = 0; i < ROUNDS; i++) {
		int dst = open("dst", O_RDWR | O_CREAT | O_EXCL, 0600);

		CHECK(dst >= 0 && !posix_fadvise(dst, 0, 0, POSIX_FADV_WILLNEED));
		CHECK(!ioctl(dst, FICLONE, src));
		moved += transferred(dst);
		CHECK(pread(dst, scratch, BYTES, 0) == BYTES);
		CHECK(!memcmp(scratch, original, BYTES));
		CHECK(pwrite(dst, changed, BYTES, 0) == BYTES);
		CHECK(pread(src, scratch, BYTES, 0) == BYTES);
		CHECK(!memcmp(scratch, original, BYTES));
		CHECK(pread(dst, scratch, BYTES, 0) == BYTES);
		CHECK(!memcmp(scratch, changed, BYTES));
		CHECK(!close(dst) && !unlink("dst"));
	}
	atomic_store(&done, 1);
	CHECK(!pthread_join(reader, NULL));
	CHECK(moved && atomic_load(&reads) > 1);
	CHECK(!close(src) && !unlink("src") && !chdir("/") && !umount("/mnt"));
	printf("RACE rounds=%d reads=%u moved=%zu possible=%lu\n", ROUNDS,
	       atomic_load(&reads), moved, ROUNDS * BYTES / PAGE_BYTES);
	puts("PASS race");
	reboot(RB_POWER_OFF);
	return 1;
}
