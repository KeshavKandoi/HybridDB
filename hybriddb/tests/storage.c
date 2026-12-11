/*
 * Exercise lookup, lower bounds, byte preservation, ordering, relocation,
 * capacity enforcement, duplicate keys and freeze on the kernel MemTable.
 */
#include "postgres.h"

#include <assert.h>

#include "access/lsm_block.h"
#include "access/lsm_bloom.h"
#include "access/lsm_memtable.h"

#define ARENA_BYTES (128 * 1024)
#define KEY_COUNT 1009

static union
{
	uint64		align;
	char		bytes[ARENA_BYTES];
} arena, relocated;

static void
test_memtable(void)
{
	LsmMemTable *table;
	const LsmMemTableEntry *entry;
	uint64		key;
	uint32		length;
	const void *data;
	uint64		next_key = 0;

	assert(LsmMemTableInit(arena.bytes, 1, 1729) == NULL);
	table = LsmMemTableInit(arena.bytes, sizeof(arena.bytes), 1729);
	assert(table != NULL);
	assert(LsmMemTableLookup(table, 0) == NULL);
	assert(LsmMemTableLowerBound(table, 0) == NULL);

	/* A permutation of the even keys, with a hole between each pair. */
	for (int i = 0; i < KEY_COUNT; i++)
	{
		uint64		value = (i * 317 % KEY_COUNT) * 2;

		assert(LsmMemTableInsert(table, value, &value, sizeof(value)) ==
			   LSM_MEMTABLE_INSERTED);
	}
	assert(LsmMemTableInsert(table, 0, NULL, 0) == LSM_MEMTABLE_DUPLICATE_KEY);
	assert(LsmMemTableLookup(table, 1) == NULL);
	entry = LsmMemTableLowerBound(table, 1);
	assert(entry == LsmMemTableLookup(table, 2));
	assert(LsmMemTableLowerBound(table, PG_UINT64_MAX) == NULL);
	assert(LsmMemTableInsert(table, PG_UINT64_MAX, NULL, 0) == LSM_MEMTABLE_INSERTED);
	assert(LsmMemTableInsert(table, 1, arena.bytes, PG_UINT32_MAX) ==
		   LSM_MEMTABLE_FULL);

	LsmMemTableFreeze(table);
	assert(LsmMemTableInsert(table, 1, NULL, 0) == LSM_MEMTABLE_FROZEN);
	memcpy(relocated.bytes, arena.bytes, sizeof(arena.bytes));
	memset(arena.bytes, 0, sizeof(arena.bytes));
	table = (LsmMemTable *) relocated.bytes;

	for (entry = LsmMemTableLowerBound(table, 0);
		 entry != NULL; entry = LsmMemTableNext(table, entry))
	{
		data = LsmMemTableEntryData(entry, &key, &length);
		if (key == PG_UINT64_MAX)
		{
			assert(length == 0 && next_key == 2 * KEY_COUNT);
			assert(LsmMemTableNext(table, entry) == NULL);
			break;
		}
		assert(key == next_key);
		assert(length == sizeof(key));
		assert(memcmp(data, &key, length) == 0);
		assert(LsmMemTableLookup(table, key) == entry);
		next_key += 2;
	}
	assert(entry != NULL);
}

