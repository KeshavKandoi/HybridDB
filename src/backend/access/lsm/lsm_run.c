/*-------------------------------------------------------------------------
 *
 * lsm_run.c
 *    Publish immutable sorted runs in PostgreSQL relation storage.
 *
 * A run starts with its own manifest, followed by one or more data pages.
 * One Generic WAL record publishes the entire run. A failed extension can
 * leave zero pages, which have no manifest and contain no visible data.
 *
 *-------------------------------------------------------------------------
 */
#include "postgres.h"

#include "access/generic_xlog.h"
#include "access/lsm_block.h"
#include "access/lsm_directory.h"
#include "access/lsm_run.h"
#include "access/xact.h"
#include "miscadmin.h"
#include "port/pg_crc32c.h"
#include "storage/bufmgr.h"
#include "storage/lmgr.h"
#include "utils/injection_point.h"

#define LSM_RUN_VERSION 1
#define LSM_RUN_PENDING 1
#define LSM_RUN_SEALED 2

typedef struct LsmRunPageHeader
{
	uint32		magic;
	uint32		version;
	Oid			relid;
	BlockNumber manifest;
	uint32		ordinal;		/* zero for the manifest */
	pg_crc32c	crc;
} LsmRunPageHeader;

typedef struct LsmRunManifest
{
	uint32		nblocks;
	uint32		state;
	LsmRunFence fences[LSM_RUN_MAX_BLOCKS];
} LsmRunManifest;

StaticAssertDecl(sizeof(LsmRunPageHeader) == 24, "unexpected run header size");
StaticAssertDecl(LSM_RUN_MAX_BLOCKS + 1 <= MAX_GENERIC_XLOG_PAGES,
				 "an LSM run must fit in a single WAL record");

static inline LsmRunPageHeader *
lsm_run_header(Page page)
{
	return (LsmRunPageHeader *) PageGetContents(page);
}

static pg_crc32c
lsm_run_crc(const LsmRunPageHeader *header)
{
	pg_crc32c	crc;

	INIT_CRC32C(crc);
	COMP_CRC32C(crc, header, offsetof(LsmRunPageHeader, crc));
	COMP_CRC32C(crc, header + 1, LSM_RUN_BLOCK_BYTES);
	FIN_CRC32C(crc);
	return crc;
}

static void
lsm_run_corrupt(Relation rel, BlockNumber block)
{
	ereport(ERROR,
			(errcode(ERRCODE_DATA_CORRUPTED),
			 errmsg("invalid LSM run page %u in relation \"%s\"",
					block, RelationGetRelationName(rel))));
}

static void
lsm_run_write_page(Page page, Oid relid, BlockNumber manifest, uint32 ordinal,
				   const void *data, Size len)
{
	LsmRunPageHeader *header;

	PageInit(page, BLCKSZ, 0);
	/*
	 * This is a packed page without a PostgreSQL line pointer array.
	 * Keep the entire payload outside the Generic WAL page hole.
	 */
	((PageHeader) page)->pd_lower = BLCKSZ;
	header = lsm_run_header(page);
	header->magic = LSM_RUN_MAGIC;
	header->version = LSM_RUN_VERSION;
	header->relid = relid;
	header->manifest = manifest;
	header->ordinal = ordinal;
	memcpy(header + 1, data, len);
	header->crc = lsm_run_crc(header);
}

static const LsmRunPageHeader *
lsm_run_check_page(Relation rel, Buffer buffer, BlockNumber manifest,
				   uint32 ordinal)
{
	Page		page = BufferGetPage(buffer);
	const LsmRunPageHeader *header = lsm_run_header(page);

	if (((PageHeader) page)->pd_lower != BLCKSZ ||
		((PageHeader) page)->pd_upper != BLCKSZ ||
		((PageHeader) page)->pd_special != BLCKSZ ||
		header->magic != LSM_RUN_MAGIC || header->version != LSM_RUN_VERSION ||
		header->relid != RelationGetRelid(rel) ||
		header->manifest != manifest || header->ordinal != ordinal ||
		!EQ_CRC32C(header->crc, lsm_run_crc(header)))
		lsm_run_corrupt(rel, BufferGetBlockNumber(buffer));

	return header;
}

