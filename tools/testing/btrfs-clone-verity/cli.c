// SPDX-License-Identifier: GPL-2.0-only
/* Test independent, unprivileged CLI readers of pre-existing snapshots. */
#include "guest.h"
#include <pthread.h>

#define SIZE (8 * MIB)
#define PAGES (SIZE / BLOCK)
#define WORKERS 8
#define RUNS 8
static unsigned char data[SIZE], output[SIZE + 1];
static char witness[64];
static int automatic;

/* Count all virtio reads, including unrelated Btrfs metadata. */
static unsigned long disk(void)
{
	FILE *f = fopen("/sys/block/vda/stat", "r");
	unsigned long sectors;

	CHECK(f && fscanf(f, "%*s %*s %lu", &sectors) == 1 && !fclose(f));
	return sectors * 512;
}

/* Observe a native mapping without reading its contents. */
static int pages(const char *name)
{
	int fd = reader(AT_FDCWD, name);
	unsigned char vec[PAGES];
	int count = 0;
	void *p = mmap(NULL, SIZE, PROT_NONE, MAP_PRIVATE, fd, 0);

	CHECK(p != MAP_FAILED && !mincore(p, SIZE, vec));
	for (size_t i = 0; i < PAGES; i++)
		count += vec[i] & 1;
	CHECK(!munmap(p, SIZE) && !close(fd));
	return count;
}

/* Drain the pipe in the parent and compare every byte or the prepared digest. */
static void cli(const char *tool, const char *path, int save)
{
	char input[128];
	size_t got = 0;
	unsigned long before = disk();
	int fds[2], status;
	pid_t pid;

	CHECK(!pipe(fds));
	pid = fork();
	CHECK(pid >= 0);
	if (!pid) {
		CHECK(!close(fds[0]) && dup2(fds[1], STDOUT_FILENO) == STDOUT_FILENO);
		CHECK(!close(fds[1]) && !setgid(1000) && !setuid(1000));
		if (!strcmp(tool, "cat"))
			execl("/bin/cat", "cat", path, NULL);
		else if (!strcmp(tool, "dd")) {
			snprintf(input, sizeof(input), "if=%s", path);
			execl("/bin/dd", "dd", input, "bs=128K", "status=none", NULL);
		} else {
			execl("/bin/sha256sum", "sha256sum", path, NULL);
		}
		_exit(127);
	}
	CHECK(!close(fds[1]));
	while (got < sizeof(output)) {
		ssize_t n = read(fds[0], output + got, sizeof(output) - got);

		CHECK(n >= 0);
		if (!n)
			break;
		got += n;
	}
	CHECK(!close(fds[0]) && waitpid(pid, &status, 0) == pid && !status);
	if (!strcmp(tool, "sha256sum")) {
		CHECK(got > sizeof(witness));
		if (save)
			memcpy(witness, output, sizeof(witness));
		else
			CHECK(!memcmp(witness, output, sizeof(witness)));
	} else {
		CHECK(got == SIZE && !memcmp(output, data, SIZE));
	}
	printf("CLI %s %s %lu %d\n", tool, path, disk() - before, pages(path));
}

/* A stock writable reflink with identical bytes is a negative control. */
static void prepare(void)
{
	int top = directory("."), store, work, src, dst, w;

	make_root(top, "store", -1);
	make_root(top, "work", -1);
	store = directory("store");
	work = directory("work");
	CHECK(!fchmod(store, 0755) && !fchmod(work, 0755));
	w = open("store/x", O_CREAT | O_EXCL | O_WRONLY, 0644);
	CHECK(w >= 0 && write(w, data, SIZE) == SIZE && !close(w));
	src = reader(store, "x");
	CHECK(!ioctl(src, SEAL_BLOB));
	dst = ioctl(work, FICLONE_SEALED, &src);
	CHECK(dst >= 0 && !fchmod(dst, 0644));
	CHECK(!linkat(dst, "", work, "x", AT_EMPTY_PATH));
	same_id(src, dst);
	CHECK(!close(dst));
	w = open("work/plain", O_CREAT | O_EXCL | O_WRONLY, 0644);
	CHECK(w >= 0 && !ioctl(w, FICLONE, src) && !close(w));
	make_root(top, "one", work);
	make_root(top, "two", work);
	make_writable_snapshot(top, "branch", work);
	CHECK(!close(work) && !close(store) && !close(src) && !close(top));
	cli("sha256sum", "store/x", 1);
	w = open("witness", O_CREAT | O_EXCL | O_WRONLY, 0600);
	CHECK(w >= 0 && write(w, witness, sizeof(witness)) == sizeof(witness));
	CHECK(!syncfs(w) && !close(w));
}

