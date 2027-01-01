// SPDX-License-Identifier: GPL-2.0-only
/* Exercise the unbound destination long after the original is gone. */
#include "guest.h"

#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#define MAX_SIZE (9 * MIB + 117)
static unsigned char data[MAX_SIZE], actual[MAX_SIZE];

/* Compare the descriptor and all levels of the Merkle tree byte for byte. */
static void same_metadata(int src, int dst, unsigned int type)
{
	unsigned char a[BLOCK], b[BLOCK];
	struct fsverity_read_metadata_arg arg = {
		.metadata_type = type,
		.length = BLOCK,
	};
	int n;

	do {
		arg.buf_ptr = (uintptr_t)a;
		n = ioctl(src, FS_IOC_READ_VERITY_METADATA, &arg);
		CHECK(n >= 0);
		arg.buf_ptr = (uintptr_t)b;
		CHECK(ioctl(dst, FS_IOC_READ_VERITY_METADATA, &arg) == n);
		CHECK(!memcmp(a, b, n));
		arg.offset += n;
	} while (n == BLOCK);
}

/* Exercise orphan cleanup, independent metadata and true subvolume snapshots. */
static void exercise(int n, size_t size)
{
	int top = directory("."), blobs = directory("blobs"), live = directory("live");
	int src, dst, snap, copy, tmp;
	char name[32], path[64];
	struct stat st;

	snprintf(name, sizeof(name), "obj%d", n);
	snprintf(path, sizeof(path), "snap%d", n);
	tmp = openat(blobs, name, O_CREAT | O_EXCL | O_WRONLY, 0600);
	CHECK(tmp >= 0);
	if (n == 5) {
		CHECK(pwrite(tmp, data, BLOCK, 0) == BLOCK);
		CHECK(pwrite(tmp, data + size - 1, 1, size - 1) == 1);
		memset(data + BLOCK, 0, size - BLOCK - 1);
	} else {
		CHECK(write(tmp, data, size) == (ssize_t)size);
	}
	CHECK(!close(tmp));
	src = reader(blobs, name);
	CHECK(ioctl(live, FICLONE_VERITY, &src) < 0 && errno == ENODATA);
	seal(src, "test salt", n % 2 ? FS_VERITY_HASH_ALG_SHA512 : FS_VERITY_HASH_ALG_SHA256);
	CHECK(linkat(blobs, name, live, name, 0) < 0 && errno == EXDEV);
	tmp = ioctl(live, FICLONE_VERITY, &src);
	CHECK(tmp >= 0 && !close(tmp));
	dst = ioctl(live, FICLONE_VERITY, &src);
	CHECK(dst >= 0);
	CHECK((fcntl(dst, F_GETFL) & O_ACCMODE) == O_RDONLY);
	CHECK(fcntl(dst, F_GETFD) == FD_CLOEXEC);
	CHECK(!fstat(dst, &st) && st.st_nlink == 0);
	check_identity(src, dst, 0);
	same_digest(src, dst);
	same_metadata(src, dst, FS_VERITY_METADATA_TYPE_DESCRIPTOR);
	if (size > BLOCK)
		same_metadata(src, dst, FS_VERITY_METADATA_TYPE_MERKLE_TREE);
	CHECK(!linkat(dst, "", live, name, AT_EMPTY_PATH));
	CHECK(openat(live, name, O_WRONLY) < 0 && errno == EPERM);
	CHECK(!fchmod(dst, 0400));
	CHECK(!fstat(src, &st) && (st.st_mode & 0777) == 0600);
	make_root(top, path, live);
	snap = directory(path);
	copy = reader(snap, name);
	check_identity(dst, copy, 0);
	same_digest(src, copy);
	CHECK(ioctl(snap, FICLONE_VERITY, &src) < 0 && errno == EROFS);
	CHECK(!ioctl(copy, BIND_CACHE, &src));
	CHECK(!unlinkat(blobs, name, 0) && !close(src));
	CHECK(!unlinkat(live, name, 0) && !close(dst));
	CHECK(pread(copy, actual, size, 0) == (ssize_t)size && !memcmp(actual, data, size));
	CHECK(!close(copy) && !close(snap) && !close(blobs) && !close(live) && !close(top));
	remount();
	snap = directory(path);
	copy = reader(snap, name);
	memset(actual, 0, size);
	CHECK(pread(copy, actual, size, 0) == (ssize_t)size && !memcmp(actual, data, size));
	CHECK(pread(copy, actual, 1, size) == 0);
	CHECK(!close(copy) && !close(snap));
	printf("CHECKED %zu\n", size);
}

