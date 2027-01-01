// SPDX-License-Identifier: GPL-2.0-only
/* Incremental Btrfs subvolume histories backed by one sealed blob store. */
#include "guest.h"

#define LARGE (8 * MIB)
#define MAX_BLOBS 32
#define ROOTS 2
#define WAVES 4
#define MAX_READERS (ROOTS * MAX_BLOBS * (1 + WAVES))
#define GROUP "/cg/bench/"

static unsigned char content[8 * LARGE], buffer[LARGE];
static size_t bytes;
static int count, total;
static int originals[MAX_BLOBS], targets[ROOTS];
static int top, store;
static int links, ordinary, rescan, bind_live, bind_snap, light;
static int snapshot_first, writable, automatic;
static char store_path[32], live_path[ROOTS][64];

static struct object {
	int fd;
	int blob;
	char path[128];
} files[MAX_READERS];

struct cost {
	unsigned long ns;
	unsigned long io;
};

struct stages {
	struct cost publish;
	struct cost first;
	struct cost snapshots;
	struct cost open;
	struct cost cold;
	struct cost warm;
	struct cost late;
	struct cost late_read;
	struct cost limit;
	struct cost repeat;
};

/* Measure guest monotonic time, excluding byte checks. */
static unsigned long now(void)
{
	struct timespec ts;

	CHECK(!clock_gettime(CLOCK_MONOTONIC, &ts));
	return ts.tv_sec * 1000000000UL + ts.tv_nsec;
}

/* Includes metadata and verity reads as well as data reads. */
static unsigned long disk(void)
{
	FILE *f = fopen("/sys/block/vda/stat", "r");
	unsigned long sectors;

	CHECK(f && fscanf(f, "%*s %*s %lu", &sectors) == 1);
	CHECK(!fclose(f));
	return sectors * 512;
}

/* Distinct, repeatable payloads live outside the child's memory cgroup. */
static unsigned char *expected(int i)
{
	return content + bytes * i;
}

/* An observation of the inode's own data mapping, with no data faults. */
static int resident(int fd)
{
	unsigned char v[LARGE / BLOCK];
	void *p = mmap(NULL, bytes, PROT_NONE, MAP_PRIVATE, fd, 0);
	int n = 0;

	CHECK(p != MAP_FAILED && !mincore(p, bytes, v));
	for (size_t i = 0; i < (bytes + BLOCK - 1) / BLOCK; i++)
		n += v[i] & 1;
	CHECK(!munmap(p, bytes));
	return n;
}

/* Record distinct source mappings and per-path alias mappings separately. */
static void residency(const char *stage)
{
	unsigned long before = disk();
	int source = 0, alias = 0;

	for (int i = 0; i < count; i++)
		source += resident(originals[i]);
	for (int i = 0; i < total; i++)
		alias += resident(files[i].fd);
	printf("PAGES %zu %s %d %d %lu\n", bytes, stage, source, alias, disk() - before);
	if (!strcmp(stage, "reopen") || !strcmp(stage, "before_late"))
		CHECK(!source && !alias);
}

/* Original sealing excludes the write, final sync and any publication. */
static void seal_source(int fd)
{
	if (light)
		CHECK(!ioctl(fd, SEAL_BLOB));
	else
		seal(fd, "", FS_VERITY_HASH_ALG_SHA256);
}

static void report(const char *phase, struct cost cost);

/* The same source file is used directly at every destination. */
static void open_roots(int create)
{
	struct cost enable = { 0 }, ingest = { 0 };
	unsigned long start, before;

	top = directory(".");
	if (create)
		make_root(top, store_path, -1);
	store = directory(store_path);
	for (int j = 0; j < ROOTS; j++) {
		if (create) {
			if (links)
				CHECK(!mkdir(live_path[j], 0700));
			else
				make_root(top, live_path[j], -1);
		}
		targets[j] = directory(live_path[j]);
	}
	before = disk();
	start = now();
	for (int i = 0; i < count; i++) {
		char name[32];

		snprintf(name, sizeof(name), "b%d", i);
		if (create) {
			int w = openat(store, name, O_WRONLY | O_CREAT | O_EXCL, 0600);

			CHECK(w >= 0 && write(w, expected(i), bytes) == (ssize_t)bytes);
			CHECK(!close(w));
		}
		originals[i] = reader(store, name);
		if (create) {
			unsigned long t = now();

			seal_source(originals[i]);
			enable.ns += now() - t;
		}
	}
	if (create) {
		CHECK(!syncfs(store));
		ingest.ns = now() - start;
		ingest.io = disk() - before;
		/* No per-file device probes in the timed ingest loop. */
		printf("ENABLE %zu %lu\n", bytes, enable.ns);
		report("ingest", ingest);
	}
}

