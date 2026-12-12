/* Transaction-local Bloom coverage for locked, read-only index scans. */
#include "postgres.h"

#include "access/genam.h"
#include "access/itup.h"
#include "access/lsm_bloom.h"
#include "access/lsm_bloom_scan.h"
#include "access/nbtree.h"
#include "access/relscan.h"
#include "access/table.h"
#include "access/xact.h"
#include "catalog/index.h"
#include "catalog/pg_am_d.h"
#include "catalog/pg_class_d.h"
#include "catalog/pg_opfamily_d.h"
#include "catalog/pg_type_d.h"
#include "fmgr.h"
#include "miscadmin.h"
#include "utils/acl.h"
#include "utils/builtins.h"
#include "utils/fmgroids.h"
#include "utils/fmgrprotos.h"
#include "utils/memutils.h"
#include "utils/lsyscache.h"
#include "utils/rel.h"
#include "utils/snapmgr.h"

#define BLOOM_TOTAL_BYTES (2 * 1024 * 1024)

typedef struct LsmBloomCoverage
{
	MemoryContext context;
	Oid			indexid;
	Oid			user;
	RelFileLocator locator;
	Oid			equality;
	Oid			collation;
	int			stages;
	LsmBloom	filter[2];
	uint64		tested;
	uint64		rejected[2];
} LsmBloomCoverage;

static LsmBloomCoverage *coverage;
static bool callback_registered;

static void
bloom_xact_end(XactEvent event, void *arg)
{
	if (event == XACT_EVENT_COMMIT || event == XACT_EVENT_ABORT ||
		event == XACT_EVENT_PREPARE)
		coverage = NULL;
}

static bool
bloom_check_value(LsmBloomCoverage *state, Datum datum, bool insert)
{
	int64		integer;
	text	   *string = NULL;
	const void *bytes;
	int			len;
	bool		rejected = false;

	if (state->equality == F_TEXTEQ)
	{
		string = DatumGetTextPP(datum);
		bytes = VARDATA_ANY(string);
		len = VARSIZE_ANY_EXHDR(string);
	}
	else
	{
		integer = state->equality == F_INT4EQ ?
			DatumGetInt32(datum) : DatumGetInt64(datum);
		bytes = &integer;
		len = sizeof(integer);
	}

	for (int i = 0; i < state->stages; i++)
	{
		if (insert)
			LsmBloomAdd(&state->filter[i], bytes, len);
		else if (!LsmBloomMayContain(&state->filter[i], bytes, len))
		{
			state->rejected[i]++;
			rejected = true;
			break;
		}
	}
	if (string && (Pointer) string != DatumGetPointer(datum))
		pfree(string);
	return rejected;
}

