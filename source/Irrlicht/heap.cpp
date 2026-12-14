// Copyright (C) 2026 Maksym H.
// This file is part of the "Irrlicht Engine".
// SPDX-License-Identifier: CC0-1.0

// Operators new and delete for Android: blocks of up to 256 KB, malloc for the rest

#include <algorithm>
#include <android/set_abort_message.h>
#include <array>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <new>
#include <numeric>
#include <pthread.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <unistd.h>
#include <utility>

namespace {

constexpr bool IS_64BIT = sizeof(void *) == 8;

// Steps of 16 bytes up to 256, then 8 steps for each doubling
constexpr int CLASSES = 16 + 10 * 8;
constexpr size_t MAX_SIZE = 256 * 1024;

constexpr size_t SLAB_SIZE = 64 * 1024;
constexpr size_t SPACE_SIZE = IS_64BIT ? 1024 * 1024 * 1024 : 4 * 1024 * 1024;
// All addresses on 32 bits, the only space on 64
constexpr int SLABS = IS_64BIT ? SPACE_SIZE / SLAB_SIZE : 65536;
constexpr size_t ALIGNMENT = 16;

// From this size idle blocks lose their pages one by one, smaller ones by whole slabs
constexpr size_t BIG_SIZE = 16 * 1024;
constexpr size_t THREAD_BYTES = 32 * 1024; // of each class
constexpr size_t BATCH_BYTES = 8 * 1024;

constexpr int getClass(size_t size)
{
	if (size <= 256)
		return (size - 1) / ALIGNMENT;
	const int bit = 31 - __builtin_clz(unsigned(size - 1));
	return 16 + (bit - 8) * 8 + (((size - 1) >> (bit - 3)) & 7);
}

constexpr auto SIZES = [] {
	std::array<uint32_t, CLASSES> sizes{};
	for (int c = 0; c < CLASSES; ++c) {
		const int step = c % 8 + 1;
		sizes[c] = c < 16 ? (c + 1) * ALIGNMENT : (8 + step) << ((c - 16) / 8 + 5);
	}
	return sizes;
}();

struct Block {
	Block *next;
	uint64_t mark; // set while the block is free
};

// Free neighbours without pages, it lies in the first of them
struct Run : Block {
	int count;
};

struct Bin {
	Block *head;
	int count;
	int max_count;
};

struct ThreadCache {
	std::array<Bin, CLASSES> bins;
};

constexpr ThreadCache EMPTY_CACHE = [] {
	ThreadCache cache{};
	for (int l = 0; l < CLASSES; ++l)
		if (SIZES[l] <= BIG_SIZE)
			cache.bins[l].max_count = std::max<int>(THREAD_BYTES / SIZES[l], 2);
	return cache;
}();

struct List {
	std::mutex mutex;
	Block *head = nullptr;
	Block *clean = nullptr; // without pages, linked by s_clean_next
	char *fresh = nullptr;
	char *fresh_end = nullptr;
	int count = 0; // in head
	int min_count = 0; // since the last trim
	int freed = 0; // since the last sort
	Run *runs = nullptr;
	int idle_passes = 0; // of the trimmer
};

// Not destroyed at exit, while other threads still free memory
[[clang::no_destroy]] std::array<List, CLASSES> s_lists;
[[clang::no_destroy]] std::mutex s_slab_mutex;
pthread_once_t s_once = PTHREAD_ONCE_INIT;
pthread_key_t s_key;

char *s_base = nullptr; // of the space on 64 bits
bool s_no_more_space = false;
uint8_t s_slab_list[SLABS + 1]; // the list number + 1, 0 for memory of malloc
int s_next_slab = 0, s_end_slab = 0;
int s_spare_slabs[SLABS];
int s_spare_count = 0;
Block *s_clean_next[SLABS * (SLAB_SIZE / BIG_SIZE)];

// SLABS for memory of malloc on 64 bits
inline size_t getSlab(const void *p)
{
	return std::min<size_t>((uintptr_t(p) - uintptr_t(s_base)) / SLAB_SIZE, SLABS);
}

// Counted as a number: the base is null on 32 bits
inline char *getAddress(size_t offset)
{
	return (char *)(uintptr_t(s_base) + offset);
}

inline Block *&cleanNext(Block *block)
{
	return s_clean_next[(uintptr_t(block) - uintptr_t(s_base)) / BIG_SIZE];
}

// The address twice: on 32 bits data can be equal to one by chance
inline uint64_t getMark(const void *p)
{
	const uint64_t address = uintptr_t(p);
	return ~(address << 32 | address);
}

[[noreturn]] void fail(const char *message)
{
	android_set_abort_message(message);
	abort();
}

void *mallocOrThrow(size_t size)
{
	void *p = malloc(size);
	if (!p)
		throw std::bad_alloc();
	return p;
}

bool addSpace()
{
	if (s_no_more_space)
		return false;
	void *p = mmap(nullptr, SPACE_SIZE, PROT_READ | PROT_WRITE,
			MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
	// Asked for once on 64 bits, and not again after a refusal on 32
	s_no_more_space = IS_64BIT || p == MAP_FAILED;
	if (p == MAP_FAILED)
		return false;
	char *start = static_cast<char *>(p) + (-uintptr_t(p) & (SLAB_SIZE - 1));
	if (IS_64BIT)
		s_base = start;
	s_next_slab = getSlab(start);
	s_end_slab = s_next_slab + SPACE_SIZE / SLAB_SIZE - 1; // one less for the skipped start
	return true;
}

char *takeSlabs(int list, int n)
{
	std::lock_guard lock(s_slab_mutex);
	int slab;
	if (n == 1 && s_spare_count) {
		slab = s_spare_slabs[--s_spare_count];
	} else {
		if (s_end_slab - s_next_slab < n) {
			const int rest = s_end_slab - s_next_slab;
			int *spare = s_spare_slabs + s_spare_count;
			std::iota(spare, spare + rest, s_next_slab);
			s_spare_count += rest;
			s_next_slab = s_end_slab;
			if (!addSpace())
				return nullptr;
		}
		slab = std::exchange(s_next_slab, s_next_slab + n);
	}
	memset(s_slab_list + slab, list + 1, n);
	return getAddress(size_t(slab) * SLAB_SIZE);
}

// Blocks no thread needed since the last trim lose their pages
void trimBigBlocks(int l)
{
	List &list = s_lists[l];
	Block *idle;
	{
		std::lock_guard lock(list.mutex);
		Block **end = &list.head;
		for (int i = list.count - list.min_count; i > 0; --i)
			end = &(*end)->next;
		idle = std::exchange(*end, nullptr);
		list.count -= list.min_count;
		list.min_count = list.count;
	}
	const uintptr_t page = getpagesize();
	while (idle) {
		Block *block = std::exchange(idle, idle->next);
		void *p = block;
		const size_t skip = -uintptr_t(p) & (page - 1);
		madvise(static_cast<char *>(p) + skip, (SIZES[l] - skip) & -page, MADV_DONTNEED);
		std::lock_guard lock(list.mutex);
		cleanNext(block) = std::exchange(list.clean, block);
	}
}

// False when the blocks cover no whole page
bool addRun(List &list, Block *first, int count, size_t size)
{
	void *p = first;
	const uintptr_t page = getpagesize();
	const size_t skip = sizeof(Run) + (-(uintptr_t(p) + sizeof(Run)) & (page - 1));
	if (count * size < skip + page)
		return false;
	madvise(static_cast<char *>(p) + skip, (count * size - skip) & -page, MADV_DONTNEED);
	Run *run = static_cast<Run *>(first);
	run->count = count;
	std::lock_guard lock(list.mutex);
	run->next = std::exchange(list.runs, run);
	return true;
}

// Sorts free blocks by address and gives away the slabs that are free as a whole,
// then the free pages of the other slabs, when nobody needed the blocks since the last pass
void sortSmallBlocks(int l)
{
	List &list = s_lists[l];
	// Blocks as offsets in units of 16 bytes
	std::unique_ptr<uint32_t, decltype(&free)> offsets(nullptr, free);
	Block *head;
	bool idle;
	{
		std::lock_guard lock(list.mutex);
		const int passes = list.idle_passes++;
		idle = passes == 1;
		if (list.count < 2 || passes > 1 || (!idle && list.freed < list.count / 16))
			return;
		offsets.reset(static_cast<uint32_t *>(malloc(list.count * sizeof(uint32_t))));
		if (!offsets)
			return;
		head = std::exchange(list.head, nullptr);
		list.count = list.freed = 0;
	}
	uint32_t *const begin = offsets.get(), *end = begin, *kept = begin;
	for (Block *block = head; block; block = block->next)
		*end++ = (uintptr_t(block) - uintptr_t(s_base)) / ALIGNMENT;
	std::sort(begin, end);

	const auto getBlock = [](uint32_t offset) {
		void *p = getAddress(size_t(offset) * ALIGNMENT);
		return static_cast<Block *>(p);
	};
	const auto keep = [&kept](const uint32_t *first, const uint32_t *last) {
		memmove(kept, first, (last - first) * sizeof(uint32_t));
		kept += last - first;
	};
	const uint32_t step = SIZES[l] / ALIGNMENT, slab_step = SLAB_SIZE / ALIGNMENT;
	bool has_free_slab = false;
	for (uint32_t *first = begin, *next; first != end; first = next) {
		const uint32_t slab = *first / slab_step;
		next = std::lower_bound(first, end, (slab + 1) * slab_step);
		if (next - first == slab_step / step && std::exchange(has_free_slab, true)) {
			madvise(getBlock(slab * slab_step), SLAB_SIZE, MADV_DONTNEED);
			std::lock_guard lock(s_slab_mutex);
			s_slab_list[slab] = 0;
			s_spare_slabs[s_spare_count++] = slab;
			continue;
		}
		while (idle && first != next) {
			// Neighbours go on up to the first gap
			uint32_t *gap = std::partition_point(first, next, [=](const uint32_t &offset) {
				return offset - *first == (&offset - first) * step;
			});
			if (!addRun(list, getBlock(*first), gap - first, SIZES[l]))
				keep(first, gap);
			first = gap;
		}
		keep(first, next);
	}
	if (kept == begin)
		return;

	head = nullptr;
	for (uint32_t *offset = kept; offset != begin;) {
		Block *block = getBlock(*--offset);
		block->next = std::exchange(head, block);
	}
	std::lock_guard lock(list.mutex);
	getBlock(kept[-1])->next = std::exchange(list.head, head);
	list.count += kept - begin;
}

void *trimmer(void *)
{
	pthread_setname_np(pthread_self(), "HeapTrim");
	// Created by a thread of Java with a higher priority than the program has
	setpriority(PRIO_PROCESS, 0, 0);
	for (int pass = 1;; ++pass) {
		sleep(2);
		for (int l = 0; l < CLASSES; ++l) {
			if (SIZES[l] >= BIG_SIZE)
				trimBigBlocks(l);
			else if (pass % 3 == 0)
				sortSmallBlocks(l);
		}
	}
}

void returnBlocks(Bin &bin, int l, int count)
{
	Block *first = bin.head, *last = first;
	for (int i = 1; i < count; ++i)
		last = last->next;
	bin.head = last->next;
	bin.count -= count;
	List &list = s_lists[l];
	std::lock_guard lock(list.mutex);
	last->next = std::exchange(list.head, first);
	list.count += count;
	list.freed += count;
	list.idle_passes = 0;
}

void deleteCache(void *p)
{
	ThreadCache *cache = static_cast<ThreadCache *>(p);
	for (int l = 0; l < CLASSES; ++l)
		if (Bin &bin = cache->bins[l]; bin.count)
			returnBlocks(bin, l, bin.count);
	free(cache);
}

inline ThreadCache *getCache()
{
	// The key is 0 until the first cache, which is no key of bionic
	return static_cast<ThreadCache *>(pthread_getspecific(s_key));
}

ThreadCache *createCache()
{
	pthread_once(&s_once, [] {
		pthread_key_create(&s_key, deleteCache);
		pthread_t thread;
		pthread_create(&thread, nullptr, trimmer, nullptr);
	});
	void *p = mallocOrThrow(sizeof(ThreadCache));
	ThreadCache *cache = new (p) ThreadCache(EMPTY_CACHE);
	pthread_setspecific(s_key, cache);
	return cache;
}

__attribute__((noinline)) void *refill(Bin &bin, int l)
{
	List &list = s_lists[l];
	const size_t size = SIZES[l];
	const int wanted = std::max<int>(BATCH_BYTES / size, 1);
	int count = 0;
	Block *head = nullptr, **end = &head;
	{
		std::lock_guard lock(list.mutex);
		for (; count < wanted && list.head; ++count) {
			*end = list.head;
			end = &list.head->next;
			list.head = *end;
			--list.count;
		}
		list.min_count = std::min(list.min_count, list.count);
		list.idle_passes = 0;
		for (; count < wanted && list.clean; ++count) {
			*end = std::exchange(list.clean, cleanNext(list.clean));
			end = &(*end)->next;
		}
		if (count < wanted && list.fresh == list.fresh_end) {
			if (list.runs) {
				void *p = list.runs;
				list.fresh = static_cast<char *>(p);
				list.fresh_end = list.fresh + list.runs->count * size;
				list.runs = static_cast<Run *>(list.runs->next);
			} else {
				// At least 4 blocks
				const int slabs = (size * 4 + SLAB_SIZE - 1) / SLAB_SIZE;
				if (char *p = takeSlabs(l, slabs)) {
					list.fresh = p;
					list.fresh_end = p + slabs * SLAB_SIZE / size * size;
				}
			}
		}
		for (; count < wanted && list.fresh != list.fresh_end; ++count) {
			void *p = std::exchange(list.fresh, list.fresh + size);
			*end = static_cast<Block *>(p);
			end = &(*end)->next;
		}
		*end = nullptr;
	}
	if (!head)
		return mallocOrThrow(size);
	bin.head = head->next;
	bin.count = count - 1;
	head->mark = 0;
	return head;
}

void *allocate(size_t size);

__attribute__((noinline)) void *allocateSlow(size_t size)
{
	if (size > MAX_SIZE)
		return mallocOrThrow(size);
	if (!getCache())
		createCache();
	return allocate(std::max<size_t>(size, 1));
}

// Never inlined, as release(): LTO would copy them into every new and delete
__attribute__((noinline)) void *allocate(size_t size)
{
	ThreadCache *cache = getCache();
	if (__builtin_expect(!cache || size - 1 >= MAX_SIZE, 0))
		return allocateSlow(size);
	const int l = getClass(size);
	Bin &bin = cache->bins[l];
	Block *block = bin.head;
	if (__builtin_expect(!block, 0))
		return refill(bin, l);
	bin.head = block->next;
	--bin.count;
	block->mark = 0;
	return block;
}

__attribute__((noinline)) void release(void *p) noexcept
{
	const int l = s_slab_list[getSlab(p)] - 1;
	if (l < 0) { // of malloc or null
		free(p);
		return;
	}
	Block *block = static_cast<Block *>(p);
	if (uintptr_t(p) % ALIGNMENT)
		fail("delete of a wrong address");
	if (block->mark == getMark(p))
		fail("double delete");
	ThreadCache *cache = getCache();
	if (__builtin_expect(!cache, 0))
		cache = createCache();
	Bin &bin = cache->bins[l];
	block->next = bin.head;
	block->mark = getMark(p);
	bin.head = block;
	if (++bin.count > bin.max_count)
		returnBlocks(bin, l, (bin.count + 1) / 2);
}

} // namespace

void *operator new(size_t size) { return allocate(size); }
void *operator new[](size_t size) { return allocate(size); }

void operator delete(void *p) noexcept { release(p); }
void operator delete[](void *p) noexcept { release(p); }
void operator delete(void *p, size_t) noexcept { release(p); }
void operator delete[](void *p, size_t) noexcept { release(p); }
