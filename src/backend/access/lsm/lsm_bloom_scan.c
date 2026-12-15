/* Bloom coverage for native B-tree equality scans on LSM tables. */
#include "postgres.h"

#include "access/genam.h"
#include "access/itup.h"
#include "access/lsm_bloom.h"
#include "access/lsm_bloom_scan.h"
#include "access/nbtree.h"
#include "access/relscan.h"
#include "access/relation.h"
#include "access/table.h"
#include "access/xact.h"
#include "catalog/index.h"
#include "catalog/pg_am_d.h"
#include "catalog/pg_class_d.h"
#include "catalog/pg_opfamily_d.h"
#include "catalog/pg_type_d.h"
#include "fmgr.h"
#include "miscadmin.h"
#include "port/atomics.h"
#include "storage/dsm_registry.h"
#include "storage/lwlock.h"
#include "utils/acl.h"
#include "utils/builtins.h"
#include "utils/fmgroids.h"
#include "utils/fmgrprotos.h"
#include "utils/memutils.h"
#include "utils/lsyscache.h"
#include "utils/rel.h"
#include "utils/snapmgr.h"

#define BLOOM_TOTAL_BYTES (2 * 1024 * 1024)
#define BLOOM_SHARED_SLOTS 4

bool			lsm_shared_bloom = false;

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

typedef struct LsmSharedBloom
{
	LWLockPadded mutex;
	RelFileLocator locator;
	Oid			indexid;
	Oid			user;
	Oid			equality;
	Oid			collation;
	int			stages;
	uint32		bytes;
	uint32		hashes;
	pg_atomic_uint64 tested;
	pg_atomic_uint64 rejected[2];
	uint8		bits[BLOOM_TOTAL_BYTES];
} LsmSharedBloom;

static void
bloom_registry_init(void *ptr)
{
	LsmSharedBloom *registry = ptr;
	int			tranche = LWLockNewTrancheId();

	for (int i = 0; i < BLOOM_SHARED_SLOTS; i++)
	{
		LWLockInitialize(&registry[i].mutex.lock, tranche);
		pg_atomic_init_u64(&registry[i].tested, 0);
		for (int j = 0; j < 2; j++)
			pg_atomic_init_u64(&registry[i].rejected[j], 0);
	}
}

static LsmSharedBloom *
bloom_shared_slot(Relation index)
{
	static LsmSharedBloom *registry;

	if (registry == NULL)
	{
		bool		found;

		registry = GetNamedDSMSegment("HybridDB shared Bloom registry",
									  sizeof(*registry) * BLOOM_SHARED_SLOTS,
									  bloom_registry_init, &found);
		LWLockRegisterTranche(registry[0].mutex.lock.tranche, "HybridDB shared Bloom");
	}
	return &registry[RelationGetRelid(index) % BLOOM_SHARED_SLOTS];
}

static bool
bloom_shared_matches(const LsmSharedBloom *slot, Relation index)
{
	return slot->indexid == RelationGetRelid(index) &&
		RelFileLocatorEquals(slot->locator, index->rd_locator);
}

static void
bloom_shared_publish(Relation index, const LsmBloomCoverage *built)
{
	LsmSharedBloom *slot = bloom_shared_slot(index);

	LWLockAcquire(&slot->mutex.lock, LW_EXCLUSIVE);
	slot->locator = built->locator;
	slot->indexid = built->indexid;
	slot->user = built->user;
	slot->equality = built->equality;
	slot->collation = built->collation;
	slot->stages = built->stages;
	slot->bytes = built->filter[0].bytes;
	slot->hashes = built->filter[0].hashes;
	pg_atomic_write_u64(&slot->tested, 0);
	for (int i = 0; i < slot->stages; i++)
	{
		memcpy(slot->bits + i * slot->bytes, built->filter[i].bits, slot->bytes);
		pg_atomic_write_u64(&slot->rejected[i], 0);
	}
	LWLockRelease(&slot->mutex.lock);
}

void
LsmBloomInvalidateIndex(Relation index)
{
	LsmSharedBloom *slot;

	if (!lsm_shared_bloom)
		return;
	slot = bloom_shared_slot(index);
	LWLockAcquire(&slot->mutex.lock, LW_EXCLUSIVE);
	if (bloom_shared_matches(slot, index))
		slot->indexid = InvalidOid;
	LWLockRelease(&slot->mutex.lock);
}