BlockNumber
LsmRunAppend(Relation rel, const char *const *blocks, uint32 nblocks, bool pending)
{
	LsmRunManifest manifest = {0};
	GenericXLogState *state;
	Buffer		buffers[LSM_RUN_MAX_BLOCKS + 1];
	BlockNumber first;

	if (!RelationIsPermanent(rel))
		ereport(ERROR,
				(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
				 errmsg("LSM runs require a permanent relation")));
	if (nblocks == 0 || nblocks > LSM_RUN_MAX_BLOCKS)
		elog(ERROR, "invalid LSM run block count: %u", nblocks);

	manifest.nblocks = nblocks;
	manifest.state = pending ? LSM_RUN_PENDING : 0;
	for (uint32 i = 0; i < nblocks; i++)
	{
		LsmBlockView view;
		uint32		len;

		if (!LsmBlockOpen(&view, blocks[i], LSM_RUN_BLOCK_BYTES) ||
			view.count == 0)
			elog(ERROR, "invalid data block for LSM run");

		LsmBlockRecord(&view, 0, &manifest.fences[i].first, &len);
		LsmBlockRecord(&view, view.count - 1, &manifest.fences[i].last, &len);
		if (i > 0 && manifest.fences[i - 1].last >= manifest.fences[i].first)
			elog(ERROR, "LSM run blocks must be in strictly increasing key order");
	}

	/*
	 * A transaction that only emits Generic WAL can otherwise commit
	 * without an XID and defer the WAL flush even with synchronous_commit.
	 */
	GetCurrentTransactionId();
	state = GenericXLogStart(rel);
	LockRelationForExtension(rel, ExclusiveLock);
	for (uint32 done = 0; done <= nblocks;)
	{
		uint32		extended;

		ExtendBufferedRelBy(BMR_REL(rel), MAIN_FORKNUM, NULL,
							EB_SKIP_EXTENSION_LOCK | EB_LOCK_FIRST,
							nblocks + 1 - done, buffers + done, &extended);
		for (uint32 i = 1; i < extended; i++)
			LockBuffer(buffers[done + i], BUFFER_LOCK_EXCLUSIVE);
		done += extended;
	}
	UnlockRelationForExtension(rel, ExclusiveLock);

	first = BufferGetBlockNumber(buffers[0]);
	/* Redo must restore all data pages before making the manifest visible. */
	for (uint32 i = 1; i <= nblocks; i++)
	{
		Page		image;

		Assert(BufferGetBlockNumber(buffers[i]) == first + i);
		image = GenericXLogRegisterBuffer(state, buffers[i], GENERIC_XLOG_FULL_IMAGE);
		lsm_run_write_page(image, RelationGetRelid(rel), first, i,
						   blocks[i - 1], LSM_RUN_BLOCK_BYTES);
	}
	lsm_run_write_page(GenericXLogRegisterBuffer(state, buffers[0],
											   GENERIC_XLOG_FULL_IMAGE),
					   RelationGetRelid(rel), first, 0, &manifest, sizeof(manifest));

	GenericXLogFinish(state);
	INJECTION_POINT("lsm-run-after-wal");
	/* Keep the manifest locked until every data page is available. */
	for (uint32 i = nblocks; i > 0; i--)
		UnlockReleaseBuffer(buffers[i]);
	UnlockReleaseBuffer(buffers[0]);

	return first;
}

/*
 * Pending pages are already in increasing logical TID order. Sealing
 * changes only their manifest, so no reader or index reference moves.
 * The caller excludes writers and relation replacement.
 */
bool
LsmRunTrySealPending(Relation rel, BlockNumber block)
{
	Buffer		buffer;
	GenericXLogState *state;
	LsmRunPageHeader *header;
	LsmRunManifest *manifest;

	GetCurrentTransactionId();
	if (block >= RelationGetNumberOfBlocks(rel))
		return false;
	buffer = ReadBuffer(rel, block);
	LockBuffer(buffer, BUFFER_LOCK_EXCLUSIVE);
	header = lsm_run_header(BufferGetPage(buffer));
	if (PageIsNew(BufferGetPage(buffer)) || header->magic != LSM_RUN_MAGIC ||
		header->ordinal != 0)
	{
		UnlockReleaseBuffer(buffer);
		return false;
	}
	header = (LsmRunPageHeader *) lsm_run_check_page(rel, buffer, block, 0);
	manifest = (LsmRunManifest *) (header + 1);
	if (manifest->state != LSM_RUN_PENDING)
	{
		UnlockReleaseBuffer(buffer);
		return false;
	}
	state = GenericXLogStart(rel);
	header = lsm_run_header(GenericXLogRegisterBuffer(state, buffer, 0));
	manifest = (LsmRunManifest *) (header + 1);
	manifest->state = LSM_RUN_SEALED;
	header->crc = lsm_run_crc(header);
	GenericXLogFinish(state);
	UnlockReleaseBuffer(buffer);
	INJECTION_POINT("lsm-pending-after-seal");
	return true;
}