/* Remount only when the last reference into every tested root is gone. */
static void drop_roots(void)
{
	for (int i = 0; i < total; i++)
		CHECK(!close(files[i].fd));
	for (int i = 0; i < count; i++)
		CHECK(!close(originals[i]));
	for (int j = 0; j < ROOTS; j++)
		CHECK(!close(targets[j]));
	CHECK(!close(store) && !close(top));
	remount();
}

/* Publish after independent enable so the old path also hides unsealed data. */
static int independent(int dir, int src)
{
	char path[64];
	int fd, w = openat(dir, ".", O_TMPFILE | O_RDWR, 0600);

	CHECK(w >= 0 && !ioctl(w, FICLONE, src));
	snprintf(path, sizeof(path), "/proc/self/fd/%d", w);
	fd = reader(AT_FDCWD, path);
	CHECK(!close(w));
	seal(fd, "", FS_VERITY_HASH_ALG_SHA256);
	return fd;
}

/* Time complete publication through a readable fd, including any binding. */
static int publish(int j, int i, const char *name)
{
	int src = originals[i], dir = targets[j], fd;

	if (links) {
		char blob[32];

		snprintf(blob, sizeof(blob), "b%d", i);
		CHECK(!linkat(store, blob, dir, name, 0));
		return reader(dir, name);
	}
	if (ordinary) {
		int w = openat(dir, name, O_RDWR | O_CREAT | O_EXCL, 0600);

		CHECK(w >= 0 && !ioctl(w, FICLONE, src));
		CHECK(!close(w));
		return reader(dir, name);
	}
	if (rescan)
		fd = independent(dir, src);
	else
		fd = ioctl(dir, light ? FICLONE_SEALED : FICLONE_VERITY, &src);
	CHECK(fd >= 0);
	if (bind_live) {
		CHECK(!ioctl(fd, BIND_CACHE, &src));
		if (rescan)
			CHECK(!posix_fadvise(fd, 0, 0, POSIX_FADV_DONTNEED));
	}
	CHECK(!linkat(fd, "", dir, name, AT_EMPTY_PATH));
	return fd;
}

/* Include the first read of each new path, before its snapshot is taken. */
static void read_range(struct cost *cost, int start, int end)
{
	unsigned long before = disk();

	for (int i = start; i < end; i++) {
		unsigned long t = now();

		CHECK(pread(files[i].fd, buffer, bytes, 0) == (ssize_t)bytes);
		cost->ns += now() - t;
		CHECK(!memcmp(buffer, expected(files[i].blob), bytes));
	}
	cost->io += disk() - before;
}

/* Publish one wave into a target, checking all identities outside the timer. */
static void wave(struct cost *cost, int j, int first, int end, char prefix)
{
	int base = total;
	unsigned long before = disk();

	for (int i = first; i < end; i++) {
		char name[32];
		struct object *o = &files[total++];
		unsigned long t;

		o->blob = i;
		snprintf(name, sizeof(name), "%c%d", prefix, i);
		snprintf(o->path, sizeof(o->path), "%s/%s", live_path[j], name);
		t = now();
		o->fd = publish(j, i, name);
		cost->ns += now() - t;
	}
	cost->io += disk() - before;
	for (int i = base; i < total; i++) {
		struct object *o = &files[i];

		check_identity(originals[o->blob], o->fd, links);
		if (light)
			same_id(originals[o->blob], o->fd);
		else if (!ordinary)
			same_digest(originals[o->blob], o->fd);
	}
}

