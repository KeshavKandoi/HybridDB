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
#include "common/hashfn.h"
#include "fmgr.h"
#include "miscadmin.h"
#include "port/atomics.h"
#include "portability/instr_time.h"
#include "storage/dsm_registry.h"
#include "storage/lmgr.h"
#include "storage/lwlock.h"
#include "utils/acl.h"
#include "utils/builtins.h"
#include "utils/fmgroids.h"
#include "utils/fmgrprotos.h"
#include "utils/injection_point.h"
#include "utils/memutils.h"
#include "utils/lsyscache.h"
#include "utils/rel.h"
#include "utils/snapmgr.h"

#define BLOOM_TOTAL_BYTES (2 * 1024 * 1024)
#define BLOOM_SHARED_SLOTS 4
#define BLOOM_AUTO 3
#define BLOOM_SAMPLE_INTERVAL 32
#define BLOOM_SAMPLE_WINDOW 64
#define BLOOM_REBUILD_PROBES 1048576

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
	LsmBloom	filter[3];
	uint64		tested;
	uint64		rejected[2];
} LsmBloomCoverage;

typedef struct LsmBloomWindow
{
	uint32		samples;
	uint32		hits;
	uint32		false_positives[3];
	uint64		ns[3];
	uint64		exact_ns;
	uint64		write_ns;
} LsmBloomWindow;

typedef struct LsmBloomController
{
	LsmBloomWindow window;
	uint64		samples;
	uint64		misses;
	uint64		joint_false_positives;
	uint64		probes_at_update;
	uint64		rebuild_ns;
	double		last_hit_rate;
	LsmBloomMode mode;
	LsmBloomMode candidate;
	int			streak;
} LsmBloomController;

typedef struct LsmBloomGeneration
{
	RelFileLocator locator;
	Oid			indexid;
	Oid			user;
	Oid			equality;
	Oid			collation;
	int			stages;
	uint32		bytes;
	uint32		hashes;
	uint64		token;
	pg_atomic_uint64 tested;
	pg_atomic_uint64 rejected[2];
	LsmBloomController controller;
	uint8		bits[BLOOM_TOTAL_BYTES];
} LsmBloomGeneration;

typedef struct LsmSharedBloom
{
	LWLockPadded mutex;
	int			active;
	uint64		build_token;
	LsmBloomGeneration generation[2];
} LsmSharedBloom;

static void
bloom_registry_init(void *ptr)
{
	LsmSharedBloom *registry = ptr;
	int			tranche = LWLockNewTrancheId();

	for (int i = 0; i < BLOOM_SHARED_SLOTS; i++)
	{
		LWLockInitialize(&registry[i].mutex.lock, tranche);
		for (int j = 0; j < 2; j++)
		{
			LsmBloomGeneration *generation = &registry[i].generation[j];

			pg_atomic_init_u64(&generation->tested, 0);
			for (int k = 0; k < 2; k++)
				pg_atomic_init_u64(&generation->rejected[k], 0);
		}
	}
}

static LsmSharedBloom *
bloom_shared_slot(Relation index)
{
	static LsmSharedBloom *registry;

	if (registry == NULL)
	{
		bool		found;

		registry = GetNamedDSMSegment("HybridDB shared Bloom generations",
									  sizeof(*registry) * BLOOM_SHARED_SLOTS,
									  bloom_registry_init, &found);
		LWLockRegisterTranche(registry[0].mutex.lock.tranche, "HybridDB shared Bloom");
	}
	return &registry[RelationGetRelid(index) % BLOOM_SHARED_SLOTS];
}

static bool
bloom_shared_matches(const LsmBloomGeneration *generation, Relation index)
{
	return generation->indexid == RelationGetRelid(index) &&
		RelFileLocatorEquals(generation->locator, index->rd_locator);
}

/* AUTO maintains an equal-sized single candidate and pair of halves. */
static uint32
bloom_generation_bytes(const LsmBloomGeneration *generation, int stage)
{
	return generation->stages == BLOOM_AUTO && stage > 0 ?
		generation->bytes / 2 : generation->bytes;
}

