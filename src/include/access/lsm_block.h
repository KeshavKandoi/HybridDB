/*-------------------------------------------------------------------------
 *
 * lsm_block.h
 *    Immutable sorted data blocks for LSM runs.
 *
 * IDENTIFICATION
 *    src/include/access/lsm_block.h
 *
 *-------------------------------------------------------------------------
 */
#ifndef LSM_BLOCK_H
#define LSM_BLOCK_H

#define LSM_BLOCK_HEADER_BYTES 20

/* A builder owns an arbitrary byte buffer no larger than BLCKSZ. */
typedef struct LsmBlockBuilder
{
	char	   *bytes;
	uint32		size;
	uint32		count;
	uint32		data_start;
	uint64		last_key;
	bool		sealed;
} LsmBlockBuilder;

/* The backing bytes must remain immutable and pinned while using the view. */
typedef struct LsmBlockView
{
	const char *bytes;
	uint32		size;
	uint32		count;
} LsmBlockView;

typedef enum LsmBlockAppendResult
{
	LSM_BLOCK_APPENDED,
	LSM_BLOCK_FULL,
	LSM_BLOCK_OUT_OF_ORDER,
	LSM_BLOCK_SEALED
} LsmBlockAppendResult;

extern bool LsmBlockBegin(LsmBlockBuilder *builder, void *bytes, uint32 size);
extern bool LsmBlockResume(LsmBlockBuilder *builder, void *bytes, uint32 size);
extern LsmBlockAppendResult LsmBlockAppend(LsmBlockBuilder *builder,
										  uint64 key, const void *data,
										  uint32 length);
extern void LsmBlockSeal(LsmBlockBuilder *builder);
extern void LsmBlockRefreshChecksum(void *buffer, uint32 size);
extern bool LsmBlockOpen(LsmBlockView *view, const void *bytes, uint32 size);
/* Returns view->count when there is no key at or above the target. */
extern uint32 LsmBlockLowerBound(const LsmBlockView *view, uint64 key);
/* Returns NULL for an invalid ordinal. */
extern const void *LsmBlockRecord(const LsmBlockView *view, uint32 ordinal,
								 uint64 *key, uint32 *length);

#endif