static bool
lsm_run_next(Relation rel, BlockNumber limit, BlockNumber *next, LsmRun *run,
			 bool *pending)
{
	while (*next < limit)
	{
		BlockNumber block = (*next)++;
		Buffer		buffer = ReadBuffer(rel, block);
		const LsmRunPageHeader *header;
		const LsmRunManifest *manifest;

		LockBuffer(buffer, BUFFER_LOCK_SHARE);
		if (PageIsNew(BufferGetPage(buffer)))
		{
			UnlockReleaseBuffer(buffer);
			continue;
		}

		/*
		 * A standby can see data pages restored before their manifest.
		 * Verify their identity, then skip them without exposing rows.
		 */
		header = lsm_run_header(BufferGetPage(buffer));
		if (header->ordinal != 0)
		{
			if (header->ordinal > LSM_RUN_MAX_BLOCKS ||
				header->ordinal > block ||
				header->manifest != block - header->ordinal)
				lsm_run_corrupt(rel, block);
			lsm_run_check_page(rel, buffer, header->manifest, header->ordinal);
			UnlockReleaseBuffer(buffer);
			continue;
		}

		header = lsm_run_check_page(rel, buffer, block, 0);
		manifest = (const LsmRunManifest *) (header + 1);

		if (manifest->nblocks == 0 || manifest->nblocks > LSM_RUN_MAX_BLOCKS ||
			manifest->state > LSM_RUN_SEALED)
			lsm_run_corrupt(rel, block);
		/* An extension may have been in progress when limit was sampled. */
		if (manifest->nblocks > limit - *next)
		{
			*next = limit;
			UnlockReleaseBuffer(buffer);
			return false;
		}

		for (uint32 i = 0; i < manifest->nblocks; i++)
		{
			if (manifest->fences[i].first > manifest->fences[i].last ||
				(i > 0 && manifest->fences[i - 1].last >= manifest->fences[i].first))
				lsm_run_corrupt(rel, block);
		}
		run->manifest = block;
		run->nblocks = manifest->nblocks;
		if (pending != NULL)
			*pending = manifest->state == LSM_RUN_PENDING;
		memcpy(run->fences, manifest->fences, sizeof(run->fences));
		*next += run->nblocks;
		UnlockReleaseBuffer(buffer);
		return true;
	}
	return false;
}

bool
LsmRunNext(Relation rel, BlockNumber limit, BlockNumber *next, LsmRun *run)
{
	return lsm_run_next(rel, limit, next, run, NULL);
}

bool
LsmRunNextLive(Relation rel, BlockNumber limit, BlockNumber *next, LsmRun *run,
			   bool *pending)
{
	const LsmDirectory *directory = LsmDirectoryGet(rel);

	if (directory)
	{
		*next = Max(*next, 1);
		if (*next < directory->data_end &&
			lsm_run_next(rel, Min(limit, directory->data_end), next, run, pending))
			return true;
		*next = Max(*next, directory->suffix_start);
	}
	return lsm_run_next(rel, limit, next, run, pending);
}

void
LsmRunReadBlock(Relation rel, const LsmRun *run, uint32 ordinal, char *bytes)
{
	Buffer		buffer;
	const LsmRunPageHeader *header;

	Assert(ordinal < run->nblocks);
	buffer = ReadBuffer(rel, run->manifest + ordinal + 1);
	LockBuffer(buffer, BUFFER_LOCK_SHARE);
	header = lsm_run_check_page(rel, buffer, run->manifest, ordinal + 1);
	memcpy(bytes, header + 1, LSM_RUN_BLOCK_BYTES);
	UnlockReleaseBuffer(buffer);
}

uint32
LsmRunFindBlock(const LsmRun *run, uint64 key)
{
	uint32		lo = 0;
	uint32		hi = run->nblocks;

	while (lo < hi)
	{
		uint32		mid = lo + (hi - lo) / 2;

		if (run->fences[mid].last < key)
			lo = mid + 1;
		else
			hi = mid;
	}
	if (lo == run->nblocks || key < run->fences[lo].first)
		return run->nblocks;
	return lo;
}

/*
 * Return the largest allocated key in an append-ordered relation.  The
 * caller serializes allocation and append. Zero denotes an empty file.
 */
