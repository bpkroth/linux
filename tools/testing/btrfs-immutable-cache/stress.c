// SPDX-License-Identifier: GPL-2.0-only
/* PID 1. Race explicit binding, buffered reads, seek and reclaim in one VM. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/btrfs.h>
#include <linux/fs.h>
#include <linux/fsverity.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <unistd.h>

#define BIND_CACHE _IOW(BTRFS_IOCTL_MAGIC, 250, int)
#define LEN (1024 * 1024 + 117)
#define READERS 4
#define BINDERS 4
#define THREADS (BINDERS + READERS + 2)
#define ROUNDS 12
#define READS 256
#define CHUNK 8192

static unsigned char data[LEN], check[LEN];
static pthread_barrier_t gate;
static atomic_int winners;
static int source, alias, control;

/* A failed worker must invalidate the whole result. */
static void fail(const char *what, int line)
{
	printf("FAIL %d %s errno=%d\n", line, what, errno);
	reboot(RB_POWER_OFF);
	_exit(1);
}

#define CHECK(x) do { if (!(x)) fail(#x, __LINE__); } while (0)

/* Make an independently sealed file, possibly from an existing clone. */
static int create_file(const char *path, int parent)
{
	struct fsverity_enable_arg arg = {
		.version = 1,
		.hash_algorithm = FS_VERITY_HASH_ALG_SHA256,
		.block_size = 4096,
	};
	int w = open(path, O_RDWR | O_CREAT | O_EXCL, 0600);
	int r;

	CHECK(w >= 0);
	if (parent >= 0)
		CHECK(!ioctl(w, FICLONE, parent));
	else
		CHECK(write(w, data, LEN) == LEN);
	r = open(path, O_RDONLY);
	CHECK(r >= 0);
	CHECK(ioctl(r, FS_IOC_ENABLE_VERITY, &arg) < 0 && errno == ETXTBSY);
	CHECK(!close(w));
	if (parent >= 0 && !control)
		CHECK(ioctl(r, BIND_CACHE, &parent) < 0 && errno == ENODATA);
	CHECK(!ioctl(r, FS_IOC_ENABLE_VERITY, &arg));
	CHECK(open(path, O_WRONLY) < 0 && errno == EPERM);
	return r;
}

/* Readers may observe either mapping and must see the same bytes and EOF. */
static void *worker(void *arg)
{
	unsigned int id = (uintptr_t)arg;
	unsigned int state = id + 1;
	unsigned char scratch[CHUNK];
	int fd = dup(alias);
	int ret;

	CHECK(fd >= 0);
	ret = pthread_barrier_wait(&gate);
	CHECK(!ret || ret == PTHREAD_BARRIER_SERIAL_THREAD);
	if (id < BINDERS) {
		if (control) {
			struct stat st;

			CHECK(!fstat(fd, &st));
		} else if (!ioctl(fd, BIND_CACHE, &source))
			atomic_fetch_add(&winners, 1);
		else
			CHECK(errno == EALREADY);
	} else if (id < BINDERS + READERS) {
		for (int i = 0; i < READS; i++) {
			unsigned int pos = rand_r(&state) % LEN;
			ssize_t want = LEN - pos < CHUNK ? LEN - pos : CHUNK;

			CHECK(pread(fd, scratch, CHUNK, pos) == want);
			CHECK(!memcmp(scratch, data + pos, want));
			CHECK(pread(fd, scratch, CHUNK, LEN) == 0);
		}
	} else if (id == THREADS - 2) {
		for (int i = 0; i < 64; i++) {
			CHECK(!posix_fadvise(source, 0, 0, POSIX_FADV_DONTNEED));
			CHECK(!posix_fadvise(fd, 0, 0, POSIX_FADV_DONTNEED));
		}
	} else {
		for (int i = 0; i < 128; i++) {
			CHECK(lseek(fd, 0, SEEK_DATA) == 0);
			CHECK(lseek(fd, 0, SEEK_HOLE) == LEN);
		}
	}
	CHECK(!close(fd));
	return NULL;
}

/* Losing the donor's last path and descriptor must leave the binding live. */
static void exercise(void)
{
	pthread_t threads[THREADS];
	unsigned char *map;
	int wrong, copy;

	source = create_file("original", -1);
	alias = create_file("clone", source);
	data[LEN - 1] ^= 1;
	wrong = create_file("different", -1);
	data[LEN - 1] ^= 1;
	if (!control) {
		CHECK(ioctl(alias, BIND_CACHE, &wrong) < 0 && errno == EBADE);
		CHECK(ioctl(alias, BIND_CACHE, &alias) < 0 && errno == EINVAL);
	}
	CHECK(!close(wrong) && !unlink("different"));
	CHECK(!posix_fadvise(alias, 0, 0, POSIX_FADV_DONTNEED));
	atomic_store(&winners, 0);
	CHECK(!pthread_barrier_init(&gate, NULL, THREADS));
	for (uintptr_t i = 0; i < THREADS; i++)
		CHECK(!pthread_create(&threads[i], NULL, worker, (void *)i));
	for (int i = 0; i < THREADS; i++)
		CHECK(!pthread_join(threads[i], NULL));
	CHECK(!pthread_barrier_destroy(&gate));
	CHECK(atomic_load(&winners) == !control);

	CHECK(!posix_fadvise(source, 0, 0, POSIX_FADV_DONTNEED));
	CHECK(!unlink("original") && !close(source));
	copy = dup(alias);
	CHECK(copy >= 0 && !close(alias));
	CHECK(!unlink("clone"));
	CHECK(pread(copy, check, LEN, 0) == LEN && !memcmp(check, data, LEN));
	map = mmap(NULL, LEN, PROT_READ, MAP_SHARED, copy, 0);
	CHECK(map != MAP_FAILED && !memcmp(map, data, LEN));
	CHECK(!munmap(map, LEN) && !close(copy));
}

/* A successful unmount per round checks final reference release. */
int main(int argc, char **argv)
{
	unsigned int seed = 73;

	if (getpid() != 1 || argc != 2)
		return 2;
	control = !strcmp(argv[1], "control");
	setbuf(stdout, NULL);
	printf("BEGIN stress %s\n", argv[1]);
	CHECK(!mount("devtmpfs", "/dev", "devtmpfs", 0, NULL));
	CHECK(!mount("proc", "/proc", "proc", 0, NULL));
	CHECK(!mount("sysfs", "/sys", "sysfs", 0, NULL));
	for (int i = 0; i < LEN; i++)
		data[i] = rand_r(&seed);
	for (int i = 0; i < ROUNDS; i++) {
		CHECK(!mount("/dev/vda", "/mnt", "btrfs", 0, "nodiscard"));
		CHECK(!chdir("/mnt"));
		exercise();
		CHECK(!chdir("/") && !umount("/mnt"));
		printf("ROUND %d\n", i);
	}
	printf("PASS stress\n");
	usleep(100000);
	reboot(RB_POWER_OFF);
	return 1;
}