static uint8 *
bloom_generation_bits(LsmBloomGeneration *generation, int stage)
{
	if (generation->stages == BLOOM_AUTO && stage > 0)
		return generation->bits + generation->bytes +
			(stage - 1) * (generation->bytes / 2);
	return generation->bits + stage * generation->bytes;
}

static uint32
bloom_generation_hashes(const LsmBloomGeneration *generation, int stage)
{
	return generation->stages == BLOOM_AUTO && stage > 0 ?
		(generation->hashes + 1) / 2 : generation->hashes;
}

/* The initial ShareLock drains inserts that could have missed this generation. */
static uint64
bloom_shared_begin(LsmSharedBloom *slot, const LsmBloomCoverage *built)
{
	LsmBloomGeneration *building;
	uint64		token;

	LWLockAcquire(&slot->mutex.lock, LW_EXCLUSIVE);
	building = &slot->generation[1 - slot->active];
	token = ++slot->build_token;
	building->locator = built->locator;
	building->indexid = built->indexid;
	building->user = built->user;
	building->equality = built->equality;
	building->collation = built->collation;
	building->stages = built->stages;
	building->bytes = built->filter[0].bytes;
	building->hashes = built->filter[0].hashes;
	building->token = token;
	memset(&building->controller, 0, sizeof(building->controller));
	for (int i = 0; i < building->stages; i++)
		memset(bloom_generation_bits(building, i), 0,
			   bloom_generation_bytes(building, i));
	pg_atomic_write_u64(&building->tested, 0);
	for (int i = 0; i < 2; i++)
		pg_atomic_write_u64(&building->rejected[i], 0);
	LWLockRelease(&slot->mutex.lock);
	return token;
}

static uint64
bloom_elapsed_ns(instr_time start)
{
	instr_time	end;

	INSTR_TIME_SET_CURRENT(end);
	INSTR_TIME_SUBTRACT(end, start);
	return INSTR_TIME_GET_NANOSEC(end);
}

static bool
bloom_shared_finish(LsmSharedBloom *slot, uint64 token,
					const LsmBloomCoverage *built, const instr_time *start)
{
	LsmBloomGeneration *building;
	bool		published = false;

	LWLockAcquire(&slot->mutex.lock, LW_EXCLUSIVE);
	building = &slot->generation[1 - slot->active];
	if (slot->build_token == token && OidIsValid(building->indexid))
	{
		if (built)
		{
			for (int i = 0; i < building->stages; i++)
			{
				uint8	   *dest = bloom_generation_bits(building, i);
				const uint8 *src = built->filter[i].bits;

				for (uint32 j = 0; j < built->filter[i].bytes; j++)
					dest[j] |= src[j];
			}

			/* Readers and writers hold this lock while using a generation. */
			building->controller.rebuild_ns = bloom_elapsed_ns(*start);
			slot->generation[slot->active].indexid = InvalidOid;
			slot->active = 1 - slot->active;
			published = true;
		}
		else
			building->indexid = InvalidOid;
	}
	LWLockRelease(&slot->mutex.lock);
	return published;
}

void
LsmBloomInvalidateIndex(Relation index)
{
	LsmSharedBloom *slot;

	if (!lsm_shared_bloom)
		return;
	slot = bloom_shared_slot(index);
	LWLockAcquire(&slot->mutex.lock, LW_EXCLUSIVE);
	for (int i = 0; i < 2; i++)
		if (bloom_shared_matches(&slot->generation[i], index))
			slot->generation[i].indexid = InvalidOid;
	LWLockRelease(&slot->mutex.lock);
}

static LsmBloomCoverage *coverage;
static bool callback_registered;
static Oid shared_stats_index;
static LsmSharedBloom *building_slot;
static uint64 building_token;

