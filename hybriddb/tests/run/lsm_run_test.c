/*
 * Backend test driver for physical records. Use only with the dedicated
 * fixture relation while autovacuum is disabled.
 */
#include "postgres.h"

#include "access/generic_xlog.h"
#include "access/lsm_block.h"
#include "access/lsm_run.h"
#include "access/relation.h"
#include "access/xact.h"
#include "fmgr.h"
#include "port/pg_crc32c.h"
#include "storage/bufmgr.h"
#include "utils/builtins.h"

PG_MODULE_MAGIC;

PG_FUNCTION_INFO_V1(lsm_test_append);
PG_FUNCTION_INFO_V1(lsm_test_lookup);
PG_FUNCTION_INFO_V1(lsm_test_extend);
PG_FUNCTION_INFO_V1(lsm_test_lookup_locked);
PG_FUNCTION_INFO_V1(lsm_test_corrupt);

Datum
lsm_test_append(PG_FUNCTION_ARGS)
{
	Relation	rel = relation_open(PG_GETARG_OID(0), RowExclusiveLock);
	int64		base = PG_GETARG_INT64(1);
	char		data[LSM_RUN_MAX_BLOCKS][LSM_RUN_BLOCK_BYTES];
	const char *blocks[LSM_RUN_MAX_BLOCKS];
	BlockNumber manifest;

	for (int i = 0; i < LSM_RUN_MAX_BLOCKS; i++)
	{
		LsmBlockBuilder builder;
		uint64		key = base + 10 * i;

		LsmBlockBegin(&builder, data[i], sizeof(data[i]));
		if (LsmBlockAppend(&builder, key, &key, sizeof(key)) != LSM_BLOCK_APPENDED)
			elog(ERROR, "could not fill test data block");
		key++;
		if (LsmBlockAppend(&builder, key, &key, sizeof(key)) != LSM_BLOCK_APPENDED)
			elog(ERROR, "could not fill test data block");
		LsmBlockSeal(&builder);
		blocks[i] = data[i];
	}
	manifest = LsmRunAppend(rel, blocks, lengthof(blocks), false);
	relation_close(rel, NoLock);
	PG_RETURN_INT64(manifest);
}

Datum
lsm_test_lookup(PG_FUNCTION_ARGS)
{
	Relation	rel = relation_open(PG_GETARG_OID(0), AccessShareLock);
	uint64		key = PG_GETARG_INT64(1);
	BlockNumber limit = RelationGetNumberOfBlocks(rel);
	BlockNumber next = 0;
	LsmRun		run;

	while (LsmRunNext(rel, limit, &next, &run))
	{
		uint32		block = LsmRunFindBlock(&run, key);
		char		bytes[LSM_RUN_BLOCK_BYTES];
		LsmBlockView view;
		uint64		found;
		uint64		value;
		uint32		len;
		const void *data;

		if (block == run.nblocks)
			continue;
		LsmRunReadBlock(rel, &run, block, bytes);
		if (!LsmBlockOpen(&view, bytes, sizeof(bytes)))
			elog(ERROR, "invalid LSM block after reading");
		data = LsmBlockRecord(&view, LsmBlockLowerBound(&view, key), &found, &len);
		if (data == NULL || found != key)
			continue;
		if (len != sizeof(value))
			elog(ERROR, "unexpected LSM test record length");
		memcpy(&value, data, sizeof(value));
		relation_close(rel, AccessShareLock);
		PG_RETURN_INT64(value);
	}

	relation_close(rel, AccessShareLock);
	PG_RETURN_NULL();
}

/* Leave an empty extension behind, as an interrupted append can do. */
Datum
lsm_test_extend(PG_FUNCTION_ARGS)
{
	Relation	rel = relation_open(PG_GETARG_OID(0), RowExclusiveLock);
	Buffer		buffer = ExtendBufferedRel(BMR_REL(rel), MAIN_FORKNUM, NULL, 0);

	ReleaseBuffer(buffer);
	relation_close(rel, NoLock);
	PG_RETURN_VOID();
}

Datum
lsm_test_lookup_locked(PG_FUNCTION_ARGS)
{
	Relation	rel = relation_open(PG_GETARG_OID(0), AccessShareLock);
	uint64		key = PG_GETARG_INT64(1);
	LsmRun		run;
	BlockNumber limit = RelationGetNumberOfBlocks(rel);
	BlockNumber next = 0;

	while (LsmRunNext(rel, limit, &next, &run))
	{
		uint32		block = LsmRunFindBlock(&run, key);

		if (block < run.nblocks)
		{
			char		bytes[LSM_RUN_BLOCK_BYTES];
			LsmBlockView view;
			Buffer		buffer = LsmRunOpenBlockLocked(rel, &run, block, bytes, &view);
			uint64		found;
			uint64		value;
			uint32		len;
			const void *data = LsmBlockRecord(&view, LsmBlockLowerBound(&view, key),
											 &found, &len);

			if (data && found == key)
			{
				if (len != sizeof(value))
					elog(ERROR, "unexpected LSM test record length");
				memcpy(&value, data, sizeof(value));
				if (BufferIsValid(buffer))
					UnlockReleaseBuffer(buffer);
				relation_close(rel, AccessShareLock);
				PG_RETURN_INT64(value);
			}
			if (BufferIsValid(buffer))
				UnlockReleaseBuffer(buffer);
		}
	}
	relation_close(rel, AccessShareLock);
	PG_RETURN_NULL();
}

Datum
lsm_test_corrupt(PG_FUNCTION_ARGS)
{
	Relation	rel = relation_open(PG_GETARG_OID(0), AccessExclusiveLock);
	uint64		key = PG_GETARG_INT64(1);
	bool		inner = PG_GETARG_BOOL(2);
	LsmRun		run;
	LsmRunLookupStats stats = {0};
	uint32		block;

	if (!LsmRunFind(rel, key, &run, &stats, NULL) || LsmRunIsInline(&run))
		elog(ERROR, "expected a separate LSM data page");
	block = LsmRunFindBlock(&run, key);
	if (block == run.nblocks)
		elog(ERROR, "missing LSM test block");
	GetCurrentTransactionId();
	if (inner)
	{
		char		bytes[LSM_RUN_BLOCK_BYTES];

		LsmRunReadBlock(rel, &run, block, bytes);
		bytes[LSM_BLOCK_HEADER_BYTES - 1] ^= 1;
		LsmRunRewriteBlock(rel, &run, block, bytes, key);
	}
	else
	{
		Buffer		buffer = ReadBuffer(rel, LsmRunDataBlock(&run, block));
		GenericXLogState *state;
		Page		image;

		LockBuffer(buffer, BUFFER_LOCK_EXCLUSIVE);
		state = GenericXLogStart(rel);
		image = GenericXLogRegisterBuffer(state, buffer, 0);
		image[BLCKSZ - LSM_RUN_BLOCK_BYTES - sizeof(pg_crc32c)] ^= 1;
		GenericXLogFinish(state);
		UnlockReleaseBuffer(buffer);
	}
	relation_close(rel, NoLock);
	PG_RETURN_VOID();
}
