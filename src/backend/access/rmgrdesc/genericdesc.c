/*-------------------------------------------------------------------------
 *
 * genericdesc.c
 *	  rmgr descriptor routines for access/transam/generic_xlog.c
 *
 *
 * Portions Copyright (c) 1996-2024, PostgreSQL Global Development Group
 * Portions Copyright (c) 1994, Regents of the University of California
 *
 * src/backend/access/rmgrdesc/genericdesc.c
 *
 *-------------------------------------------------------------------------
 */
#include "postgres.h"

#include "access/generic_xlog.h"
#include "lib/stringinfo.h"

/*
 * Description of generic xlog record: write page regions that this record
 * overrides.
 */
void
generic_desc(StringInfo buf, XLogReaderState *record)
{
	Pointer		ptr = XLogRecGetData(record),
				end = ptr + XLogRecGetDataLen(record);

	if ((XLogRecGetInfo(record) & ~XLR_INFO_MASK) == XLOG_GENERIC_LOGICAL_TID)
	{
		uint64		key;

		if (XLogRecGetDataLen(record) == sizeof(key))
		{
			memcpy(&key, ptr, sizeof(key));
			appendStringInfo(buf, "logical_tid " UINT64_FORMAT, key);
		}
		return;
	}

	while (ptr < end)
	{
		OffsetNumber offset,
					length;

		memcpy(&offset, ptr, sizeof(offset));
		ptr += sizeof(offset);
		memcpy(&length, ptr, sizeof(length));
		ptr += sizeof(length);
		ptr += length;

		if (ptr < end)
			appendStringInfo(buf, "offset %u, length %u; ", offset, length);
		else
			appendStringInfo(buf, "offset %u, length %u", offset, length);
	}
}

const char *
generic_identify(uint8 info)
{
	if ((info & ~XLR_INFO_MASK) == XLOG_GENERIC_LOGICAL_TID)
		return "LogicalTID";
	return "Generic";
}