/* Test splice directly since individual coreutils versions choose different paths. */
static void splice_file(const char *path)
{
	int fd = reader(AT_FDCWD, path), fds[2];
	unsigned long before = disk();
	size_t off = 0;

	CHECK(!pipe(fds));
	while (off < SIZE) {
		ssize_t n = splice(fd, NULL, fds[1], NULL, SIZE - off, 0);

		CHECK(n > 0 && read(fds[0], output + off, n) == n);
		off += n;
	}
	CHECK(!memcmp(data, output, SIZE));
	CHECK(!close(fds[0]) && !close(fds[1]) && !close(fd));
	printf("SPLICE %s %lu %d\n", path, disk() - before, pages(path));
}

/* Confirm that snapshot flags and data immutability are independent. */
static void snapshot_flags(const char *path, int readonly)
{
	int dir = directory(path);
	__u64 flags;

	CHECK(!ioctl(dir, BTRFS_IOC_SUBVOL_GETFLAGS, &flags));
	CHECK(!!(flags & BTRFS_SUBVOL_RDONLY) == readonly);
	CHECK(openat(dir, "x", O_RDWR) < 0);
	if (readonly) {
		CHECK(openat(dir, "plain", O_RDWR) < 0 && errno == EROFS);
	} else {
		int w = openat(dir, "plain", O_RDWR);

		CHECK(w >= 0 && !close(w));
	}
	CHECK(!close(dir));
}

/* Change just the subvolume flag, then verify that alias selection is stable. */
static void toggle_branch(int alias)
{
	int dir = directory("branch");
	__u64 flags = BTRFS_SUBVOL_RDONLY;

	CHECK(!ioctl(dir, BTRFS_IOC_SUBVOL_SETFLAGS, &flags));
	snapshot_flags("branch", 1);
	cli("cat", "branch/x", 0);
	CHECK(pages("branch/x") == alias);
	flags = 0;
	CHECK(!ioctl(dir, BTRFS_IOC_SUBVOL_SETFLAGS, &flags) && !close(dir));
	snapshot_flags("branch", 0);
	cli("dd", "branch/x", 0);
	CHECK(pages("branch/x") == alias);
}

/* Prove the boundary of the optimization on a previously redirected alias. */
static void native_reads(void)
{
	int fd = open("two/x", O_RDONLY | O_DIRECT);
	unsigned long before;
	void *buf, *p;

	CHECK(fd >= 0 && !posix_memalign(&buf, BLOCK, SIZE));
	/* Avoid coupling the result to faults on a new destination buffer. */
	memset(buf, 0xff, SIZE);
	before = disk();
	CHECK(read(fd, buf, SIZE) == SIZE && !memcmp(buf, data, SIZE));
	CHECK(!close(fd));
	free(buf);
	printf("DIRECT two/x %lu %d\n", disk() - before, pages("two/x"));
	CHECK(disk() - before >= SIZE);
	CHECK(!pages("work/x"));
	fd = reader(AT_FDCWD, "work/x");
	before = disk();
	p = mmap(NULL, SIZE, PROT_READ, MAP_PRIVATE, fd, 0);
	CHECK(p != MAP_FAILED && !memcmp(p, data, SIZE));
	CHECK(!munmap(p, SIZE) && !close(fd));
	printf("MMAP work/x %lu %d\n", disk() - before, pages("work/x"));
	CHECK(pages("work/x") == PAGES);
}