uint64
LsmRunLastKey(Relation rel, LsmRun *run)
{
	const LsmDirectory *directory = LsmDirectoryGet(rel);
	BlockNumber limit = RelationGetNumberOfBlocks(rel);
	BlockNumber start = directory ? directory->suffix_start : 0;

	for (BlockNumber end = limit; end > start;)
	{
		BlockNumber block = --end;
		Buffer		buffer = ReadBuffer(rel, block);
		const LsmRunPageHeader *header;
		BlockNumber manifest;

		LockBuffer(buffer, BUFFER_LOCK_SHARE);
		if (PageIsNew(BufferGetPage(buffer)))
		{
			UnlockReleaseBuffer(buffer);
			continue;
		}
		header = lsm_run_header(BufferGetPage(buffer));
		if (header->ordinal > LSM_RUN_MAX_BLOCKS || header->ordinal > block)
			lsm_run_corrupt(rel, block);
		manifest = block - header->ordinal;
		lsm_run_check_page(rel, buffer, manifest, header->ordinal);
		UnlockReleaseBuffer(buffer);

		if (!LsmRunNext(rel, limit, &manifest, run) || manifest != block + 1)
			lsm_run_corrupt(rel, block);
		return run->fences[run->nblocks - 1].last;
	}
	run->nblocks = 0;
	return directory ? directory->highwater : 0;
}

/*
 * Append a sorted prefix under the LSM writer lock. The existing data
 * offsets stay fixed, and the last data page and fence share one WAL record.
 */
const LsmMemTableEntry *
LsmRunAppendTail(Relation rel, const LsmRun *run, const LsmMemTable *table,
				 const LsmMemTableEntry *entry, bool pending)
{
	const LsmMemTableEntry *first = entry;
	GenericXLogState *state;
	Buffer		manifest_buffer;
	Buffer		data_buffer;
	LsmRunPageHeader *header;
	LsmRunManifest *manifest;
	LsmBlockBuilder builder;
	uint32		ordinal;
	uint64		last;

	if (run->nblocks == 0)
		return entry;
	ordinal = run->nblocks;
	last = run->fences[ordinal - 1].last;
	manifest_buffer = ReadBuffer(rel, run->manifest);
	LockBuffer(manifest_buffer, BUFFER_LOCK_EXCLUSIVE);
	header = (LsmRunPageHeader *) lsm_run_check_page(rel, manifest_buffer,
												 run->manifest, 0);
	manifest = (LsmRunManifest *) (header + 1);
	if (manifest->state != (pending ? LSM_RUN_PENDING : 0))
	{
		UnlockReleaseBuffer(manifest_buffer);
		return entry;
	}
	data_buffer = ReadBuffer(rel, run->manifest + ordinal);
	LockBuffer(data_buffer, BUFFER_LOCK_EXCLUSIVE);
	lsm_run_check_page(rel, data_buffer, run->manifest, ordinal);

	state = GenericXLogStart(rel);
	header = lsm_run_header(GenericXLogRegisterBuffer(state, data_buffer, 0));
	if (!LsmBlockResume(&builder, header + 1, LSM_RUN_BLOCK_BYTES))
		lsm_run_corrupt(rel, run->manifest + ordinal);

	while (entry)
	{
		uint64		key;
		uint32		len;
		const void *data = LsmMemTableEntryData(entry, &key, &len);
		LsmBlockAppendResult result;

		if (key <= last)
			elog(ERROR, "invalid LSM tail append order");
		result = LsmBlockAppend(&builder, key, data, len);
		if (result == LSM_BLOCK_FULL)
			break;
		if (result != LSM_BLOCK_APPENDED)
			elog(ERROR, "could not append LSM tail record");
		last = key;
		entry = LsmMemTableNext(table, entry);
	}

	if (entry == first)
		GenericXLogAbort(state);
	else
	{
		LsmBlockSeal(&builder);
		header->crc = lsm_run_crc(header);
		header = lsm_run_header(GenericXLogRegisterBuffer(state, manifest_buffer, 0));
		manifest = (LsmRunManifest *) (header + 1);
		if (manifest->nblocks != ordinal ||
			manifest->fences[ordinal - 1].last != run->fences[ordinal - 1].last)
			lsm_run_corrupt(rel, run->manifest);
		manifest->fences[ordinal - 1].last = last;
		header->crc = lsm_run_crc(header);
		GenericXLogFinish(state);
		INJECTION_POINT("lsm-run-after-wal");
	}
	UnlockReleaseBuffer(data_buffer);
	UnlockReleaseBuffer(manifest_buffer);
	return entry;
}