static LsmBloomCoverage *coverage;
static bool callback_registered;
static Oid shared_stats_index;

static void
bloom_xact_end(XactEvent event, void *arg)
{
	if (event == XACT_EVENT_COMMIT || event == XACT_EVENT_ABORT ||
		event == XACT_EVENT_PREPARE)
		coverage = NULL;
}

typedef struct LsmBloomKey
{
	int64		integer;
	text	   *string;
	const void *bytes;
	int			len;
} LsmBloomKey;

static void
bloom_key_init(LsmBloomKey *key, Oid equality, Datum datum)
{
	key->string = NULL;
	if (equality == F_TEXTEQ)
	{
		key->string = DatumGetTextPP(datum);
		key->bytes = VARDATA_ANY(key->string);
		key->len = VARSIZE_ANY_EXHDR(key->string);
	}
	else
	{
		key->integer = equality == F_INT4EQ ? DatumGetInt32(datum) : DatumGetInt64(datum);
		key->bytes = &key->integer;
		key->len = sizeof(key->integer);
	}
}

static void
bloom_key_release(LsmBloomKey *key, Datum datum)
{
	if (key->string && (Pointer) key->string != DatumGetPointer(datum))
		pfree(key->string);
}

static uint64
bloom_seed(int stage)
{
	return stage == 0 ? 42 : 1729;
}

static bool
bloom_check_value(LsmBloomCoverage *state, Datum datum, bool insert)
{
	LsmBloomKey key;
	bool		rejected = false;

	bloom_key_init(&key, state->equality, datum);
	for (int i = 0; i < state->stages; i++)
	{
		if (insert)
			LsmBloomAdd(&state->filter[i], key.bytes, key.len);
		else if (!LsmBloomMayContain(&state->filter[i], key.bytes, key.len))
		{
			state->rejected[i]++;
			rejected = true;
			break;
		}
	}
	bloom_key_release(&key, datum);
	return rejected;
}

void
LsmBloomPublishIndexKey(Relation index, Datum value)
{
	LsmSharedBloom *slot = bloom_shared_slot(index);
	Oid			equality = InvalidOid;
	LsmBloomKey key;

	LWLockAcquire(&slot->mutex.lock, LW_SHARED);
	if (bloom_shared_matches(slot, index))
		equality = slot->equality;
	LWLockRelease(&slot->mutex.lock);
	if (!OidIsValid(equality))
		return;

	bloom_key_init(&key, equality, value);
	LWLockAcquire(&slot->mutex.lock, LW_EXCLUSIVE);
	if (bloom_shared_matches(slot, index) && equality == slot->equality)
	{
		for (int i = 0; i < slot->stages; i++)
		{
			LsmBloom	filter = {slot->bits + i * slot->bytes, slot->bytes,
				slot->hashes, bloom_seed(i)};

			LsmBloomAdd(&filter, key.bytes, key.len);
		}
	}
	LWLockRelease(&slot->mutex.lock);
	bloom_key_release(&key, value);
}