/* The first command exits before the next alias is opened. */
static void exercise(void)
{
	int fd = reader(AT_FDCWD, "witness");
	int alias = automatic ? 0 : PAGES;

	CHECK(read(fd, witness, sizeof(witness)) == sizeof(witness) && !close(fd));
	cli("sha256sum", "one/x", 0);
	CHECK(pages("one/x") == PAGES);
	cli("cat", "two/x", 0);
	CHECK(pages("two/x") == alias);
	cli("dd", "branch/x", 0);
	CHECK(pages("branch/x") == alias);
	cli("sha256sum", "work/x", 0);
	CHECK(pages("work/x") == alias);
	splice_file("store/x");
	CHECK(pages("store/x") == alias);
	snapshot_flags("one", 1);
	snapshot_flags("branch", 0);
	toggle_branch(alias);
	if (automatic)
		native_reads();

	cli("cat", "one/plain", 0);
	cli("dd", "two/plain", 0);
	CHECK(pages("one/plain") == PAGES && pages("two/plain") == PAGES);
	remount();
	cli("dd", "branch/x", 0);
	cli("sha256sum", "two/x", 0);
	CHECK(pages("branch/x") == PAGES && pages("two/x") == alias);

	/* Drop cache only in this disposable VM. No open file pins the owner. */
	sync();
	fd = open("/proc/sys/vm/drop_caches", O_WRONLY);
	CHECK(fd >= 0 && write(fd, "3", 1) == 1 && !close(fd));
	CHECK(!pages("branch/x") && !pages("two/x"));
	cli("cat", "two/x", 0);
	cli("dd", "one/x", 0);
	CHECK(pages("two/x") == PAGES && pages("one/x") == alias);
}

static pthread_barrier_t gate;
static const char *const paths[] = { "one/x", "two/x", "branch/x", "store/x", "work/x" };

/* Synchronize cold misses on the same sealed ID across different roots. */
static void *racer(void *arg)
{
	const char *name = arg;
	unsigned char buf[128 * KIB];
	int fd = reader(AT_FDCWD, name);
	int rc = pthread_barrier_wait(&gate);

	CHECK(!rc || rc == PTHREAD_BARRIER_SERIAL_THREAD);
	for (size_t pos = 0; pos < SIZE; pos += sizeof(buf)) {
		CHECK(pread(fd, buf, sizeof(buf), pos) == sizeof(buf));
		CHECK(!memcmp(buf, data + pos, sizeof(buf)));
	}
	CHECK(!close(fd));
	return NULL;
}

/* Repeated remounts must discard the index and allow a fresh election. */
static void stress(void)
{
	struct btrfs_ioctl_vol_args args = { .name = "one" };
	const size_t count = sizeof(paths) / sizeof(*paths);
	pthread_t threads[WORKERS];
	int top;

	prepare();
	CHECK(!pthread_barrier_init(&gate, NULL, WORKERS));
	for (int round = 0; round < RUNS; round++) {
		int sum = 0;

		remount();
		for (int j = 0; j < WORKERS; j++)
			CHECK(!pthread_create(&threads[j], NULL, racer,
					      (void *)paths[j % count]));
		for (int j = 0; j < WORKERS; j++)
			CHECK(!pthread_join(threads[j], NULL));
		for (size_t j = 0; j < count; j++)
			sum += pages(paths[j]);
		CHECK(sum == PAGES);
	}
	CHECK(!pthread_barrier_destroy(&gate));
	remount();
	cli("dd", "one/x", 0);
	CHECK(!mount("/mnt", "/cg", NULL, MS_BIND, NULL));
	cli("dd", "/cg/two/x", 0);
	CHECK(pages("two/x") == PAGES);
	CHECK(!umount("/cg"));
	CHECK(!chown("branch/x", 1234, 1234));
	cli("dd", "branch/x", 0);
	CHECK(pages("branch/x") == PAGES);
	remount();
	cli("dd", "one/x", 0);
	top = directory(".");
	CHECK(!ioctl(top, BTRFS_IOC_SNAP_DESTROY, &args) && !close(top));
	cli("dd", "two/x", 0);
	cli("cat", "work/x", 0);
	CHECK(pages("two/x") == PAGES && !pages("work/x"));
}

/* The preparation kernel predates the automatic lookup. */
int main(int argc, char **argv)
{
	unsigned int x = 73;

	setup();
	CHECK(argc == 2);
	for (size_t i = 0; i < sizeof(data); i++) {
		x ^= x << 13;
		x ^= x >> 17;
		x ^= x << 5;
		data[i] = x;
	}
	if (!strcmp(argv[1], "prepare")) {
		prepare();
	} else if (!strcmp(argv[1], "stress")) {
		stress();
	} else {
		automatic = !strcmp(argv[1], "cliauto");
		CHECK(automatic || !strcmp(argv[1], "clioff") || !strcmp(argv[1], "clilocal"));
		exercise();
	}
	finish(argv[1]);
	return 1;
}