/*
 * The published runs of a SQL relation are in increasing key order. Every
 * nonzero page points back to its manifest, allowing bisection over physical
 * blocks without an auxiliary directory or a per-backend reconstruction.
 * Blank pages from interrupted extension are ignored.
 */
bool
LsmRunFind(Relation rel, uint64 key, LsmRun *run, LsmRunLookupStats *stats,
		   LsmDirectoryLookup *cache)
{
	const LsmDirectory *directory = LsmDirectoryGet(rel);
	BlockNumber lo = directory ? directory->suffix_start : 0;
	BlockNumber hi;
	BlockNumber limit;

	if (directory && key <= directory->highwater)
		return LsmDirectoryFind(rel, directory, key, run, stats, cache);
	limit = RelationGetNumberOfBlocks(rel);
	hi = limit;

	while (lo < hi)
	{
		BlockNumber probe = lo + (hi - lo) / 2;
		BlockNumber block = probe;
		BlockNumber manifest = InvalidBlockNumber;
		BlockNumber next;

		for (;;)
		{
			Buffer		buffer;
			const LsmRunPageHeader *header;

			CHECK_FOR_INTERRUPTS();
			buffer = ReadBuffer(rel, block);
			stats->probe_pages++;
			LockBuffer(buffer, BUFFER_LOCK_SHARE);
			if (!PageIsNew(BufferGetPage(buffer)))
			{
				header = lsm_run_header(BufferGetPage(buffer));
				if (header->ordinal > LSM_RUN_MAX_BLOCKS || header->ordinal > block)
					lsm_run_corrupt(rel, block);
				manifest = block - header->ordinal;
				lsm_run_check_page(rel, buffer, manifest, header->ordinal);
			}
			UnlockReleaseBuffer(buffer);
			if (BlockNumberIsValid(manifest) || block == lo)
				break;
			block--;
		}

		if (!BlockNumberIsValid(manifest))
		{
			lo = probe + 1;
			continue;
		}

		next = manifest;
		stats->manifests++;
		if (!LsmRunNext(rel, limit, &next, run))
		{
			/* The sampled relation size can cut off a concurrent append. */
			hi = manifest;
			continue;
		}
		if (run->manifest != manifest || next <= block)
			lsm_run_corrupt(rel, block);

		if (key < run->fences[0].first)
			hi = manifest;
		else if (key > run->fences[run->nblocks - 1].last)
			lo = Max(next, probe + 1);
		else
			return true;
	}

	return false;
}

/* Inspect a pinned page returned by ANALYZE's physical block sampler. */
bool
LsmRunSampleBuffer(Relation rel, Buffer buffer, char *bytes)
{
	BlockNumber block = BufferGetBlockNumber(buffer);
	const LsmRunPageHeader *header;
	bool		found = false;

	LockBuffer(buffer, BUFFER_LOCK_SHARE);
	if (!PageIsNew(BufferGetPage(buffer)))
	{
		header = lsm_run_header(BufferGetPage(buffer));
		if (header->ordinal > LSM_RUN_MAX_BLOCKS || header->ordinal > block)
			lsm_run_corrupt(rel, block);
		header = lsm_run_check_page(rel, buffer, block - header->ordinal,
									header->ordinal);
		if (header->ordinal != 0)
		{
			memcpy(bytes, header + 1, LSM_RUN_BLOCK_BYTES);
			found = true;
		}
	}
	UnlockReleaseBuffer(buffer);
	return found;
}

/*
 * The caller serializes modifications of the block. Original fences remain
 * durable allocated-key bounds even if VACUUM empties the block.
 */
void
LsmRunRewriteBlock(Relation rel, const LsmRun *run, uint32 ordinal,
				   const char *bytes)
{
	GenericXLogState *state = GenericXLogStart(rel);
	Buffer		buffer = ReadBuffer(rel, run->manifest + ordinal + 1);
	LsmRunPageHeader *image;

	LockBuffer(buffer, BUFFER_LOCK_EXCLUSIVE);
	lsm_run_check_page(rel, buffer, run->manifest, ordinal + 1);
	/*
	 * Preserve the page header and let Generic WAL log changed bytes.
	 * WAL still takes a full-page image when required after a checkpoint.
	 */
	image = lsm_run_header(GenericXLogRegisterBuffer(state, buffer, 0));
	memcpy(image + 1, bytes, LSM_RUN_BLOCK_BYTES);
	image->crc = lsm_run_crc(image);
	INJECTION_POINT("lsm-before-block-rewrite-wal");
	GenericXLogFinish(state);
	UnlockReleaseBuffer(buffer);
}
