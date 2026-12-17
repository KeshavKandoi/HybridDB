/*-------------------------------------------------------------------------
 *
 * lsm_directory.c
 *    WAL-managed directory for a transactionally replaced LSM relation.
 *
 * A compacted main fork starts with a directory root, then sorted runs,
 * then directory pages. Ordinary writes append runs after that prefix.
 * The root and its directory never change in the published file.
 *
 *-------------------------------------------------------------------------
 */
#include "postgres.h"

#include "access/generic_xlog.h"
#include "access/lsm_directory.h"
#include "miscadmin.h"
#include "port/pg_crc32c.h"
#include "storage/bufmgr.h"
#include "utils/injection_point.h"
#include "utils/memutils.h"

#define LSM_DIRECTORY_MAGIC 0x4C534D44U
#define LSM_DIRECTORY_VERSION 1

typedef struct LsmDirectoryPage
{
	uint32		magic;
	uint32		version;
	Oid			relid;
	RelFileNumber filenumber;
	uint64		generation;
	BlockNumber block;
	pg_crc32c	crc;
} LsmDirectoryPage;

#define DIRECTORY_PAYLOAD (BLCKSZ - MAXALIGN(SizeOfPageHeaderData) - sizeof(LsmDirectoryPage))
#define DIRECTORY_RUNS_PER_PAGE (DIRECTORY_PAYLOAD / sizeof(LsmRun))
#define DIRECTORY_APPEND_RUNS 128

typedef struct LsmDirectoryCache
{
	RelFileLocator locator;
	LsmDirectory directory;
	uint32		append_count;
	LsmRun		append[FLEXIBLE_ARRAY_MEMBER];
} LsmDirectoryCache;

static void
directory_corrupt(Relation rel, BlockNumber block)
{
	ereport(ERROR,
			(errcode(ERRCODE_DATA_CORRUPTED),
			 errmsg("invalid LSM directory page %u in relation \"%s\"",
					block, RelationGetRelationName(rel))));
}

static pg_crc32c
directory_crc(const LsmDirectoryPage *header)
{
	pg_crc32c	crc;

	INIT_CRC32C(crc);
	COMP_CRC32C(crc, header, offsetof(LsmDirectoryPage, crc));
	COMP_CRC32C(crc, header + 1, DIRECTORY_PAYLOAD);
	FIN_CRC32C(crc);
	return crc;
}

static const LsmDirectoryPage *
directory_check(Relation rel, Buffer buffer)
{
	Page		page = BufferGetPage(buffer);
	const LsmDirectoryPage *header = (const LsmDirectoryPage *) PageGetContents(page);

	if (((PageHeader) page)->pd_lower != BLCKSZ ||
		((PageHeader) page)->pd_upper != BLCKSZ ||
		((PageHeader) page)->pd_special != BLCKSZ ||
		header->magic != LSM_DIRECTORY_MAGIC ||
		header->version != LSM_DIRECTORY_VERSION ||
		header->relid != RelationGetRelid(rel) ||
		header->filenumber != rel->rd_locator.relNumber ||
		header->generation == 0 ||
		header->block != BufferGetBlockNumber(buffer) ||
		!EQ_CRC32C(header->crc, directory_crc(header)))
		directory_corrupt(rel, BufferGetBlockNumber(buffer));
	return header;
}

static void
directory_write(Relation rel, Buffer buffer, uint64 generation,
				const void *data, Size length)
{
	GenericXLogState *state = GenericXLogStart(rel);
	Page		page = GenericXLogRegisterBuffer(state, buffer, GENERIC_XLOG_FULL_IMAGE);
	LsmDirectoryPage *header;

	Assert(length <= DIRECTORY_PAYLOAD);
	PageInit(page, BLCKSZ, 0);
	((PageHeader) page)->pd_lower = BLCKSZ;
	header = (LsmDirectoryPage *) PageGetContents(page);
	header->magic = LSM_DIRECTORY_MAGIC;
	header->version = LSM_DIRECTORY_VERSION;
	header->relid = RelationGetRelid(rel);
	header->filenumber = rel->rd_locator.relNumber;
	header->generation = generation;
	header->block = BufferGetBlockNumber(buffer);
	memcpy(header + 1, data, length);
	header->crc = directory_crc(header);
	GenericXLogFinish(state);
}

