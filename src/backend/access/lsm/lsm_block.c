/*-------------------------------------------------------------------------
 *
 * lsm_block.c
 *    Checksummed data blocks for sorted LSM runs.
 *
 * Directory entries grow from the header toward the end of the block.
 * Records grow from the end toward the header.  Each directory entry
 * contains the key and the start offset of its record.  The preceding
 * entry's offset (or the end of the block) supplies the record's end.
 * All format fields use big-endian byte order and support unaligned I/O.
 *
 * IDENTIFICATION
 *    src/backend/access/lsm/lsm_block.c
 *
 *-------------------------------------------------------------------------
 */
#include "postgres.h"

#include "access/lsm_block.h"
#include "port/pg_bswap.h"
#include "port/pg_crc32c.h"

/* Header order: magic, version, length, entry count, CRC-32C. */
#define LSM_BLOCK_MAGIC 0x4C534D42U	/* LSMB */
#define LSM_BLOCK_VERSION 1
#define LSM_BLOCK_CRC_OFFSET 16
#define LSM_BLOCK_HEADER_SIZE 20
#define LSM_BLOCK_ENTRY_SIZE 12

static inline uint32
lsm_read_uint32(const char *bytes)
{
	uint32		value;

	memcpy(&value, bytes, sizeof(value));
	return pg_ntoh32(value);
}

static inline uint64
lsm_read_uint64(const char *bytes)
{
	uint64		value;

	memcpy(&value, bytes, sizeof(value));
	return pg_ntoh64(value);
}

static inline void
lsm_write_uint32(char *bytes, uint32 value)
{
	value = pg_hton32(value);
	memcpy(bytes, &value, sizeof(value));
}

static inline void
lsm_write_uint64(char *bytes, uint64 value)
{
	value = pg_hton64(value);
	memcpy(bytes, &value, sizeof(value));
}

static inline const char *
lsm_block_entry(const char *bytes, uint32 ordinal)
{
	return bytes + LSM_BLOCK_HEADER_SIZE + ordinal * LSM_BLOCK_ENTRY_SIZE;
}

static pg_crc32c
lsm_block_crc(const char *bytes, uint32 size)
{
	pg_crc32c	crc;

	INIT_CRC32C(crc);
	COMP_CRC32C(crc, bytes, LSM_BLOCK_CRC_OFFSET);
	COMP_CRC32C(crc, bytes + LSM_BLOCK_HEADER_SIZE,
				size - LSM_BLOCK_HEADER_SIZE);
	FIN_CRC32C(crc);
	return crc;
}

bool
LsmBlockBegin(LsmBlockBuilder *builder, void *bytes, uint32 size)
{
	if (size < LSM_BLOCK_HEADER_SIZE || size > BLCKSZ)
		return false;

	*builder = (LsmBlockBuilder) {
		.bytes = bytes,
		.size = size,
		.data_start = size,
	};
	return true;
}

/* Continue a sealed block in a private image, leaving its records intact. */
bool
LsmBlockResume(LsmBlockBuilder *builder, void *bytes, uint32 size)
{
	LsmBlockView view;
	const char *last;

	if (!LsmBlockOpen(&view, bytes, size))
		return false;
	LsmBlockBegin(builder, bytes, size);
	if (view.count == 0)
		return true;

	last = lsm_block_entry(view.bytes, view.count - 1);
	builder->count = view.count;
	builder->last_key = lsm_read_uint64(last);
	builder->data_start = lsm_read_uint32(last + sizeof(uint64));
	return true;
}

LsmBlockAppendResult
LsmBlockAppend(LsmBlockBuilder *builder, uint64 key, const void *data, uint32 length)
{
	uint32		directory_end;
	uint32		free_bytes;
	char	   *entry;

	if (builder->sealed)
		return LSM_BLOCK_SEALED;
	if (builder->count > 0 && key <= builder->last_key)
		return LSM_BLOCK_OUT_OF_ORDER;

	directory_end = LSM_BLOCK_HEADER_SIZE + builder->count * LSM_BLOCK_ENTRY_SIZE;
	free_bytes = builder->data_start - directory_end;
	if (free_bytes < LSM_BLOCK_ENTRY_SIZE || length > free_bytes - LSM_BLOCK_ENTRY_SIZE)
		return LSM_BLOCK_FULL;

	builder->data_start -= length;
	if (length != 0)
		memcpy(builder->bytes + builder->data_start, data, length);
	entry = builder->bytes + directory_end;
	lsm_write_uint64(entry, key);
	lsm_write_uint32(entry + sizeof(uint64), builder->data_start);
	builder->last_key = key;
	builder->count++;
	return LSM_BLOCK_APPENDED;
}

