// SPDX-License-Identifier: GPL-2.0-only
/* Exercise an immutable ID without requiring an original file or donor cache. */
#include "guest.h"
#include <pthread.h>
#include <stdatomic.h>

#define DATA_SIZE (3 * BLOCK + 123)
static unsigned char data[DATA_SIZE], actual[DATA_SIZE];

/* Verify bytes through the inode's own mapping, before any cache binding. */
static void check_bytes(int fd, size_t size)
{
	struct stat st;

	CHECK(!fstat(fd, &st) && st.st_size == (off_t)size);
	memset(actual, 0, sizeof(actual));
	CHECK(pread(fd, actual, size, 0) == (ssize_t)size);
	CHECK(!memcmp(actual, data, size));
}

/* Make the last shared mapping outlive its writable descriptor. */
static void reject_writers(int dir)
{
	int w = openat(dir, "busy", O_CREAT | O_EXCL | O_RDWR, 0600);
	int r = reader(dir, "busy");
	unsigned char *p;

	CHECK(w >= 0 && write(w, data, BLOCK) == BLOCK);
	CHECK(ioctl(r, SEAL_BLOB) < 0 && errno == ETXTBSY);
	p = mmap(NULL, BLOCK, PROT_READ | PROT_WRITE, MAP_SHARED, w, 0);
	CHECK(p != MAP_FAILED && !close(w));
	p[0] ^= 1;
	CHECK(ioctl(r, SEAL_BLOB) < 0 && errno == ETXTBSY);
	p[0] ^= 1;
	CHECK(!munmap(p, BLOCK) && !ioctl(r, SEAL_BLOB));
	check_bytes(r, BLOCK);
	CHECK(!close(r));
}

/* A failed writable open must not truncate the file as a side effect. */
static void frozen(int dir, const char *name)
{
	CHECK(openat(dir, name, O_RDWR) < 0 && errno == EPERM);
	CHECK(openat(dir, name, O_RDONLY | O_TRUNC) < 0 && errno == EPERM);
}

