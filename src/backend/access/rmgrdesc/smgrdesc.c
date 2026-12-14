/*-------------------------------------------------------------------------
 *
 * smgrdesc.c
 *	  rmgr descriptor routines for catalog/storage.c
 *
 * Portions Copyright (c) 1996-2024, PostgreSQL Global Development Group
 * Portions Copyright (c) 1994, Regents of the University of California
 *
 *
 * IDENTIFICATION
 *	  src/backend/access/rmgrdesc/smgrdesc.c
 *
 *-------------------------------------------------------------------------
 */
#include "postgres.h"

#include "catalog/storage_xlog.h"


void
smgr_desc(StringInfo buf, XLogReaderState *record)
{
	char	   *rec = XLogRecGetData(record);
	uint8		info = XLogRecGetInfo(record) & ~XLR_INFO_MASK;

	if (info == XLOG_SMGR_CREATE)
	{
		xl_smgr_create *xlrec = (xl_smgr_create *) rec;
		char	   *path = relpathperm(xlrec->rlocator, xlrec->forkNum);

		appendStringInfoString(buf, path);
		pfree(path);
	}
	else if (info == XLOG_SMGR_REWRITE_RESERVE || info == XLOG_SMGR_REWRITE_ABANDON ||
			 info == XLOG_SMGR_REWRITE_RECLAIM || info == XLOG_SMGR_REWRITE_RECLAIM_PROVEN ||
			 info == XLOG_SMGR_REWRITE_RETIRE)
	{
		RewriteOwnership ownership;

		if (XLogRecGetDataLen(record) != sizeof(ownership) +
			(info == XLOG_SMGR_REWRITE_RECLAIM_PROVEN ? sizeof(uint32) : 0))
			return;
		memcpy(&ownership, rec, sizeof(ownership));
		appendStringInfo(buf, "relation %u replacement %u/%u/%u generation " UINT64_FORMAT,
						 ownership.relation, ownership.replacement.spcOid,
						 ownership.replacement.dbOid, ownership.replacement.relNumber,
						 ownership.replacement_generation);
	}
	else if (info == XLOG_SMGR_TRUNCATE)
	{
		xl_smgr_truncate *xlrec = (xl_smgr_truncate *) rec;
		char	   *path = relpathperm(xlrec->rlocator, MAIN_FORKNUM);

		appendStringInfo(buf, "%s to %u blocks flags %d", path,
						 xlrec->blkno, xlrec->flags);
		pfree(path);
	}
}

const char *
smgr_identify(uint8 info)
{
	const char *id = NULL;

	switch (info & ~XLR_INFO_MASK)
	{
		case XLOG_SMGR_CREATE:
			id = "CREATE";
			break;
		case XLOG_SMGR_REWRITE_RESERVE:
			id = "REWRITE_RESERVE";
			break;
		case XLOG_SMGR_REWRITE_ABANDON:
			id = "REWRITE_ABANDON";
			break;
		case XLOG_SMGR_REWRITE_RECLAIM:
			id = "REWRITE_RECLAIM";
			break;
		case XLOG_SMGR_REWRITE_RECLAIM_PROVEN:
			id = "REWRITE_RECLAIM_PROVEN";
			break;
		case XLOG_SMGR_REWRITE_RETIRE:
			id = "REWRITE_RETIRE";
			break;
		case XLOG_SMGR_TRUNCATE:
			id = "TRUNCATE";
			break;
	}

	return id;
}