/* Stock hard links require snapshotting the common blob root. */
static void snapshot(struct cost *cost, int j, int gen)
{
	char name[48];
	unsigned long before = disk(), t;

	snprintf(name, sizeof(name), "snap%zu-%d-%d", bytes, j, gen);
	t = now();
	if (writable)
		make_writable_snapshot(top, name, targets[j]);
	else
		make_root(top, name, links ? store : targets[j]);
	cost->ns += now() - t;
	cost->io += disk() - before;
}

/* Rebuild the complete list after remount and bind every eligible open. */
static void history(struct cost *cost)
{
	int live = total;
	unsigned long before = disk(), t;

	for (int g = 1; g <= WAVES; g++) {
		for (int j = 0; j < ROOTS; j++) {
			for (int i = 0; i < count * g / WAVES; i++) {
				struct object *o = &files[total++];

				o->blob = i;
				if (links)
					snprintf(o->path, sizeof(o->path),
						 "snap%zu-%d-%d/t%d/f%d", bytes, j, g, j, i);
				else
					snprintf(o->path, sizeof(o->path),
						 "snap%zu-%d-%d/f%d", bytes, j, g, i);
			}
		}
	}
	t = now();
	open_roots(0);
	for (int i = 0; i < total; i++) {
		struct object *o = &files[i];

		o->fd = reader(AT_FDCWD, o->path);
		if (i < live ? bind_live : bind_snap)
			CHECK(!ioctl(o->fd, BIND_CACHE, &originals[o->blob]));
	}
	cost->ns = now() - t;
	cost->io = disk() - before;
	for (int i = 0; i < total; i++) {
		struct object *o = &files[i];

		check_identity(originals[o->blob], o->fd, links && i < live);
		if (light)
			same_id(originals[o->blob], o->fd);
		else if (!ordinary)
			same_digest(originals[o->blob], o->fd);
	}
}

/* Limit only the guest worker, keeping the reference bytes outside it. */
static void control(const char *path, const char *value)
{
	int fd = open(path, O_WRONLY);
	ssize_t n = strlen(value);

	CHECK(fd >= 0 && write(fd, value, n) == n && !close(fd));
}

/* Emit one aggregate per phase, never microseconds rounded per operation. */
static void report(const char *phase, struct cost cost)
{
	printf("ROW %zu %s %lu %lu\n", bytes, phase, cost.ns, cost.io);
}

/* Start with separate durable, unsealed files and empty data mappings. */
static void cold_seal(void)
{
	struct cost cost = { 0 };
	unsigned long before, t;
	int pages = 0;

	store = directory(store_path);
	for (int i = 0; i < count; i++) {
		char name[32];
		int fd;

		snprintf(name, sizeof(name), "cold%d", i);
		fd = openat(store, name, O_WRONLY | O_CREAT | O_EXCL, 0600);
		CHECK(fd >= 0 && write(fd, expected(i), bytes) == (ssize_t)bytes);
		CHECK(!close(fd));
	}
	CHECK(!syncfs(store) && !close(store));
	remount();
	store = directory(store_path);
	for (int i = 0; i < count; i++) {
		char name[32];

		snprintf(name, sizeof(name), "cold%d", i);
		originals[i] = reader(store, name);
		CHECK(!resident(originals[i]));
	}
	before = disk();
	t = now();
	for (int i = 0; i < count; i++)
		seal_source(originals[i]);
	cost.ns = now() - t;
	cost.io = disk() - before;
	report("cold_enable", cost);
	for (int i = 0; i < count; i++) {
		pages += resident(originals[i]);
		CHECK(!close(originals[i]));
	}
	CHECK(!light || !pages);
	printf("SEALED %zu %d\n", bytes, pages);
	CHECK(!close(store));
	remount();
}

/* The last snapshot of the second target contains every distinct object. */
static void read_history(struct cost *cost)
{
	struct cost seed = { 0 }, rest = { 0 };
	int pages = count * ((bytes + BLOCK - 1) / BLOCK);

	if (!snapshot_first) {
		read_range(cost, 0, total);
		return;
	}
	read_range(&seed, total - count, total);
	if (automatic) {
		int seen = 0;

		for (int i = total - count; i < total; i++)
			seen += resident(files[i].fd);
		CHECK(seen == pages);
	}
	read_range(&rest, 0, total - count);
	report("seed", seed);
	report("rest", rest);
	cost->ns = seed.ns + rest.ns;
	cost->io = seed.io + rest.io;
}