/* Verify that only explicit whole-file clones inherit the ID. */
static void lineage(size_t size)
{
	struct fsverity_enable_arg enable = {
		.version = 1, .hash_algorithm = FS_VERITY_HASH_ALG_SHA256, .block_size = BLOCK,
	};
	unsigned char id[16], other[16];
	struct btrfs_ioctl_vol_args_v2 args = { 0 };
	char snap[32], path[64];
	struct stat st;
	int top = directory("."), store = directory("store"), live = directory("work");
	int src, dst, again, equal, w, tmp, verity;

	snprintf(snap, sizeof(snap), "view%zu", size);
	snprintf(path, sizeof(path), "%s/x", snap);
	for (int i = 0; i < 3; i++) {
		const char *name = i == 0 ? "src" : i == 1 ? "equal" : "verity";

		w = openat(store, name, O_CREAT | O_EXCL | O_WRONLY, 0600);
		CHECK(w >= 0 && write(w, data, size) == (ssize_t)size && !close(w));
	}
	src = reader(store, "src");
	equal = reader(store, "equal");
	verity = reader(store, "verity");
	CHECK(ioctl(src, GET_BLOB_ID, id) < 0 && errno == ENODATA);
	CHECK(ioctl(live, FICLONE_SEALED, &src) < 0 && errno == ENODATA);
	CHECK(!ioctl(src, SEAL_BLOB) && !ioctl(equal, SEAL_BLOB));
	CHECK(ioctl(src, SEAL_BLOB) < 0 && errno == EEXIST);
	CHECK(!ioctl(src, GET_BLOB_ID, id) && !ioctl(equal, GET_BLOB_ID, other));
	CHECK(memcmp(id, other, sizeof(id)));
	CHECK(ioctl(equal, BIND_CACHE, &src) < 0 && errno == EBADE);
	CHECK(ioctl(src, FS_IOC_ENABLE_VERITY, &enable) < 0 && errno == EPERM);
	seal(verity, "", FS_VERITY_HASH_ALG_SHA256);
	CHECK(ioctl(verity, SEAL_BLOB) < 0 && errno == EOPNOTSUPP);
	CHECK(ioctl(src, BIND_CACHE, &verity) < 0 && errno == EBADE);
	CHECK(ioctl(live, FICLONE_SEALED, &verity) < 0 && errno == ENODATA);
	CHECK(ioctl(live, FICLONE_VERITY, &src) < 0 && errno == ENODATA);
	CHECK(!close(verity) && !unlinkat(store, "verity", 0));
	CHECK(!close(equal) && !unlinkat(store, "equal", 0));
	frozen(store, "src");
	CHECK(truncate("store/src", 0) < 0 && errno == EPERM);
	w = openat(live, "mutable", O_CREAT | O_EXCL | O_RDWR, 0600);
	CHECK(w >= 0 && !ioctl(w, FICLONE, src));
	CHECK(ioctl(w, GET_BLOB_ID, other) < 0 && errno == ENODATA);
	CHECK(pwrite(w, "!", 1, 0) == 1 && !close(w));
	CHECK(!unlinkat(live, "mutable", 0));
	check_bytes(src, size);
	tmp = ioctl(live, FICLONE_SEALED, &src);
	CHECK(tmp >= 0 && !close(tmp));
	dst = ioctl(live, FICLONE_SEALED, &src);
	CHECK(dst >= 0 && !fstat(dst, &st) && !st.st_nlink);
	CHECK((fcntl(dst, F_GETFL) & O_ACCMODE) == O_RDONLY);
	CHECK(fcntl(dst, F_GETFD) == FD_CLOEXEC);
	check_identity(src, dst, 0);
	same_id(src, dst);
	CHECK(!linkat(dst, "", live, "x", AT_EMPTY_PATH));
	CHECK(!fchmod(dst, 0644));
	CHECK(!fstat(src, &st) && (st.st_mode & 0777) == 0600);
	frozen(live, "x");
	again = ioctl(store, FICLONE_SEALED, &dst);
	CHECK(again >= 0 && !linkat(again, "", store, "second", AT_EMPTY_PATH));
	same_id(src, again);
	check_bytes(again, size);
	make_root(top, snap, live);
	tmp = directory(snap);
	CHECK(ioctl(tmp, BTRFS_IOC_SEND, NULL) < 0 && errno == EOPNOTSUPP);
	CHECK(!close(tmp));
	args.fd = live;
	snprintf(args.name, sizeof(args.name), "writable%zu", size);
	CHECK(!ioctl(top, BTRFS_IOC_SNAP_CREATE_V2, &args));
	tmp = reader(top, path);
	same_id(src, tmp);
	CHECK(!ioctl(tmp, BIND_CACHE, &again));
	CHECK(!unlinkat(store, "src", 0) && !close(src));
	CHECK(!unlinkat(store, "second", 0) && !close(again));
	CHECK(!unlinkat(live, "x", 0) && !close(dst));
	check_bytes(tmp, size);
	CHECK(!close(tmp) && !close(store) && !close(live) && !close(top));
	remount();
	tmp = reader(AT_FDCWD, path);
	CHECK(!ioctl(tmp, GET_BLOB_ID, other) && !memcmp(id, other, sizeof(id)));
	check_bytes(tmp, size);
	CHECK(!close(tmp));
	live = directory(args.name);
	frozen(live, "x");
	tmp = reader(live, "x");
	CHECK(!ioctl(tmp, GET_BLOB_ID, other) && !memcmp(id, other, sizeof(id)));
	check_bytes(tmp, size);
	CHECK(!close(tmp) && !close(live));
	printf("LINEAGE %zu\n", size);
}

static atomic_int stop, writes;

/* Exercise open, write and release against deny_write_access(). */
static void *writer(void *arg)
{
	(void)arg;
	while (!atomic_load(&stop)) {
		int fd = open("race", O_WRONLY);

		if (fd < 0) {
			CHECK(errno == ETXTBSY || errno == EPERM);
			continue;
		}
		CHECK(pwrite(fd, data, BLOCK, 0) == BLOCK);
		atomic_fetch_add(&writes, 1);
		CHECK(!close(fd));
		usleep(10);
	}
	return NULL;
}

/* After sealing succeeds no racing writer may change the bytes or reopen. */
static void stress(void)
{
	int fd = open("race", O_RDONLY | O_CREAT | O_EXCL, 0600);
	pthread_t thread;
	int done;

	CHECK(fd >= 0 && !pthread_create(&thread, NULL, writer, NULL));
	while (atomic_load(&writes) < 20)
		usleep(10);
	while (ioctl(fd, SEAL_BLOB)) {
		CHECK(errno == ETXTBSY);
		usleep(1);
	}
	done = atomic_load(&writes);
	usleep(20000);
	atomic_store(&stop, 1);
	CHECK(!pthread_join(thread, NULL) && atomic_load(&writes) == done);
	check_bytes(fd, BLOCK);
	CHECK(!close(fd));
}

