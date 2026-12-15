/*
 * Backend test driver for physical records. Use only with the dedicated
 * fixture relation while autovacuum is disabled.
 */
#include "postgres.h"

#include "access/lsm_block.h"
#include "access/lsm_run.h"
#include "access/relation.h"
#include "fmgr.h"
#include "storage/bufmgr.h"
#include "utils/builtins.h"

PG_MODULE_MAGIC;

PG_FUNCTION_INFO_V1(lsm_test_append);
PG_FUNCTION_INFO_V1(lsm_test_lookup);
PG_FUNCTION_INFO_V1(lsm_test_extend);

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