Datum
lsm_bloom_prepare(PG_FUNCTION_ARGS)
{
	Oid			indexid = PG_GETARG_OID(0);
	int64		distinct = PG_GETARG_INT64(1);
	int			stages = PG_GETARG_INT32(2);
	Relation	heap;
	Relation	index;
	Oid			heapid;
	Oid			keytype;
	IndexScanDesc scan;
	MemoryContext context;
	LsmBloomCoverage *built;
	uint32		bytes;
	uint32		hashes;

	if (!XactReadOnly || IsSubTransaction() || RecoveryInProgress())
		ereport(ERROR,
				(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
				 errmsg("Bloom preparation requires a top-level read-only transaction on the primary")));
	if (stages < 0 || stages > 2 ||
		(stages && (distinct <= 0 ||
					!LsmBloomSize(distinct, 0.01, BLOOM_TOTAL_BYTES, &bytes, &hashes))))
		ereport(ERROR,
				(errcode(ERRCODE_INVALID_PARAMETER_VALUE),
				 errmsg("invalid Bloom mode or distinct count exceeds the memory budget")));

	if (coverage)
	{
		MemoryContextDelete(coverage->context);
		coverage = NULL;
	}
	if (stages == 0)
		PG_RETURN_INT64(0);

	heapid = IndexGetRelation(indexid, false);
	if (!object_ownercheck(RelationRelationId, heapid, GetUserId()))
		aclcheck_error(ACLCHECK_NOT_OWNER, OBJECT_TABLE, get_rel_name(heapid));

	/*
	 * Hold the writer-excluding lock until transaction end. Building from
	 * the B-tree includes versions beyond the caller's SQL snapshot.
	 */
	heap = table_open(heapid, ShareLock);
	if (!object_ownercheck(RelationRelationId, heapid, GetUserId()) ||
		heap->rd_rel->relrowsecurity)
		ereport(ERROR,
				(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
				 errmsg("Bloom preparation requires an owned table without row security")));
	index = index_open(indexid, AccessShareLock);
	if (heap->rd_rel->relam != LSM_TABLE_AM_OID ||
		index->rd_rel->relam != BTREE_AM_OID ||
		index->rd_index->indrelid != heapid ||
		!index->rd_index->indisvalid || !index->rd_index->indisready ||
		index->rd_index->indnkeyatts != 1 ||
		index->rd_index->indkey.values[0] <= 0 ||
		RelationGetIndexPredicate(index) != NIL)
		ereport(ERROR,
				(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
				 errmsg("Bloom preparation requires a valid, nonpartial, single-key LSM B-tree index")));
	keytype = TupleDescAttr(RelationGetDescr(index), 0)->atttypid;
	if (!(((keytype == INT4OID || keytype == INT8OID) &&
		   index->rd_opfamily[0] == INTEGER_BTREE_FAM_OID) ||
		  (keytype == TEXTOID && index->rd_opfamily[0] == TEXT_BTREE_FAM_OID &&
		   get_collation_isdeterministic(index->rd_indcollation[0]))))
		ereport(ERROR,
				(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
				 errmsg("Bloom preparation requires an integer key or a text key with deterministic collation")));

	/* Give both modes the same total bit budget, rounded down by a byte. */
	if (stages == 2)
	{
		bytes /= 2;
		hashes = (hashes + 1) / 2;
	}

	context = AllocSetContextCreate(TopTransactionContext, "LSM Bloom coverage",
									ALLOCSET_DEFAULT_SIZES);
	built = MemoryContextAllocZero(context, sizeof(*built));
	built->context = context;
	built->indexid = indexid;
	built->user = GetUserId();
	built->locator = index->rd_locator;
	built->equality = keytype == INT4OID ? F_INT4EQ :
		(keytype == INT8OID ? F_INT8EQ : F_TEXTEQ);
	built->collation = index->rd_indcollation[0];
	built->stages = stages;
	for (int i = 0; i < stages; i++)
		LsmBloomInit(&built->filter[i], MemoryContextAlloc(context, bytes),
					 bytes, hashes, i == 0 ? 42 : 1729);

	scan = index_beginscan(heap, index, SnapshotAny, 0, 0);
	scan->xs_want_itup = true;
	index_rescan(scan, NULL, 0, NULL, 0);
	while (index_getnext_tid(scan, ForwardScanDirection))
	{
		bool		isnull;
		Datum		value = index_getattr(scan->xs_itup, 1, scan->xs_itupdesc, &isnull);

		CHECK_FOR_INTERRUPTS();
		if (!isnull)
			(void) bloom_check_value(built, value, true);
	}
	index_endscan(scan);
	index_close(index, NoLock);
	table_close(heap, NoLock);
	if (!callback_registered)
	{
		RegisterXactCallback(bloom_xact_end, NULL);
		callback_registered = true;
	}
	coverage = built;
	PG_RETURN_INT64((int64) bytes * stages);
}

bool
LsmBloomRejectScan(IndexScanDesc scan)
{
	ScanKey		key;

	if (!coverage || coverage->user != GetUserId() || !XactReadOnly ||
		TransactionIdIsValid(GetTopTransactionIdIfAny()) || scan->parallel_scan ||
		scan->numberOfKeys != 1 || !IsMVCCSnapshot(scan->xs_snapshot) ||
		coverage->indexid != RelationGetRelid(scan->indexRelation) ||
		!RelFileLocatorEquals(coverage->locator, scan->indexRelation->rd_locator))
		return false;
	key = &scan->keyData[0];
	if (key->sk_attno != 1 || key->sk_flags != 0 ||
		key->sk_strategy != BTEqualStrategyNumber ||
		key->sk_func.fn_oid != coverage->equality ||
		(coverage->equality == F_TEXTEQ && key->sk_collation != coverage->collation))
		return false;
	coverage->tested++;
	return bloom_check_value(coverage, key->sk_argument, false);
}

Datum
lsm_bloom_stats(PG_FUNCTION_ARGS)
{
	if (!coverage || coverage->user != GetUserId())
		PG_RETURN_NULL();
	PG_RETURN_TEXT_P(cstring_to_text(psprintf("mode=%d tested=" UINT64_FORMAT
											" rejected_first=" UINT64_FORMAT
											" rejected_second=" UINT64_FORMAT,
											coverage->stages, coverage->tested,
											coverage->rejected[0], coverage->rejected[1])));
}