void
LsmDirectoryForget(Relation rel)
{
	if (rel->rd_amcache)
		pfree(rel->rd_amcache);
	rel->rd_amcache = NULL;
}

const LsmDirectory *
LsmDirectoryGet(Relation rel)
{
	LsmDirectoryCache *cache = rel->rd_amcache;
	LsmDirectory directory = {0};
	BlockNumber limit;

	if (cache && RelFileLocatorEquals(cache->locator, rel->rd_locator))
		return cache->directory.generation ? &cache->directory : NULL;

	limit = smgrnblocks(RelationGetSmgr(rel), MAIN_FORKNUM);
	if (limit != 0)
	{
		Buffer		buffer = ReadBuffer(rel, 0);
		const LsmDirectoryPage *header;

		LockBuffer(buffer, BUFFER_LOCK_SHARE);
		header = (const LsmDirectoryPage *) PageGetContents(BufferGetPage(buffer));
		if (header->magic == LSM_DIRECTORY_MAGIC)
		{
			uint64		pages;

			header = directory_check(rel, buffer);
			memcpy(&directory, header + 1, sizeof(directory));
			pages = ((uint64) directory.runs + DIRECTORY_RUNS_PER_PAGE - 1)
				/ DIRECTORY_RUNS_PER_PAGE;
			if (directory.generation != header->generation ||
				directory.retired_generation != directory.generation - 1 ||
				directory.data_end < 1 ||
				directory.suffix_start != (uint64) directory.data_end + pages ||
				directory.suffix_start > limit)
				directory_corrupt(rel, 0);
		}
		else if (!PageIsNew(BufferGetPage(buffer)) && header->magic != LSM_RUN_MAGIC)
			directory_corrupt(rel, 0);
		UnlockReleaseBuffer(buffer);
	}

	LsmDirectoryForget(rel);
	cache = MemoryContextAlloc(CacheMemoryContext, sizeof(*cache));
	cache->locator = rel->rd_locator;
	cache->directory = directory;
	cache->append_count = 0;
	rel->rd_amcache = cache;
	return directory.generation ? &cache->directory : NULL;
}

static uint32
directory_append_position(const LsmDirectoryCache *cache, uint64 key)
{
	uint32		lo = 0;
	uint32		hi = cache->append_count;

	while (lo < hi)
	{
		uint32		mid = lo + (hi - lo) / 2;

		if (cache->append[mid].fences[0].first <= key)
			lo = mid + 1;
		else
			hi = mid;
	}
	return lo;
}

bool
LsmDirectoryFindAppend(Relation rel, uint64 key, LsmRun *run,
					   BlockNumber *lo, BlockNumber *hi, uint32 *position,
					   LsmRunLookupStats *stats)
{
	const LsmDirectoryCache *cache = rel->rd_amcache;
	uint32		pos;

	if (!cache || !RelFileLocatorEquals(cache->locator, rel->rd_locator) ||
		cache->append_count == 0)
		return false;

	pos = directory_append_position(cache, key);
	*position = pos;
	if (pos > 0)
	{
		const LsmRun *previous = &cache->append[pos - 1];

		if (key <= previous->fences[previous->nblocks - 1].last)
		{
			*run = *previous;
			stats->append_hits++;
			return true;
		}
		*lo = Max(*lo, previous->manifest);
	}
	if (pos < cache->append_count)
		*hi = Min(*hi, cache->append[pos].manifest);
	return false;
}