/* Publish warm, read the full history cold, then publish again from cold blobs. */
static void trial(int kib)
{
	struct stages s = { 0 };
	unsigned long before;

	bytes = kib * KIB;
	count = bytes == LARGE ? 8 : MAX_BLOBS;
	total = 0;
	snprintf(store_path, sizeof(store_path), "store%d", kib);
	for (int j = 0; j < ROOTS; j++) {
		if (links)
			snprintf(live_path[j], sizeof(live_path[j]), "%s/t%d", store_path, j);
		else
			snprintf(live_path[j], sizeof(live_path[j]), "work%d-%d", kib, j);
	}
	open_roots(1);
	residency("initial");
	for (int g = 1; g <= WAVES; g++) {
		for (int j = 0; j < ROOTS; j++) {
			int base = total;

			wave(&s.publish, j, count * (g - 1) / WAVES, count * g / WAVES, 'f');
			read_range(&s.first, base, total);
			snapshot(&s.snapshots, j, g);
		}
	}
	report("publish", s.publish);
	report("first", s.first);
	report("snapshots", s.snapshots);
	drop_roots();
	history(&s.open);
	residency("reopen");
	read_history(&s.cold);
	residency("cold");
	read_range(&s.warm, 0, total);
	report("open", s.open);
	report("cold", s.cold);
	report("warm", s.warm);
	if (bytes == LARGE) {
		control(GROUP "memory.max", "134217728");
		read_range(&s.limit, 0, total);
		read_range(&s.repeat, 0, total);
		report("limit", s.limit);
		report("repeat", s.repeat);
		control(GROUP "memory.max", "max");
	}
	drop_roots();
	total = 0;
	open_roots(0);
	residency("before_late");
	before = disk();
	for (int j = 0; j < ROOTS; j++)
		wave(&s.late, j, 0, count, 'r');
	residency("published");
	printf("WINDOW %zu %lu\n", bytes, disk() - before);
	read_range(&s.late_read, 0, total);
	report("late", s.late);
	report("late_read", s.late_read);
	drop_roots();
	cold_seal();
}

/* Rotate the layout sizes identically within each fresh VM. */
int main(int argc, char **argv)
{
	static const int sizes[] = { 1, 2, 3, 4, 6, 16, 64, 8192 };
	unsigned int x = 17;
	int status;
	pid_t child;

	setup();
	CHECK(argc == 2);
	printf("BEGIN %s\n", argv[1]);
	ordinary = !strcmp(argv[1], "plain");
	links = !strcmp(argv[1], "links") || !strcmp(argv[1], "ideal");
	rescan = !strcmp(argv[1], "rescan");
	writable = !strcmp(argv[1], "autorw");
	automatic = writable || !strcmp(argv[1], "autoro");
	snapshot_first = automatic || !strcmp(argv[1], "manual") || !strcmp(argv[1], "private");
	light = snapshot_first || !strcmp(argv[1], "light") || !strcmp(argv[1], "idcopy");
	bind_live = rescan || !strcmp(argv[1], "bound") || !strcmp(argv[1], "light") ||
		    !strcmp(argv[1], "manual");
	bind_snap = bind_live || !strcmp(argv[1], "ideal");
	CHECK(ordinary || links || light || bind_live || !strcmp(argv[1], "copy"));
	CHECK(!mount("cgroup2", "/cg", "cgroup2", 0, NULL));
	CHECK(!mkdir("/cg/bench", 0700));
	control("/cg/cgroup.subtree_control", "+memory");
	for (size_t i = 0; i < sizeof(content); i++) {
		x ^= x << 13;
		x ^= x >> 17;
		x ^= x << 5;
		content[i] = x;
	}
	CHECK(!chdir("/"));
	child = fork();
	CHECK(child >= 0);
	if (!child) {
		control(GROUP "cgroup.procs", "0");
		CHECK(!chdir("/mnt"));
		for (size_t i = 0; i < sizeof(sizes) / sizeof(*sizes); i++)
			trial(sizes[i]);
		_exit(0);
	}
	CHECK(waitpid(child, &status, 0) == child && !status);
	finish(argv[1]);
	return 1;
}