void
LsmBlockSeal(LsmBlockBuilder *builder)
{
	char	   *bytes = builder->bytes;
	uint32		directory_end = LSM_BLOCK_HEADER_SIZE +
		builder->count * LSM_BLOCK_ENTRY_SIZE;

	if (builder->sealed)
		return;

	lsm_write_uint32(bytes, LSM_BLOCK_MAGIC);
	lsm_write_uint32(bytes + 4, LSM_BLOCK_VERSION);
	lsm_write_uint32(bytes + 8, builder->size);
	lsm_write_uint32(bytes + 12, builder->count);
	memset(bytes + directory_end, 0, builder->data_start - directory_end);
	lsm_write_uint32(bytes + LSM_BLOCK_CRC_OFFSET, lsm_block_crc(bytes, builder->size));
	builder->sealed = true;
}

/* Refresh the checksum after a fixed-size edit to a validated block. */
void
LsmBlockRefreshChecksum(void *buffer, uint32 size)
{
	char *bytes = buffer;

	lsm_write_uint32(bytes + LSM_BLOCK_CRC_OFFSET, lsm_block_crc(bytes, size));
}

bool
LsmBlockOpen(LsmBlockView *view, const void *buffer, uint32 size)
{
	const char *bytes = buffer;
	uint32		count;
	uint32		directory_end;
	uint32		previous_offset = size;
	uint64		previous_key = 0;

	*view = (LsmBlockView) {0};
	if (size < LSM_BLOCK_HEADER_SIZE || size > BLCKSZ ||
		lsm_read_uint32(bytes) != LSM_BLOCK_MAGIC ||
		lsm_read_uint32(bytes + 4) != LSM_BLOCK_VERSION ||
		lsm_read_uint32(bytes + 8) != size)
		return false;

	count = lsm_read_uint32(bytes + 12);
	if (count > (size - LSM_BLOCK_HEADER_SIZE) / LSM_BLOCK_ENTRY_SIZE ||
		!EQ_CRC32C(lsm_read_uint32(bytes + LSM_BLOCK_CRC_OFFSET),
				   lsm_block_crc(bytes, size)))
		return false;

	directory_end = LSM_BLOCK_HEADER_SIZE + count * LSM_BLOCK_ENTRY_SIZE;
	for (uint32 i = 0; i < count; i++)
	{
		const char *entry = lsm_block_entry(bytes, i);
		uint64		key = lsm_read_uint64(entry);
		uint32		offset = lsm_read_uint32(entry + sizeof(uint64));

		if ((i > 0 && key <= previous_key) ||
			offset < directory_end || offset > previous_offset)
			return false;
		previous_key = key;
		previous_offset = offset;
	}

	*view = (LsmBlockView) {
		.bytes = bytes,
		.size = size,
		.count = count,
	};
	return true;
}

uint32
LsmBlockLowerBound(const LsmBlockView *view, uint64 key)
{
	uint32		low = 0;
	uint32		high = view->count;

	while (low < high)
	{
		uint32		mid = low + (high - low) / 2;

		if (lsm_read_uint64(lsm_block_entry(view->bytes, mid)) < key)
			low = mid + 1;
		else
			high = mid;
	}

	return low;
}

const void *
LsmBlockRecord(const LsmBlockView *view, uint32 ordinal, uint64 *key, uint32 *length)
{
	const char *entry;
	uint32		start;
	uint32		end;

	if (ordinal >= view->count)
		return NULL;

	entry = lsm_block_entry(view->bytes, ordinal);
	start = lsm_read_uint32(entry + sizeof(uint64));
	end = ordinal == 0 ? view->size :
		lsm_read_uint32(entry - LSM_BLOCK_ENTRY_SIZE + sizeof(uint64));
	*key = lsm_read_uint64(entry);
	*length = end - start;
	return view->bytes + start;
}
