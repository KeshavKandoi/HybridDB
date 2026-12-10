/*-------------------------------------------------------------------------
 *
 * lsm_memtable.h
 *    Interface for a bounded, relocatable LSM MemTable.
 *
 * IDENTIFICATION
 *    src/include/access/lsm_memtable.h
 *
 *-------------------------------------------------------------------------
 */
#ifndef LSM_MEMTABLE_H
#define LSM_MEMTABLE_H

typedef struct LsmMemTable LsmMemTable;
typedef struct LsmMemTableEntry LsmMemTableEntry;

typedef enum LsmMemTableInsertResult
{
	LSM_MEMTABLE_INSERTED,
	LSM_MEMTABLE_DUPLICATE_KEY,
	LSM_MEMTABLE_FULL,
	LSM_MEMTABLE_FROZEN
} LsmMemTableInsertResult;

/*
 * The caller owns the MAXALIGNed arena and its lifetime.  For an active
 * table, the caller must hold an exclusive lock for insert and freeze, and
 * at least a shared lock for lookup and iteration.  A frozen table may be
 * read without a lock after synchronized publication, but it must remain
 * pinned.  No operation moves or removes an entry.
 *
 * Keys identify storage records, not application values.  The record bytes
 * are owned by the table after insertion and may contain arbitrary binary
 * data.  A nonempty input record must not overlap the arena.
 */
extern LsmMemTable *LsmMemTableInit(void *arena, Size capacity, uint64 seed);
extern void LsmMemTableFreeze(LsmMemTable *table);
extern LsmMemTableInsertResult LsmMemTableInsert(LsmMemTable *table,
												uint64 key, const void *data,
												uint32 length);
extern const LsmMemTableEntry *LsmMemTableLookup(const LsmMemTable *table,
												uint64 key);
extern const LsmMemTableEntry *LsmMemTableLowerBound(const LsmMemTable *table,
													uint64 key);
extern const LsmMemTableEntry *LsmMemTableNext(const LsmMemTable *table,
											  const LsmMemTableEntry *entry);
extern const void *LsmMemTableEntryData(const LsmMemTableEntry *entry,
									   uint64 *key, uint32 *length);

#endif