/* Leave a linked clone and a separate witness for a different guest kernel. */
static void create(void)
{
	unsigned char id[16];
	int top = directory("."), src, dst, w;

	w = open("source", O_WRONLY | O_CREAT | O_EXCL, 0600);
	CHECK(w >= 0 && write(w, data, DATA_SIZE) == DATA_SIZE && !close(w));
	src = reader(top, "source");
	CHECK(!ioctl(src, SEAL_BLOB) && !ioctl(src, GET_BLOB_ID, id));
	dst = ioctl(top, FICLONE_SEALED, &src);
	CHECK(dst >= 0 && !linkat(dst, "", top, "survivor", AT_EMPTY_PATH));
	w = open("witness", O_WRONLY | O_CREAT | O_EXCL, 0600);
	CHECK(w >= 0 && write(w, id, sizeof(id)) == sizeof(id) && !close(w));
	CHECK(!unlink("source") && !close(src) && !fsync(dst) && !close(dst));
	CHECK(!syncfs(top) && !close(top));
}

/* Log a seal on an existing inode, then power off without a clean unmount. */
static void log_existing_seal(const char *mode)
{
	unsigned char id[16];
	int w = open("survivor", O_WRONLY | O_CREAT | O_EXCL, 0600);
	int fd = open("witness", O_WRONLY | O_CREAT | O_EXCL, 0600);
	int src;

	if (!strcmp(mode, "loglater")) {
		int seed = open("seed", O_CREAT | O_EXCL | O_RDONLY, 0600);

		CHECK(seed >= 0 && !ioctl(seed, SEAL_BLOB) && !close(seed));
	}
	CHECK(w >= 0 && fd >= 0 && write(w, data, DATA_SIZE) == DATA_SIZE);
	CHECK(!close(w) && !syncfs(fd));
	src = reader(AT_FDCWD, "survivor");
	CHECK(!ioctl(src, SEAL_BLOB) && !ioctl(src, GET_BLOB_ID, id));
	CHECK(write(fd, id, sizeof(id)) == sizeof(id));
	CHECK(!fsync(src) && !fsync(fd));
	printf("PASS %s\n", mode);
	usleep(100000);
	reboot(RB_POWER_OFF);
	_exit(1);
}

/* Enforcement must persist with creation disabled. */
static void verify(void)
{
	unsigned char id[16], witness[16];
	int src = reader(AT_FDCWD, "survivor"), fd = reader(AT_FDCWD, "witness");

	CHECK(read(fd, witness, sizeof(witness)) == sizeof(witness));
	CHECK(ioctl(fd, SEAL_BLOB) < 0 && errno == ENOTTY);
	CHECK(!ioctl(src, GET_BLOB_ID, id) && !memcmp(id, witness, sizeof(id)));
	frozen(AT_FDCWD, "survivor");
	check_bytes(src, DATA_SIZE);
	CHECK(!close(src) && !close(fd));
}

/* The parent kernel has no knowledge of the private incompatibility bit. */
static void check_unsupported_mount(void)
{
	CHECK(getpid() == 1);
	setbuf(stdout, NULL);
	CHECK(!mount("devtmpfs", "/dev", "devtmpfs", 0, NULL));
	CHECK(!access("/dev/vda", F_OK));
	CHECK(mount("/dev/vda", "/mnt", "btrfs", 0, "nodiscard") < 0);
	printf("REFUSED errno=%d\nPASS refuse\n", errno);
	usleep(100000);
	reboot(RB_POWER_OFF);
	_exit(1);
}

/* All cases run on guest-owned images. */
int main(int argc, char **argv)
{
	int top;

	CHECK(argc == 2);
	if (!strcmp(argv[1], "refuse"))
		check_unsupported_mount();
	setup();
	for (size_t i = 0; i < DATA_SIZE; i++)
		data[i] = i * 7 + 13;
	if (!strcmp(argv[1], "create")) {
		create();
	} else if (!strcmp(argv[1], "logseal") || !strcmp(argv[1], "loglater")) {
		log_existing_seal(argv[1]);
	} else if (!strcmp(argv[1], "verify") || !strcmp(argv[1], "replay") ||
		   !strcmp(argv[1], "recover")) {
		verify();
		/* Drain the verbose boot log before emitting the serial marker. */
		usleep(500000);
	} else {
		CHECK(!strcmp(argv[1], "seals"));
		top = directory(".");
		make_root(top, "store", -1);
		make_root(top, "work", -1);
		reject_writers(top);
		CHECK(!close(top));
		stress();
		lineage(0);
		lineage(1024);
		lineage(BLOCK);
		lineage(DATA_SIZE);
	}
	finish(argv[1]);
	return 1;
}