static void
test_block(void)
{
	LsmBlockBuilder builder;
	LsmBlockView view;
	char		storage[BLCKSZ + 1];
	char	   *bytes = storage + 1;	/* exercise unaligned blocks */
	const char *data;
	uint64		key;
	uint32		length;
	const char	payload[] = "two\0binary";

	assert(!LsmBlockBegin(&builder, bytes, 19));
	assert(LsmBlockBegin(&builder, bytes, BLCKSZ));
	assert(LsmBlockAppend(&builder, 2, payload, sizeof(payload)) == LSM_BLOCK_APPENDED);
	assert(LsmBlockAppend(&builder, 1, NULL, 0) == LSM_BLOCK_OUT_OF_ORDER);
	assert(LsmBlockAppend(&builder, 2, NULL, 0) == LSM_BLOCK_OUT_OF_ORDER);
	assert(LsmBlockAppend(&builder, 4, NULL, PG_UINT32_MAX) == LSM_BLOCK_FULL);
	assert(LsmBlockAppend(&builder, 4, NULL, 0) == LSM_BLOCK_APPENDED);
	assert(LsmBlockAppend(&builder, 8, "eight", 5) == LSM_BLOCK_APPENDED);
	LsmBlockSeal(&builder);
	LsmBlockSeal(&builder);
	assert(LsmBlockAppend(&builder, 16, NULL, 0) == LSM_BLOCK_SEALED);
	assert(LsmBlockOpen(&view, bytes, BLCKSZ));
	assert(view.count == 3);
	assert(LsmBlockLowerBound(&view, 0) == 0);
	assert(LsmBlockLowerBound(&view, 2) == 0);
	assert(LsmBlockLowerBound(&view, 3) == 1);
	assert(LsmBlockLowerBound(&view, 8) == 2);
	assert(LsmBlockLowerBound(&view, PG_UINT64_MAX) == 3);
	data = LsmBlockRecord(&view, 0, &key, &length);
	assert(key == 2 && length == sizeof(payload));
	assert(memcmp(data, payload, length) == 0);
	assert(LsmBlockRecord(&view, 1, &key, &length) != NULL);
	assert(key == 4 && length == 0);
	data = LsmBlockRecord(&view, 2, &key, &length);
	assert(key == 8 && length == 5 && memcmp(data, "eight", length) == 0);
	assert(LsmBlockRecord(&view, 3, &key, &length) == NULL);

	assert(!LsmBlockOpen(&view, bytes, BLCKSZ - 1));
	for (uint32 i = 0; i < BLCKSZ; i++)
	{
		bytes[i] ^= 1;
		assert(!LsmBlockOpen(&view, bytes, BLCKSZ));
		bytes[i] ^= 1;
	}

	assert(LsmBlockBegin(&builder, bytes, 32));
	assert(LsmBlockAppend(&builder, 0, NULL, 0) == LSM_BLOCK_APPENDED);
	assert(LsmBlockAppend(&builder, 1, NULL, 0) == LSM_BLOCK_FULL);
	LsmBlockSeal(&builder);
	assert(LsmBlockOpen(&view, bytes, 32));
	assert(LsmBlockRecord(&view, 0, &key, &length) != NULL);
	assert(key == 0 && length == 0);
}

static void
test_block_resume(void)
{
	LsmBlockBuilder builder;
	LsmBlockView view;
	char		bytes[128];
	const void *first;
	uint64		key;
	uint32		length;

	assert(LsmBlockBegin(&builder, bytes, sizeof(bytes)));
	assert(LsmBlockAppend(&builder, 42, "old", 3) == LSM_BLOCK_APPENDED);
	LsmBlockSeal(&builder);
	assert(LsmBlockOpen(&view, bytes, sizeof(bytes)));
	first = LsmBlockRecord(&view, 0, &key, &length);
	assert(first != NULL);

	assert(LsmBlockResume(&builder, bytes, sizeof(bytes)));
	assert(LsmBlockAppend(&builder, 41, NULL, 0) == LSM_BLOCK_OUT_OF_ORDER);
	assert(LsmBlockAppend(&builder, 43, "new", 3) == LSM_BLOCK_APPENDED);
	LsmBlockSeal(&builder);
	assert(LsmBlockOpen(&view, bytes, sizeof(bytes)));
	assert(view.count == 2);
	assert(LsmBlockRecord(&view, 0, &key, &length) == first);
	assert(key == 42 && length == 3 && memcmp(first, "old", length) == 0);
	assert(memcmp(LsmBlockRecord(&view, 1, &key, &length), "new", 3) == 0);
	assert(key == 43 && length == 3);
	bytes[sizeof(bytes) - 1] ^= 1;
	assert(!LsmBlockResume(&builder, bytes, sizeof(bytes)));
}

/*
 * Pack one frozen table into several blocks and read it back in key order.
 * The first unconsumed entry is retried in the next block when space runs
 * out.  Verify that both arena and block limits preserve existing records.
 */