void
LsmDirectoryRecordAppend(Relation rel, const LsmRun *run, uint32 pos)
{
	LsmDirectoryCache *cache = rel->rd_amcache;

	if (!cache || !RelFileLocatorEquals(cache->locator, rel->rd_locator))
		return;

	if (cache->append_count == 0)
	{
		cache = repalloc(cache, sizeof(*cache) + DIRECTORY_APPEND_RUNS * sizeof(LsmRun));
		rel->rd_amcache = cache;
	}
	Assert(pos <= cache->append_count);
	if (pos > 0 && cache->append[pos - 1].manifest == run->manifest)
	{
		cache->append[pos - 1] = *run;
		return;
	}
	if (cache->append_count == DIRECTORY_APPEND_RUNS)
	{
		cache->append[pos == 0 ? 0 : pos - 1] = *run;
		return;
	}
	if (pos < cache->append_count)
		memmove(&cache->append[pos + 1], &cache->append[pos],
				(cache->append_count - pos) * sizeof(*run));
	cache->append[pos] = *run;
	cache->append_count++;
}

/* Only the unpublished replacement file can reserve block zero. */
void
LsmDirectoryReserve(Relation rel)
{
	Buffer		buffer;

	if (RelationGetNumberOfBlocks(rel) != 0)
		elog(ERROR, "LSM directory needs a fresh relation file");

	buffer = ExtendBufferedRel(BMR_REL(rel), MAIN_FORKNUM, NULL, 0);
	Assert(BufferGetBlockNumber(buffer) == 0);
	ReleaseBuffer(buffer);
	INJECTION_POINT("lsm-generation-after-reserve");
}

void
LsmDirectoryPublish(Relation rel, uint64 previous, uint64 highwater)
{
	LsmDirectory directory = {0};
	LsmRun		runs[DIRECTORY_RUNS_PER_PAGE];
	LsmRun		run;
	uint32		count = 0;
	BlockNumber next = 1;
	uint64		last = 0;
	Buffer		root;

	if (previous == PG_UINT64_MAX)
		elog(ERROR, "LSM generation identifier exhausted");
	directory.generation = previous + 1;
	directory.retired_generation = previous;
	directory.highwater = highwater;
	directory.data_end = RelationGetNumberOfBlocks(rel);

	while (LsmRunNext(rel, directory.data_end, &next, &run))
	{
		CHECK_FOR_INTERRUPTS();
		if (run.fences[0].first <= last)
			directory_corrupt(rel, run.manifest);
		last = run.fences[run.nblocks - 1].last;
		runs[count++] = run;
		directory.runs++;
		if (count == DIRECTORY_RUNS_PER_PAGE)
		{
			Buffer		buffer = ExtendBufferedRel(BMR_REL(rel), MAIN_FORKNUM, NULL,
												   EB_LOCK_FIRST);

			directory_write(rel, buffer, directory.generation, runs,
							count * sizeof(LsmRun));
			UnlockReleaseBuffer(buffer);
			count = 0;
		}
	}
	if (last > highwater)
		elog(ERROR, "LSM directory exceeded its allocation high-water mark");
	if (count)
	{
		Buffer		buffer = ExtendBufferedRel(BMR_REL(rel), MAIN_FORKNUM, NULL,
											   EB_LOCK_FIRST);

		directory_write(rel, buffer, directory.generation, runs,
						count * sizeof(LsmRun));
		UnlockReleaseBuffer(buffer);
	}

	directory.suffix_start = RelationGetNumberOfBlocks(rel);
	INJECTION_POINT("lsm-generation-before-root");
	root = ReadBuffer(rel, 0);
	LockBuffer(root, BUFFER_LOCK_EXCLUSIVE);
	if (!PageIsNew(BufferGetPage(root)))
		elog(ERROR, "LSM directory root was already published");
	directory_write(rel, root, directory.generation, &directory, sizeof(directory));
	UnlockReleaseBuffer(root);
	LsmDirectoryForget(rel);
	INJECTION_POINT("lsm-generation-after-root");
}

