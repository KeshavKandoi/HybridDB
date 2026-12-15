/*-------------------------------------------------------------------------
 *
 * lsm_memtable.c
 *    Bounded skip list for LSM storage records.
 *
 * IDENTIFICATION
 *    src/backend/access/lsm/lsm_memtable.c
 *
 *-------------------------------------------------------------------------
 */
#include "postgres.h"

#include "access/lsm_memtable.h"
#include "common/pg_prng.h"

/* Promotion probability is 1/4. */
#define LSM_MEMTABLE_MAX_LEVEL 16

struct LsmMemTable
{
	Size		capacity;
	Size		used;
	pg_prng_state random;
	uint32		head[LSM_MEMTABLE_MAX_LEVEL];
	uint32		tail[LSM_MEMTABLE_MAX_LEVEL];
	int			height;
	bool		frozen;
};

struct LsmMemTableEntry
{
	uint64		key;
	uint32		length;
	int			height;
	uint32		next[FLEXIBLE_ARRAY_MEMBER];
};

static inline Size
lsm_entry_data_offset(int height)
{
	return MAXALIGN(offsetof(LsmMemTableEntry, next) +
					height * sizeof(uint32));
}

static inline const LsmMemTableEntry *
lsm_memtable_entry(const LsmMemTable *table, uint32 offset)
{
	return offset == 0 ? NULL :
		(const LsmMemTableEntry *) ((const char *) table + offset);
}

/*
 * Find the first key at or above the target.  When inserting, record the
 * predecessor's offset at each level.  Offset zero denotes the head.
 */
static const LsmMemTableEntry *
lsm_memtable_search(const LsmMemTable *table, uint64 key, uint32 *previous)
{
	const LsmMemTableEntry *entry = NULL;
	uint32		offset = 0;

	for (int level = table->height - 1; level >= 0; level--)
	{
		uint32		next = entry ? entry->next[level] : table->head[level];

		while (next != 0)
		{
			const LsmMemTableEntry *candidate = lsm_memtable_entry(table, next);

			if (candidate->key >= key)
				break;
			entry = candidate;
			offset = next;
			next = entry->next[level];
		}
		if (previous)
			previous[level] = offset;
	}

	return lsm_memtable_entry(table, entry ? entry->next[0] : table->head[0]);
}

LsmMemTable *
LsmMemTableInit(void *arena, Size capacity, uint64 seed)
{
	LsmMemTable *table = arena;
	Size		header_size = MAXALIGN(sizeof(LsmMemTable));

	if (capacity < header_size || capacity > PG_UINT32_MAX)
		return NULL;

	Assert(arena != NULL && (uintptr_t) arena == MAXALIGN((uintptr_t) arena));
	memset(table, 0, header_size);
	table->capacity = capacity;
	table->used = header_size;
	table->height = 1;
	pg_prng_seed(&table->random, seed);

	return table;
}

void
LsmMemTableFreeze(LsmMemTable *table)
{
	table->frozen = true;
}

LsmMemTableInsertResult
LsmMemTableInsert(LsmMemTable *table, uint64 key, const void *data, uint32 length)
{
	uint32		previous[LSM_MEMTABLE_MAX_LEVEL] = {0};
	const uint32 *predecessors = table->tail;
	const LsmMemTableEntry *last;
	LsmMemTableEntry *entry;
	pg_prng_state random;
	uint32		bits;
	uint32		offset;
	int			height = 1;
	Size		data_offset;
	Size		available;

	if (table->frozen)
		return LSM_MEMTABLE_FROZEN;

	last = lsm_memtable_entry(table, table->tail[0]);
	if (last && key <= last->key)
	{
		const LsmMemTableEntry *found;

		found = lsm_memtable_search(table, key, previous);
		if (found && found->key == key)
			return LSM_MEMTABLE_DUPLICATE_KEY;
		predecessors = previous;
	}

	random = table->random;
	bits = pg_prng_uint32(&random);
	while (height < LSM_MEMTABLE_MAX_LEVEL && (bits & 3) == 0)
	{
		++height;
		bits >>= 2;
	}

	data_offset = lsm_entry_data_offset(height);
	/* Round the remaining space down before checking the allocation size. */
	available = MAXALIGN_DOWN(table->capacity - table->used);
	if (available < data_offset || length > available - data_offset)
		return LSM_MEMTABLE_FULL;

	offset = table->used;
	entry = (LsmMemTableEntry *) ((char *) table + offset);
	entry->key = key;
	entry->length = length;
	entry->height = height;
	if (length != 0)
		memcpy((char *) entry + data_offset, data, length);

	for (int level = 0; level < height; level++)
	{
		uint32	   *link = &table->head[level];

		if (predecessors[level] != 0)
		{
			LsmMemTableEntry *predecessor;

			predecessor = (LsmMemTableEntry *) ((char *) table + predecessors[level]);
			link = &predecessor->next[level];
		}

		entry->next[level] = *link;
		*link = offset;
		if (entry->next[level] == 0)
			table->tail[level] = offset;
	}

	table->used += MAXALIGN(data_offset + length);
	table->height = Max(table->height, height);
	table->random = random;
	return LSM_MEMTABLE_INSERTED;
}

const LsmMemTableEntry *
LsmMemTableLookup(const LsmMemTable *table, uint64 key)
{
	const LsmMemTableEntry *entry = lsm_memtable_search(table, key, NULL);

	return entry && entry->key == key ? entry : NULL;
}

const LsmMemTableEntry *
LsmMemTableLowerBound(const LsmMemTable *table, uint64 key)
{
	return lsm_memtable_search(table, key, NULL);
}

const LsmMemTableEntry *
LsmMemTableNext(const LsmMemTable *table, const LsmMemTableEntry *entry)
{
	return lsm_memtable_entry(table, entry->next[0]);
}

const void *
LsmMemTableEntryData(const LsmMemTableEntry *entry, uint64 *key, uint32 *length)
{
	*key = entry->key;
	*length = entry->length;
	return (const char *) entry + lsm_entry_data_offset(entry->height);
}