static void
bloom_xact_end(XactEvent event, void *arg)
{
	if (event == XACT_EVENT_COMMIT || event == XACT_EVENT_ABORT ||
		event == XACT_EVENT_PREPARE)
	{
		coverage = NULL;
		if (building_slot)
		{
			bloom_shared_finish(building_slot, building_token, NULL, NULL);
			building_slot = NULL;
		}
	}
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
	return stage == 0 ? 42 : (stage == 1 ? 1729 : 4111);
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

static LsmBloom
bloom_generation_filter(LsmBloomGeneration *generation, int stage)
{
	LsmBloom	filter = {bloom_generation_bits(generation, stage),
		bloom_generation_bytes(generation, stage),
		bloom_generation_hashes(generation, stage), bloom_seed(stage)};

	return filter;
}


void
LsmBloomPublishIndexKey(Relation index, Datum value)
{
	LsmSharedBloom *slot = bloom_shared_slot(index);
	Oid			equality = InvalidOid;
	LsmBloomKey key;
	instr_time	start;
	uint64		timed_token = 0;

	LWLockAcquire(&slot->mutex.lock, LW_SHARED);
	for (int i = 0; i < 2; i++)
		if (bloom_shared_matches(&slot->generation[i], index))
			equality = slot->generation[i].equality;
	if (OidIsValid(equality) &&
		bloom_shared_matches(&slot->generation[slot->active], index) &&
		slot->generation[slot->active].stages == BLOOM_AUTO)
	{
		timed_token = slot->generation[slot->active].token;
		INSTR_TIME_SET_CURRENT(start);
	}
	LWLockRelease(&slot->mutex.lock);
	if (!OidIsValid(equality))
		return;

	bloom_key_init(&key, equality, value);
	LWLockAcquire(&slot->mutex.lock, LW_EXCLUSIVE);
	for (int i = 0; i < 2; i++)
	{
		LsmBloomGeneration *generation = &slot->generation[i];

		if (!bloom_shared_matches(generation, index) ||
			equality != generation->equality)
			continue;
		for (int stage = 0; stage < generation->stages; stage++)
		{
			LsmBloom	filter = bloom_generation_filter(generation, stage);

			LsmBloomAdd(&filter, key.bytes, key.len);
		}
	}
	if (timed_token && slot->generation[slot->active].token == timed_token)
		slot->generation[slot->active].controller.window.write_ns += bloom_elapsed_ns(start);
	LWLockRelease(&slot->mutex.lock);
	bloom_key_release(&key, value);
}

static bool
bloom_shared_reject(IndexScanDesc scan, ScanKey skey, LsmBloomSample *sample)
{
	Relation	index = scan->indexRelation;
	LsmSharedBloom *slot = bloom_shared_slot(index);
	LsmBloomGeneration *generation;
	LsmBloomKey key;
	bool		rejected = false;

	/* Resolve any external text value before taking the registry lock. */
	bloom_key_init(&key, skey->sk_func.fn_oid, skey->sk_argument);
	LWLockAcquire(&slot->mutex.lock, LW_SHARED);
	generation = &slot->generation[slot->active];
	if (bloom_shared_matches(generation, index) && generation->user == GetUserId() &&
		generation->equality == skey->sk_func.fn_oid &&
		(generation->equality != F_TEXTEQ || generation->collation == skey->sk_collation))
	{
		uint64		probes = pg_atomic_fetch_add_u64(&generation->tested, 1);
		int			first = 0;
		int			end = generation->stages;

		if (generation->stages == BLOOM_AUTO)
		{
			uint32		window = probes / BLOOM_SAMPLE_INTERVAL;
			uint32		offset = hash_bytes_uint32(window ^ (uint32) generation->token) %
				BLOOM_SAMPLE_INTERVAL;

			if (probes % BLOOM_SAMPLE_INTERVAL == offset)
			{
				sample->token = generation->token;
				for (int i = 0; i < 3; i++)
				{
					LsmBloom	filter = bloom_generation_filter(generation, i);
					instr_time	start;

					INSTR_TIME_SET_CURRENT(start);
					sample->pass[i] = LsmBloomMayContain(&filter, key.bytes, key.len);
					sample->ns[i] = bloom_elapsed_ns(start);
				}
				end = 0;		/* Samples always take the exact path. */
			}
			else if (generation->controller.mode == LSM_BLOOM_DUAL)
				first = 1;
			else
				end = generation->controller.mode == LSM_BLOOM_SINGLE ? 1 : 0;
		}

		for (int i = first; i < end; i++)
		{
			LsmBloom	filter = bloom_generation_filter(generation, i);

			if (!LsmBloomMayContain(&filter, key.bytes, key.len))
			{
				pg_atomic_fetch_add_u64(&generation->rejected[i - first], 1);
				rejected = true;
				break;
			}
		}
	}
	LWLockRelease(&slot->mutex.lock);
	bloom_key_release(&key, skey->sk_argument);
	return rejected;
}

static void
bloom_update_mode(LsmBloomController *controller, uint64 probes)
{
	LsmBloomWindow *window = &controller->window;
	double		samples = window->samples;
	double		misses = window->samples - window->hits;
	LsmBloomCosts observation;
	double		costs[3];
	double		single[3];
	double		overhead;
	LsmBloomMode best = LSM_BLOOM_OFF;

	observation.hit_rate = window->hits / samples;
	observation.first_false_positive = misses ? window->false_positives[1] / misses : 0;
	observation.both_false_positive = misses ? window->false_positives[2] / misses : 0;
	observation.exact_cost = window->exact_ns / samples;
	observation.first_cost = window->ns[1] / samples;
	observation.second_cost = window->ns[2] / samples;
	if (LsmBloomEstimateCosts(&observation, costs))
	{
		observation.first_false_positive = misses ? window->false_positives[0] / misses : 0;
		observation.both_false_positive = 0;
		observation.first_cost = window->ns[0] / samples;
		if (LsmBloomEstimateCosts(&observation, single))
			costs[LSM_BLOOM_SINGLE] = single[LSM_BLOOM_SINGLE];

		/* Price both the current maintenance load and initial build. */
		overhead = window->write_ns /
			(double) Max(probes - controller->probes_at_update, 1) +
			controller->rebuild_ns / (double) BLOOM_REBUILD_PROBES;
		costs[LSM_BLOOM_SINGLE] += overhead;
		costs[LSM_BLOOM_DUAL] += overhead;
		for (LsmBloomMode mode = LSM_BLOOM_SINGLE; mode <= LSM_BLOOM_DUAL; mode++)
			if (costs[mode] < costs[best])
				best = mode;

		if (controller->samples > BLOOM_SAMPLE_WINDOW &&
			(observation.hit_rate > controller->last_hit_rate + 0.20 ||
			 observation.hit_rate < controller->last_hit_rate - 0.20))
			controller->streak = 0;
		controller->last_hit_rate = observation.hit_rate;
		if (best != controller->mode && costs[best] < 0.90 * costs[controller->mode])
		{
			if (best != controller->candidate)
			{
				controller->candidate = best;
				controller->streak = 0;
			}
			if (++controller->streak >= 2)
			{
				controller->mode = best;
				controller->streak = 0;
			}
		}
		else
			controller->streak = 0;
	}
	controller->probes_at_update = probes;
	memset(window, 0, sizeof(*window));
}

void
LsmBloomRecordSample(IndexScanDesc scan, const LsmBloomSample *sample,
					 bool found, uint64 exact_ns)
{
	Relation	index = scan->indexRelation;
	LsmSharedBloom *slot = bloom_shared_slot(index);
	LsmBloomGeneration *generation;

	LWLockAcquire(&slot->mutex.lock, LW_EXCLUSIVE);
	generation = &slot->generation[slot->active];
	if (generation->token == sample->token && bloom_shared_matches(generation, index))
	{
		LsmBloomController *controller = &generation->controller;
		LsmBloomWindow *window = &controller->window;

		window->samples++;
		controller->samples++;
		window->exact_ns += exact_ns;
		for (int i = 0; i < 3; i++)
			window->ns[i] += sample->ns[i];
		if (found)
			window->hits++;
		else
		{
			bool		joint = sample->pass[1] && sample->pass[2];

			window->false_positives[0] += sample->pass[0];
			window->false_positives[1] += sample->pass[1];
			window->false_positives[2] += joint;
			controller->misses++;
			controller->joint_false_positives += joint;
		}
		if (window->samples >= BLOOM_SAMPLE_WINDOW)
			bloom_update_mode(controller, pg_atomic_read_u64(&generation->tested));
	}
	LWLockRelease(&slot->mutex.lock);
}

static void
bloom_scan_index(Relation heap, Relation index, LsmBloomCoverage *built)
{
	IndexScanDesc scan = index_beginscan(heap, index, SnapshotAny, 0, 0);
	bool		first = true;

	scan->xs_want_itup = true;
	index_rescan(scan, NULL, 0, NULL, 0);
	while (index_getnext_tid(scan, ForwardScanDirection))
	{
		bool		isnull;
		Datum		value = index_getattr(scan->xs_itup, 1, scan->xs_itupdesc, &isnull);

		CHECK_FOR_INTERRUPTS();
		if (!isnull)
			(void) bloom_check_value(built, value, true);
		if (first)
		{
			first = false;
			INJECTION_POINT("lsm-bloom-build-first-key");
		}
	}
	index_endscan(scan);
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
	MemoryContext context;
	LsmBloomCoverage *built;
	uint32		bytes;
	uint32		hashes;
	instr_time	start;

	if (lsm_shared_bloom)
		INSTR_TIME_SET_CURRENT(start);
	if (!XactReadOnly || IsSubTransaction() || RecoveryInProgress())
		ereport(ERROR,
				(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
				 errmsg("Bloom preparation requires a top-level read-only transaction on the primary")));
	if (stages < 0 || stages > (lsm_shared_bloom ? BLOOM_AUTO : 2) ||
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

	/* Give both candidates the same total bit budget. */
	if (lsm_shared_bloom)
		bytes = Max(4U, bytes & ~3U);
	else
		bytes &= ~1U;
	if (stages == 2 || stages == BLOOM_AUTO)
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
	{
		bool		half = stages == BLOOM_AUTO && i > 0;
		uint32		filter_bytes = half ? bytes / 2 : bytes;

		LsmBloomInit(&built->filter[i], MemoryContextAlloc(context, filter_bytes),
					 filter_bytes, half ? (hashes + 1) / 2 : hashes, bloom_seed(i));
	}

	if (!callback_registered)
	{
		RegisterXactCallback(bloom_xact_end, NULL);
		callback_registered = true;
	}
	if (lsm_shared_bloom)
	{
		LsmSharedBloom *slot = bloom_shared_slot(index);
		bool		published;

		LockRelationOid(heapid, AccessShareLock);
		building_token = bloom_shared_begin(slot, built);
		building_slot = slot;
		UnlockRelationOid(heapid, ShareLock);
		bloom_scan_index(heap, index, built);
		published = bloom_shared_finish(slot, building_token, built, &start);
		building_slot = NULL;
		if (published)
			shared_stats_index = indexid;
		MemoryContextDelete(context);
		index_close(index, AccessShareLock);
		table_close(heap, AccessShareLock);
		PG_RETURN_INT64(published ? (int64) bytes * (stages == BLOOM_AUTO ? 2 : stages) : 0);
	}
	bloom_scan_index(heap, index, built);
	index_close(index, NoLock);
	table_close(heap, NoLock);
	coverage = built;
	PG_RETURN_INT64((int64) bytes * stages);
}

bool
LsmBloomRejectScan(IndexScanDesc scan, LsmBloomSample *sample)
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
		return bloom_shared_reject(scan, key, sample);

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
		LsmBloomController controller = {0};

		if (index == NULL)
			PG_RETURN_NULL();
		if (index->rd_rel->relkind == RELKIND_INDEX)
		{
			LsmSharedBloom *slot = bloom_shared_slot(index);
			LsmBloomGeneration *generation;

			LWLockAcquire(&slot->mutex.lock, LW_SHARED);
			generation = &slot->generation[slot->active];
			if (bloom_shared_matches(generation, index) &&
				generation->user == GetUserId())
			{
				stages = generation->stages;
				tested = pg_atomic_read_u64(&generation->tested);
				for (int i = 0; i < 2; i++)
					rejected[i] = pg_atomic_read_u64(&generation->rejected[i]);
				controller = generation->controller;
			}
			LWLockRelease(&slot->mutex.lock);
		}
		relation_close(index, AccessShareLock);
		if (stages == 0)
			PG_RETURN_NULL();
		if (stages == BLOOM_AUTO)
			PG_RETURN_TEXT_P(cstring_to_text(psprintf("mode=3 selected=%d tested=" UINT64_FORMAT
													 " samples=" UINT64_FORMAT
													 " misses=" UINT64_FORMAT
													 " joint_false_positives=" UINT64_FORMAT,
													 controller.mode, tested, controller.samples,
													 controller.misses, controller.joint_false_positives)));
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