struct LsmDirectoryLookup
{
	RelFileLocator locator;
	uint64		generation;
	uint64		first;
	uint64		last;
	BlockNumber block;
	uint32		count;
	LsmRun		runs[DIRECTORY_RUNS_PER_PAGE];
};

LsmDirectoryLookup *
LsmDirectoryCreateLookup(void)
{
	return palloc0(sizeof(LsmDirectoryLookup));
}

void
LsmDirectoryResetLookup(LsmDirectoryLookup *cache)
{
	cache->count = 0;
}

static bool
directory_find_run(Relation rel, const LsmDirectory *directory,
				   BlockNumber block, const LsmRun *runs, uint32 count,
				   uint64 key, LsmRun *run)
{
	uint32		left = 0;
	uint32		right = count;

	while (left < right)
	{
		uint32		pos = left + (right - left) / 2;

		if (runs[pos].fences[0].first <= key)
			left = pos + 1;
		else
			right = pos;
	}
	Assert(left > 0);
	*run = runs[left - 1];
	if (run->nblocks == 0 || run->nblocks > LSM_RUN_MAX_BLOCKS ||
		run->manifest == 0 || run->manifest >= directory->data_end ||
		run->nblocks >= directory->data_end - run->manifest)
		directory_corrupt(rel, block);
	return key <= run->fences[run->nblocks - 1].last;
}

bool
LsmDirectoryFind(Relation rel, const LsmDirectory *directory, uint64 key,
				 LsmRun *run, LsmRunLookupStats *stats, LsmDirectoryLookup *cache)
{
	BlockNumber lo = directory->data_end;
	BlockNumber hi = directory->suffix_start;

	/* The scan holds a relation lock that excludes file replacement. */
	if (cache && cache->count && cache->generation == directory->generation &&
		RelFileLocatorEquals(cache->locator, rel->rd_locator))
	{
		if (key < cache->first)
			hi = cache->block;
		else if (key > cache->last)
			lo = cache->block + 1;
		else
			return directory_find_run(rel, directory, cache->block,
									  cache->runs, cache->count, key, run);
	}

	while (lo < hi)
	{
		BlockNumber mid = lo + (hi - lo) / 2;
		uint32		start = (mid - directory->data_end) * DIRECTORY_RUNS_PER_PAGE;
		uint32		count = Min(DIRECTORY_RUNS_PER_PAGE, directory->runs - start);
		Buffer		buffer = ReadBuffer(rel, mid);
		const LsmDirectoryPage *header;
		const LsmRun *runs;
		uint64		first;
		uint64		last;

		stats->probe_pages++;
		LockBuffer(buffer, BUFFER_LOCK_SHARE);
		header = directory_check(rel, buffer);
		if (header->generation != directory->generation)
			directory_corrupt(rel, mid);
		runs = (const LsmRun *) (header + 1);
		if (runs[count - 1].nblocks == 0 || runs[count - 1].nblocks > LSM_RUN_MAX_BLOCKS)
			directory_corrupt(rel, mid);
		first = runs[0].fences[0].first;
		last = runs[count - 1].fences[runs[count - 1].nblocks - 1].last;
		if (key < first)
			hi = mid;
		else if (key > last)
			lo = mid + 1;
		else
		{
			bool found = directory_find_run(rel, directory, mid, runs,
											count, key, run);

			if (cache)
			{
				cache->locator = rel->rd_locator;
				cache->generation = directory->generation;
				cache->first = first;
				cache->last = last;
				cache->block = mid;
				cache->count = count;
				memcpy(cache->runs, runs, count * sizeof(LsmRun));
			}
			UnlockReleaseBuffer(buffer);
			return found;
		}
		UnlockReleaseBuffer(buffer);
	}
	return false;
}