/* Competing independent clones may publish exactly one immutable name. */
static void compete(int scoped)
{
	int blobs = directory("blobs"), live = directory("live");
	int w = openat(blobs, "content", O_CREAT | O_EXCL | O_WRONLY, 0600);
	int src, dst, wins = 0;
	int gate[2];

	CHECK(w >= 0 && write(w, data, MAX_SIZE) == MAX_SIZE && !close(w));
	src = reader(blobs, "content");
	seal(src, "", FS_VERITY_HASH_ALG_SHA256);
	if (scoped) {
		CHECK(ioctl(live, FICLONE_VERITY, &src) < 0 && errno == EXDEV);
		dst = ioctl(blobs, FICLONE_VERITY, &src);
		CHECK(dst >= 0);
		same_digest(src, dst);
		CHECK(!close(dst));
		goto out;
	}
	CHECK(!pipe(gate));
	for (int i = 0; i < 4; i++) {
		pid_t pid = fork();

		CHECK(pid >= 0);
		if (!pid) {
			char start;
			int won;

			CHECK(read(gate[0], &start, 1) == 1);
			dst = ioctl(live, FICLONE_VERITY, &src);
			CHECK(dst >= 0);
			same_digest(src, dst);
			won = !linkat(dst, "", live, "winner", AT_EMPTY_PATH);
			CHECK(won || errno == EEXIST);
			CHECK(!close(dst));
			_exit(won ? 2 : 0);
		}
	}
	CHECK(write(gate[1], "xxxx", 4) == 4);
	for (int i = 0; i < 4; i++) {
		int status;

		CHECK(wait(&status) > 0 && WIFEXITED(status));
		CHECK(WEXITSTATUS(status) == 0 || WEXITSTATUS(status) == 2);
		wins += WEXITSTATUS(status) == 2;
	}
	CHECK(wins == 1 && !close(gate[0]) && !close(gate[1]));
	dst = reader(live, "winner");
	same_digest(src, dst);
	CHECK(pread(dst, actual, MAX_SIZE, 0) == MAX_SIZE && !memcmp(actual, data, MAX_SIZE));
	CHECK(!close(dst));
	printf("CHECKED race\n");
out:
	CHECK(!close(src) && !close(blobs) && !close(live));
}

/* Cover inline, one-block, tail, multi-level, empty and sparse data. */
int main(int argc, char **argv)
{
	static const size_t sizes[] = { 1024, BLOCK, 4097, MAX_SIZE, 0, MAX_SIZE };
	unsigned int x = 73;
	int top;

	setup();
	top = directory(".");
	make_root(top, "blobs", -1);
	make_root(top, "live", -1);
	CHECK(!close(top));
	for (size_t i = 0; i < sizeof(data); i++) {
		x ^= x << 13;
		x ^= x >> 17;
		x ^= x << 5;
		data[i] = x;
	}
	CHECK(argc == 2);
	compete(!strcmp(argv[1], "scoped"));
	if (!strcmp(argv[1], "scoped"))
		finish("scoped");
	for (size_t i = 0; i < ARRAY_SIZE(sizes); i++)
		exercise(i, sizes[i]);
	finish("edges");
	return 1;
}