static void
test_flush(void)
{
	LsmMemTable *table = LsmMemTableInit(arena.bytes, sizeof(arena.bytes), 32);
	const LsmMemTableEntry *entry;
	char		record[73];
	uint64		inserted = 0;
	uint64		verified = 0;
	uint32		blocks = 0;

	for (;;)
	{
		LsmMemTableInsertResult result;

		memset(record, inserted % 251, sizeof(record));
		result = LsmMemTableInsert(table, inserted, record, sizeof(record));
		if (result == LSM_MEMTABLE_FULL)
			break;
		assert(result == LSM_MEMTABLE_INSERTED);
		inserted++;
	}
	assert(inserted > 100);

	LsmMemTableFreeze(table);
	entry = LsmMemTableLowerBound(table, 0);
	while (entry != NULL)
	{
		LsmBlockBuilder builder;
		LsmBlockView view;
		char		bytes[256];

		assert(LsmBlockBegin(&builder, bytes, sizeof(bytes)));
		while (entry != NULL)
		{
			uint64		key;
			uint32		length;
			const void *data = LsmMemTableEntryData(entry, &key, &length);
			LsmBlockAppendResult result = LsmBlockAppend(&builder, key, data, length);

			if (result == LSM_BLOCK_FULL)
				break;
			assert(result == LSM_BLOCK_APPENDED);
			entry = LsmMemTableNext(table, entry);
		}

		LsmBlockSeal(&builder);
		assert(LsmBlockOpen(&view, bytes, sizeof(bytes)));
		assert(view.count > 0);
		for (uint32 i = 0; i < view.count; i++)
		{
			uint64		key;
			uint32		length;
			const void *data = LsmBlockRecord(&view, i, &key, &length);

			assert(key == verified && length == sizeof(record));
			memset(record, verified % 251, sizeof(record));
			assert(memcmp(record, data, length) == 0);
			verified++;
		}
		blocks++;
	}
	assert(blocks > 1 && verified == inserted);
}

static void
test_bloom(void)
{
	const double targets[] = {0.1, 0.01, 0.001};
	const uint32 inserted = 10000;
	const uint32 misses = 100000;
	uint32		bytes;
	uint32		hashes;

	assert(!LsmBloomSize(0, 0.01, ARENA_BYTES, &bytes, &hashes));
	assert(!LsmBloomSize(inserted, 1.0, ARENA_BYTES, &bytes, &hashes));
	assert(!LsmBloomSize(inserted, 0.01, 1, &bytes, &hashes));

	for (size_t i = 0; i < lengthof(targets); i++)
	{
		LsmBloom first;
		LsmBloom second;
		uint32		passed_first = 0;
		uint32		passed_both = 0;

		assert(LsmBloomSize(inserted, targets[i], ARENA_BYTES, &bytes, &hashes));
		assert(LsmBloomInit(&first, arena.bytes, bytes, hashes, 42));
		assert(LsmBloomInit(&second, relocated.bytes, bytes, hashes, 1729));
		for (uint32 key = 0; key < inserted; key++)
		{
			LsmBloomAdd(&first, &key, sizeof(key));
			LsmBloomAdd(&second, &key, sizeof(key));
		}
		for (uint32 key = 0; key < inserted; key++)
		{
			assert(LsmBloomMayContain(&first, &key, sizeof(key)));
			assert(LsmBloomMayContain(&second, &key, sizeof(key)));
		}
		for (uint32 key = inserted; key < inserted + misses; key++)
		{
			if (!LsmBloomMayContain(&first, &key, sizeof(key)))
				continue;
			passed_first++;
			if (LsmBloomMayContain(&second, &key, sizeof(key)))
				passed_both++;
		}
		assert(passed_first > 0 && passed_first < 2 * targets[i] * misses);
		assert(passed_both < passed_first);
		printf("Bloom target %.3f: first %u/%u, both %u/%u\n",
			   targets[i], passed_first, misses, passed_both, misses);
	}
}

static void
test_bloom_costs(void)
{
	LsmBloomCosts sample = {
		.hit_rate = 0.5,
		.first_false_positive = 0.5,
		.both_false_positive = 0.125,
		.exact_cost = 64,
		.first_cost = 1,
		.second_cost = 4,
	};
	double		costs[3];

	assert(LsmBloomEstimateCosts(&sample, costs));
	assert(costs[LSM_BLOOM_OFF] == 64);
	assert(costs[LSM_BLOOM_SINGLE] == 49);
	assert(costs[LSM_BLOOM_DUAL] == 40);
	sample.hit_rate = 1;
	assert(LsmBloomEstimateCosts(&sample, costs));
	assert(costs[LSM_BLOOM_OFF] < costs[LSM_BLOOM_SINGLE]);
	assert(costs[LSM_BLOOM_SINGLE] < costs[LSM_BLOOM_DUAL]);
	sample.both_false_positive = 0.75;
	assert(!LsmBloomEstimateCosts(&sample, costs));
}

int
main(void)
{
	test_memtable();
	test_block();
	test_block_resume();
	test_flush();
	test_bloom();
	test_bloom_costs();
	return 0;
}