static bool
bloom_shared_reject(IndexScanDesc scan, ScanKey skey)
{
	Relation	index = scan->indexRelation;
	LsmSharedBloom *slot = bloom_shared_slot(index);
	LsmBloomKey key;
	bool		rejected = false;

	/* Resolve any external text value before taking the registry lock. */
	bloom_key_init(&key, skey->sk_func.fn_oid, skey->sk_argument);
	LWLockAcquire(&slot->mutex.lock, LW_SHARED);
	if (bloom_shared_matches(slot, index) && slot->user == GetUserId() &&
		slot->equality == skey->sk_func.fn_oid &&
		(slot->equality != F_TEXTEQ || slot->collation == skey->sk_collation))
	{
		pg_atomic_fetch_add_u64(&slot->tested, 1);
		for (int i = 0; i < slot->stages; i++)
		{
			LsmBloom	filter = {slot->bits + i * slot->bytes, slot->bytes,
				slot->hashes, bloom_seed(i)};

			if (!LsmBloomMayContain(&filter, key.bytes, key.len))
			{
				pg_atomic_fetch_add_u64(&slot->rejected[i], 1);
				rejected = true;
				break;
			}
		}
	}
	LWLockRelease(&slot->mutex.lock);
	bloom_key_release(&key, skey->sk_argument);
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
	{
		if (lsm_shared_bloom)
		{
			Relation	off = index_open(indexid, AccessShareLock);

			if (!object_ownercheck(RelationRelationId, IndexGetRelation(indexid, false),
								   GetUserId()))
				aclcheck_error(ACLCHECK_NOT_OWNER, OBJECT_INDEX, RelationGetRelationName(off));
			LsmBloomInvalidateIndex(off);
			index_close(off, AccessShareLock);
		}
		PG_RETURN_INT64(0);
	}

	heapid = IndexGetRelation(indexid, false);
	if (!object_ownercheck(RelationRelationId, heapid, GetUserId()))
		aclcheck_error(ACLCHECK_NOT_OWNER, OBJECT_TABLE, get_rel_name(heapid));

	/*
	 * Build from every physical B-tree key while writers are excluded.
	 * Shared coverage is published before releasing the lock to writers.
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
					 bytes, hashes, bloom_seed(i));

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
	if (lsm_shared_bloom)
	{
		bloom_shared_publish(index, built);
		shared_stats_index = indexid;
		MemoryContextDelete(context);
		index_close(index, AccessShareLock);
		table_close(heap, ShareLock);
		PG_RETURN_INT64((int64) bytes * stages);
	}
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

	if (scan->parallel_scan || scan->numberOfKeys != 1 ||
		!IsMVCCSnapshot(scan->xs_snapshot))
		return false;
	key = &scan->keyData[0];
	if (key->sk_attno != 1 || key->sk_flags != 0 ||
		key->sk_strategy != BTEqualStrategyNumber)
		return false;
	if (lsm_shared_bloom && !IsolationIsSerializable() && scan->heapRelation &&
		scan->heapRelation->rd_rel->relam == LSM_TABLE_AM_OID &&
		(key->sk_func.fn_oid == F_INT4EQ || key->sk_func.fn_oid == F_INT8EQ ||
		 key->sk_func.fn_oid == F_TEXTEQ))
		return bloom_shared_reject(scan, key);

	if (!coverage || coverage->user != GetUserId() || !XactReadOnly ||
		TransactionIdIsValid(GetTopTransactionIdIfAny()) ||
		coverage->indexid != RelationGetRelid(scan->indexRelation) ||
		!RelFileLocatorEquals(coverage->locator, scan->indexRelation->rd_locator) ||
		key->sk_func.fn_oid != coverage->equality ||
		(coverage->equality == F_TEXTEQ && key->sk_collation != coverage->collation))
		return false;
	coverage->tested++;
	return bloom_check_value(coverage, key->sk_argument, false);
}

Datum
lsm_bloom_stats(PG_FUNCTION_ARGS)
{
	if (lsm_shared_bloom && OidIsValid(shared_stats_index))
	{
		Relation	index = try_relation_open(shared_stats_index, AccessShareLock);
		int			stages = 0;
		uint64		tested = 0;
		uint64		rejected[2] = {0, 0};

		if (index == NULL)
			PG_RETURN_NULL();
		if (index->rd_rel->relkind == RELKIND_INDEX)
		{
			LsmSharedBloom *slot = bloom_shared_slot(index);

			LWLockAcquire(&slot->mutex.lock, LW_SHARED);
			if (bloom_shared_matches(slot, index) && slot->user == GetUserId())
			{
				stages = slot->stages;
				tested = pg_atomic_read_u64(&slot->tested);
				for (int i = 0; i < stages; i++)
					rejected[i] = pg_atomic_read_u64(&slot->rejected[i]);
			}
			LWLockRelease(&slot->mutex.lock);
		}
		relation_close(index, AccessShareLock);
		if (stages == 0)
			PG_RETURN_NULL();
		PG_RETURN_TEXT_P(cstring_to_text(psprintf("mode=%d tested=" UINT64_FORMAT
												 " rejected_first=" UINT64_FORMAT
												 " rejected_second=" UINT64_FORMAT,
												 stages, tested, rejected[0], rejected[1])));
	}

	if (!coverage || coverage->user != GetUserId())
		PG_RETURN_NULL();
	PG_RETURN_TEXT_P(cstring_to_text(psprintf("mode=%d tested=" UINT64_FORMAT
											" rejected_first=" UINT64_FORMAT
											" rejected_second=" UINT64_FORMAT,
											coverage->stages, coverage->tested,
											coverage->rejected[0], coverage->rejected[1])));
}
