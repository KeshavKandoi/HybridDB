/*-------------------------------------------------------------------------
 *
 * storage.c
 *	  code to create and destroy physical storage for relations
 *
 * Portions Copyright (c) 1996-2024, PostgreSQL Global Development Group
 * Portions Copyright (c) 1994, Regents of the University of California
 *
 *
 * IDENTIFICATION
 *	  src/backend/catalog/storage.c
 *
 * NOTES
 *	  Some of this code used to be in storage/smgr/smgr.c, and the
 *	  function names still reflect that.
 *
 *-------------------------------------------------------------------------
 */

#include "postgres.h"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include "access/relation.h"
#include "access/transam.h"
#include "access/twophase.h"
#include "access/visibilitymap.h"
#include "access/xact.h"
#include "access/xlog.h"
#include "access/xloginsert.h"
#include "access/xlogutils.h"
#include "catalog/pg_tablespace_d.h"
#include "catalog/storage.h"
#include "catalog/storage_xlog.h"
#include "funcapi.h"
#include "miscadmin.h"
#include "storage/bulk_write.h"
#include "storage/freespace.h"
#include "storage/fd.h"
#include "storage/lmgr.h"
#include "storage/md.h"
#include "port/pg_crc32c.h"
#include "utils/injection_point.h"
#include "storage/proc.h"
#include "storage/procarray.h"
#include "storage/smgr.h"
#include "utils/builtins.h"
#include "utils/hsearch.h"
#include "utils/memutils.h"
#include "utils/rel.h"
#include "utils/relfilenumbermap.h"
#include "utils/xid8.h"

#define REWRITE_OWNERSHIP_DIR "pg_lsm"
#define REWRITE_HISTORY_DIR "pg_lsm_history"

static char *
rewrite_ownership_path(RelFileLocator locator)
{
	return psprintf(REWRITE_OWNERSHIP_DIR "/%u.%u.%u",
					locator.spcOid, locator.dbOid, locator.relNumber);
}

/*
 * Even an incomplete record reserves the name. Contents are needed only
 * to authorize future reconciliation, never to permit locator reuse.
 */
bool
RelationRewriteLocatorReserved(RelFileLocator locator)
{
	char	   *path = rewrite_ownership_path(locator);
	struct stat st;

	if (lstat(path, &st) == 0)
	{
		pfree(path);
		return true;
	}
	if (errno != ENOENT)
		ereport(ERROR,
				(errcode_for_file_access(),
				 errmsg("could not inspect rewrite ownership file \"%s\": %m", path)));
	pfree(path);
	return false;
}

/*
 * Recovery may encounter a reservation already copied by a physical backup,
 * including a prefix of a file copied while it was being written.
 */
static void
write_rewrite_record(const char *directory, const RewriteOwnership *record,
					 bool redo, const char *suffix)
{
	char		path[MAXPGPATH];
	int			fd;

	snprintf(path, sizeof(path), "%s/%u.%u.%u%s", directory,
			 record->replacement.spcOid, record->replacement.dbOid,
			 record->replacement.relNumber, suffix);

	if (MakePGDirectory(directory) < 0 && errno != EEXIST)
		ereport(ERROR,
				(errcode_for_file_access(),
				 errmsg("could not create directory \"%s\": %m", directory)));
	fsync_fname(".", true);

	fd = OpenTransientFile(path, O_RDWR | O_CREAT | PG_BINARY |
						  (redo ? 0 : O_EXCL));
	if (fd < 0)
		ereport(ERROR,
				(errcode_for_file_access(),
				 errmsg("could not open rewrite ownership file \"%s\": %m", path)));
	if (redo)
	{
		char		existing[sizeof(*record) + 1];
		ssize_t		nread = pg_pread(fd, existing, sizeof(existing), 0);

		if (nread < 0)
			ereport(ERROR,
					(errcode_for_file_access(),
					 errmsg("could not read rewrite ownership file \"%s\": %m", path)));
		if ((Size) nread > sizeof(*record) || memcmp(existing, record, nread) != 0)
			ereport(ERROR,
					(errcode(ERRCODE_DATA_CORRUPTED),
					 errmsg("conflicting rewrite ownership file \"%s\"", path)));
	}
	errno = 0;
	if (pg_pwrite(fd, record, sizeof(*record), 0) != sizeof(*record))
	{
		if (errno == 0)
			errno = ENOSPC;
		ereport(ERROR,
				(errcode_for_file_access(),
				 errmsg("could not write rewrite ownership file \"%s\": %m", path)));
	}
	if (pg_fsync(fd) != 0)
		ereport(ERROR,
				(errcode_for_file_access(),
				 errmsg("could not sync rewrite ownership file \"%s\": %m", path)));
	if (CloseTransientFile(fd) != 0)
		ereport(ERROR,
				(errcode_for_file_access(),
				 errmsg("could not close rewrite ownership file \"%s\": %m", path)));
	fsync_fname(directory, true);
}

static void
write_rewrite_ownership(const RewriteOwnership *record, bool redo, const char *suffix)
{
	write_rewrite_record(REWRITE_OWNERSHIP_DIR, record, redo, suffix);
}

typedef enum RewriteRecordState
{
	REWRITE_RECORD_MISSING,
	REWRITE_RECORD_INVALID,
	REWRITE_RECORD_VALID
} RewriteRecordState;

static RewriteRecordState
read_rewrite_file(const char *directory, RelFileLocator locator, const char *suffix,
					RewriteOwnership *record)
{
	char		path[MAXPGPATH];
	pg_crc32c	crc;
	ssize_t		nread;
	char		data[sizeof(*record) + 1];
	int			fd;

	snprintf(path, sizeof(path), "%s/%u.%u.%u%s", directory,
			 locator.spcOid, locator.dbOid, locator.relNumber, suffix);
	fd = OpenTransientFile(path, O_RDONLY | PG_BINARY);
	if (fd < 0)
	{
		if (errno == ENOENT)
			return REWRITE_RECORD_MISSING;
		ereport(ERROR,
				(errcode_for_file_access(),
				 errmsg("could not open rewrite ownership file \"%s\": %m", path)));
	}

	nread = pg_pread(fd, data, sizeof(data), 0);
	if (nread < 0)
		ereport(ERROR,
				(errcode_for_file_access(),
				 errmsg("could not read rewrite ownership file \"%s\": %m", path)));
	if (CloseTransientFile(fd) != 0)
		ereport(ERROR,
				(errcode_for_file_access(),
				 errmsg("could not close rewrite ownership file \"%s\": %m", path)));
	if (nread != sizeof(*record))
		return REWRITE_RECORD_INVALID;
	memcpy(record, data, sizeof(*record));
	if (record->version != REWRITE_OWNERSHIP_VERSION ||
		!RelFileLocatorEquals(record->replacement, locator))
		return REWRITE_RECORD_INVALID;

	INIT_CRC32C(crc);
	COMP_CRC32C(crc, record, offsetof(RewriteOwnership, crc));
	FIN_CRC32C(crc);
	if (!EQ_CRC32C(crc, record->crc))
		return REWRITE_RECORD_INVALID;

	return REWRITE_RECORD_VALID;
}

static RewriteRecordState
read_rewrite_record(RelFileLocator locator, const char *suffix, RewriteOwnership *record)
{
	return read_rewrite_file(REWRITE_OWNERSHIP_DIR, locator, suffix, record);
}

/*
 * Encode the complete persisted identity. An XID, generation or checksum
 * alone could alias. Include exact bytes, and still validate the record on
 * read. These names are deliberately outside the allocator's locator key.
 */
#define REWRITE_HISTORY_SUFFIX_SIZE (2 * sizeof(RewriteOwnership) + 32)

static void
rewrite_history_suffix(const RewriteOwnership *ownership, const char *event,
					   char suffix[REWRITE_HISTORY_SUFFIX_SIZE])
{
	static const char hex[] = "0123456789abcdef";
	const unsigned char *bytes = (const unsigned char *) ownership;
	char	   *out = suffix;

	memcpy(out, ".owner-", 7);
	out += 7;
	for (Size i = 0; i < sizeof(*ownership); i++)
	{
		*out++ = hex[bytes[i] >> 4];
		*out++ = hex[bytes[i] & 15];
	}
	strlcpy(out, event, REWRITE_HISTORY_SUFFIX_SIZE - (out - suffix));
}

static void
write_rewrite_history(const RewriteOwnership *ownership, const char *event)
{
	char		suffix[REWRITE_HISTORY_SUFFIX_SIZE];

	rewrite_history_suffix(ownership, event, suffix);
	write_rewrite_record(REWRITE_HISTORY_DIR, ownership, true, suffix);
}

static bool
rewrite_history_matches(const RewriteOwnership *ownership, const char *event)
{
	char		suffix[REWRITE_HISTORY_SUFFIX_SIZE];
	RewriteOwnership stored;

	rewrite_history_suffix(ownership, event, suffix);
	return read_rewrite_file(REWRITE_HISTORY_DIR, ownership->replacement, suffix, &stored) ==
		REWRITE_RECORD_VALID && memcmp(&stored, ownership, sizeof(stored)) == 0;
}

/*
 * Metadata from a proven retired owner may be archived during replay
 * without replacing another owner's locator sidecars. Destructive redo
 * must continue to match the locator reservation itself.
 */
static bool
rewrite_replay_is_historical(const RewriteOwnership *ownership)
{
	RewriteOwnership current;

	return RecoveryInProgress() &&
		read_rewrite_record(ownership->replacement, "", &current) == REWRITE_RECORD_VALID &&
		memcmp(&current, ownership, sizeof(current)) != 0 &&
		rewrite_history_matches(ownership, ".retired") &&
		rewrite_history_matches(&current, ".reserved");
}

static bool
rewrite_creator_matches(const RewriteOwnership *record, FullTransactionId next,
						TransactionId xid, int nchildren, const TransactionId *children)
{
	TransactionId creator;

	creator = XidFromFullTransactionId(record->creator);
	if (creator != xid)
	{
		int			child;

		for (child = 0; child < nchildren; child++)
			if (children[child] == creator)
				break;
		if (child == nchildren)
			return false;
	}
	if (!FullTransactionIdEquals(record->creator,
								 FullTransactionIdFromAllowableAt(next, creator)))
		return false;
	return true;
}

static bool
read_rewrite_ownership(RelFileLocator locator, FullTransactionId next,
					   TransactionId xid, int nchildren,
					   const TransactionId *children, RewriteOwnership *record)
{
	return read_rewrite_record(locator, "", record) == REWRITE_RECORD_VALID &&
		rewrite_creator_matches(record, next, xid, nchildren, children);
}

/* Native completion records carry locators and the completing XID tree.
 * Look for an exact retired reservation when a backup copied another owner. */
static bool
read_historical_rewrite(RelFileLocator locator, FullTransactionId next,
						TransactionId xid, int nchildren,
						const TransactionId *children, RewriteOwnership *record)
{
	char		prefix[64];
	int			len;
	DIR		   *dir;
	struct dirent *entry;
	bool		found = false;
	RewriteOwnership current;

	if (!RecoveryInProgress() ||
		read_rewrite_record(locator, "", &current) != REWRITE_RECORD_VALID ||
		!rewrite_history_matches(&current, ".reserved"))
		return false;
	len = snprintf(prefix, sizeof(prefix), "%u.%u.%u", locator.spcOid,
				   locator.dbOid, locator.relNumber);
	dir = AllocateDir(REWRITE_HISTORY_DIR);
	if (dir == NULL && errno == ENOENT)
		return false;

	while ((entry = ReadDir(dir, REWRITE_HISTORY_DIR)) != NULL)
	{
		RewriteOwnership candidate;
		char		suffix[REWRITE_HISTORY_SUFFIX_SIZE];
		int			namelen = strlen(entry->d_name);

		if (namelen <= len + 8 || strncmp(entry->d_name, prefix, len) != 0 ||
			strncmp(entry->d_name + len, ".owner-", 7) != 0 ||
			strcmp(entry->d_name + namelen - 8, ".retired") != 0)
			continue;
		if (read_rewrite_file(REWRITE_HISTORY_DIR, locator, entry->d_name + len,
							  &candidate) != REWRITE_RECORD_VALID)
			elog(PANIC, "invalid retired rewrite ownership history");
		rewrite_history_suffix(&candidate, ".retired", suffix);
		if (strcmp(entry->d_name + len, suffix) != 0)
			elog(PANIC, "inconsistent retired rewrite ownership identity");
		if (!rewrite_creator_matches(&candidate, next, xid, nchildren, children) ||
			!rewrite_replay_is_historical(&candidate))
			continue;

		if (found && memcmp(record, &candidate, sizeof(candidate)) != 0)
			elog(PANIC, "ambiguous retired rewrite ownership history");
		*record = candidate;
		found = true;
	}
	FreeDir(dir);
	return found;
}

/*
 * Startup-only state for a historical owner actually encountered in WAL.
 * A copied sidecar cannot establish any of these physical transitions.
 */
typedef struct RewriteReplayIncarnation
{
	RelFileLocator locator;
	RewriteOwnership owner;
	bool		created;
	bool		deleted;
} RewriteReplayIncarnation;

static HTAB *rewrite_replay_incarnations;

static RewriteReplayIncarnation *
rewrite_replay_incarnation(RelFileLocator locator)
{
	if (rewrite_replay_incarnations == NULL)
		return NULL;
	return hash_search(rewrite_replay_incarnations, &locator, HASH_FIND, NULL);
}

static void
rewrite_replay_reserve(const RewriteOwnership *owner)
{
	RewriteReplayIncarnation *incarnation;
	bool		found;

	if (rewrite_replay_incarnations == NULL)
	{
		HASHCTL		ctl;

		ctl.keysize = sizeof(RelFileLocator);
		ctl.entrysize = sizeof(RewriteReplayIncarnation);
		ctl.hcxt = TopMemoryContext;
		rewrite_replay_incarnations = hash_create("historical rewrite redo", 16,
												 &ctl, HASH_ELEM | HASH_BLOBS | HASH_CONTEXT);
	}

	incarnation = hash_search(rewrite_replay_incarnations, &owner->replacement,
							  HASH_ENTER, &found);
	if (found && memcmp(&incarnation->owner, owner, sizeof(*owner)) == 0)
		return;
	incarnation->owner = *owner;
	incarnation->created = false;
	incarnation->deleted = false;
}

static void
rewrite_replay_create(RelFileLocator locator)
{
	RewriteReplayIncarnation *incarnation = rewrite_replay_incarnation(locator);

	if (incarnation == NULL)
		return;
	if (incarnation->created)
		hash_search(rewrite_replay_incarnations, &locator, HASH_REMOVE, NULL);
	else
		incarnation->created = true;
}

void
RelationReplayRewriteDeletes(int nrels, const RelFileLocator *rels,
							 TransactionId xid, int nchildren,
							 const TransactionId *children)
{
	FullTransactionId next;

	if (rewrite_replay_incarnations == NULL)
		return;
	next = ReadNextFullTransactionId();
	for (int i = 0; i < nrels; i++)
	{
		RewriteReplayIncarnation *incarnation = rewrite_replay_incarnation(rels[i]);

		if (incarnation != NULL && incarnation->created &&
			rewrite_creator_matches(&incarnation->owner, next, xid, nchildren, children))
			incarnation->deleted = true;
	}
}

static bool
rewrite_locator_in_list(RelFileLocator locator, int nrels,
						const RelFileLocator *rels)
{
	for (int i = 0; i < nrels; i++)
		if (RelFileLocatorEquals(locator, rels[i]))
			return true;
	return false;
}

/* The abort list supplies candidates, and the commit list rules out rewrites
 * subsequently superseded or dropped in the same transaction. */
int
RelationGetRewritePublications(TransactionId xid, int nchildren,
							   const TransactionId *children,
							   int ncommit, const RelFileLocator *commitrels,
							   int nabort, const RelFileLocator *abortrels,
							   RewriteOwnership **records)
{
	FullTransactionId next;
	int			count = 0;

	*records = NULL;
	if (ncommit == 0 || nabort == 0)
		return 0;

	next = ReadNextFullTransactionId();
	for (int i = 0; i < nabort; i++)
	{
		RewriteOwnership record;

		if (!read_rewrite_ownership(abortrels[i], next, xid, nchildren,
									children, &record) ||
			!FullTransactionIdEquals(record.top_creator,
									 FullTransactionIdFromAllowableAt(next, xid)) ||
			!rewrite_locator_in_list(record.source, ncommit, commitrels) ||
			rewrite_locator_in_list(record.replacement, ncommit, commitrels))
			continue;

		if (*records == NULL)
			*records = palloc_array(RewriteOwnership, nabort);
		(*records)[count++] = record;
	}
	return count;
}

void
RelationRecordRewritePublications(int count, const char *records, XLogRecPtr lsn)
{
	if (count == 0)
		return;
	XLogFlush(lsn);
	for (int i = 0; i < count; i++)
	{
		RewriteOwnership record;

		/* Commit WAL can place the array at an unaligned offset. */
		memcpy(&record, records + i * sizeof(record), sizeof(record));
		if (!rewrite_replay_is_historical(&record))
		{
			RewriteOwnership current;

			if (read_rewrite_record(record.replacement, "", &current) == REWRITE_RECORD_VALID &&
				memcmp(&current, &record, sizeof(record)) != 0)
				elog(PANIC, "conflicting rewrite publication owner");
			write_rewrite_ownership(&record, true, ".published");
		}
		write_rewrite_history(&record, ".published");
	}
}

/*
 * Completion WAL lists physical files the transaction may drop. A commit
 * deletion proves obsolescence only for a replacement created by this same
 * transaction tree. A later DROP cannot change the original outcome.
 */
void
RelationRecordRewriteDeletes(int nrels, const RelFileLocator *rels,
							 TransactionId xid, int nchildren,
							 const TransactionId *children, XLogRecPtr lsn,
							 bool isCommit)
{
	FullTransactionId next = ReadNextFullTransactionId();
	bool		flushed = false;

	for (int i = 0; i < nrels; i++)
	{
		RewriteOwnership record;
		bool historical = false;
		const char *event = isCommit ? ".obsolete" : ".aborted";

		if (!read_rewrite_ownership(rels[i], next, xid, nchildren,
									children, &record))
		{
			historical = read_historical_rewrite(rels[i], next, xid, nchildren,
												 children, &record);
			if (!historical)
				continue;
		}

		if (isCommit &&
			!FullTransactionIdEquals(record.top_creator,
									 FullTransactionIdFromAllowableAt(next, xid)))
			continue;

		if (!flushed)
		{
			XLogFlush(lsn);
			flushed = true;
		}
		if (!historical)
			write_rewrite_ownership(&record, true, event);
		write_rewrite_history(&record, event);
	}
}

static bool
rewrite_marker_matches(const RewriteOwnership *ownership, const char *suffix)
{
	RewriteOwnership marker;

	return read_rewrite_record(ownership->replacement, suffix, &marker) ==
		REWRITE_RECORD_VALID && memcmp(&marker, ownership, sizeof(marker)) == 0;
}

/* These values are part of the reclamation WAL format. */
static const char *const rewrite_outcomes[] = {".aborted", ".obsolete", ".abandoned"};

/*
 * Return a one-based outcome code, or zero if evidence is missing or
 * conflicting. During replay a new-format record can supply a missing
 * outcome. The existing writer validates exact and partial copies.
 */
static uint32
rewrite_reclaim_evidence(const RewriteOwnership *ownership, uint32 replay_code)
{
	RewriteOwnership marker;
	uint32		code = 0;

	if (read_rewrite_record(ownership->replacement, ".published", &marker) !=
		REWRITE_RECORD_MISSING)
		return 0;

	for (int i = 0; i < lengthof(rewrite_outcomes); i++)
	{
		RewriteRecordState state;

		state = read_rewrite_record(ownership->replacement, rewrite_outcomes[i], &marker);
		if (state == REWRITE_RECORD_MISSING)
			continue;
		if (replay_code == i + 1)
			continue;
		if (state != REWRITE_RECORD_VALID || memcmp(&marker, ownership, sizeof(marker)) != 0 ||
			code != 0)
			return 0;
		code = i + 1;
	}
	if (replay_code != 0)
		return code == 0 ? replay_code : 0;
	return code;
}

/* Match only md's permanent fork names and canonical numbered segments. */
static bool
rewrite_segment_matches(const char *entry, const char *base)
{
	char	   *end;
	unsigned long segno;
	size_t		len = strlen(base);

	if (strncmp(entry, base, len) != 0)
		return false;
	if (entry[len] == '\0')
		return true;
	if (entry[len] != '.' || entry[len + 1] < '1' || entry[len + 1] > '9')
		return false;
	errno = 0;
	segno = strtoul(entry + len + 1, &end, 10);
	return *end == '\0' && errno == 0 && segno <= PG_UINT32_MAX;
}

/*
 * An earlier native transaction delete can have completed all physical
 * work. Accept that boundary only with no remaining fork or segment.
 * In particular, never sweep gaps belonging to a conflicting locator.
 */
static bool
rewrite_replay_storage_absent(RelFileLocator locator)
{
	char	   *dirpath = relpathperm(locator, MAIN_FORKNUM);
	char	   *forknames[MAX_FORKNUM + 1];
	DIR		   *dir;
	struct dirent *entry;
	bool		absent = true;

	*strrchr(dirpath, '/') = '\0';
	dir = AllocateDir(dirpath);
	if (dir == NULL && errno == ENOENT)
	{
		pfree(dirpath);
		return true;
	}

	for (ForkNumber fork = MAIN_FORKNUM; fork <= MAX_FORKNUM; fork++)
		forknames[fork] = relpathperm(locator, fork);
	while (absent && (entry = ReadDir(dir, dirpath)) != NULL)
	{
		for (ForkNumber fork = MAIN_FORKNUM; fork <= MAX_FORKNUM; fork++)
		{
			if (rewrite_segment_matches(entry->d_name,
										strrchr(forknames[fork], '/') + 1))
			{
				absent = false;
				break;
			}
		}
	}
	FreeDir(dir);
	for (ForkNumber fork = MAIN_FORKNUM; fork <= MAX_FORKNUM; fork++)
		pfree(forknames[fork]);
	if (absent)
		fsync_fname(dirpath, true);
	pfree(dirpath);
	return absent;
}

static void
rewrite_replay_historical_reclaim(const RewriteOwnership *owner, uint32 code)
{
	RewriteReplayIncarnation *incarnation = rewrite_replay_incarnation(owner->replacement);

	if (incarnation == NULL || !incarnation->deleted ||
		memcmp(&incarnation->owner, owner, sizeof(*owner)) != 0 ||
		!rewrite_replay_storage_absent(owner->replacement))
		elog(PANIC, "conflicting rewrite ownership file: historical storage deletion is unproven");

	if (code != 0)
		write_rewrite_history(owner, rewrite_outcomes[code - 1]);
	write_rewrite_history(owner, ".reclaimed");
}

static void
rewrite_finish_reclaim(const RewriteOwnership *ownership, bool redo)
{
	RelFileLocator locator = ownership->replacement;
	char	   *dirpath = relpathperm(locator, MAIN_FORKNUM);
	char	   *forknames[MAX_FORKNUM + 1];
	DIR		   *dir;
	struct dirent *entry;

	*strrchr(dirpath, '/') = '\0';
	for (ForkNumber fork = MAIN_FORKNUM; fork <= MAX_FORKNUM; fork++)
		forknames[fork] = relpathperm(locator, fork);

	if (redo)
		DropRelationFiles(&locator, 1, true);
	else
	{
		SMgrRelation smgr = smgropen(locator, INVALID_PROC_NUMBER);

		/* Use immediate rather than checkpoint-deferred md unlink. */
		smgrdounlinkall(&smgr, 1, true);
		smgrclose(smgr);
	}

	/*
	 * md stops at the first absent segment. An interrupted unlink can leave
	 * gaps, so sweep the exact fork names before recording completion.
	 */
	dir = AllocateDir(dirpath);
	if (dir != NULL || errno != ENOENT)
	{
		while ((entry = ReadDir(dir, dirpath)) != NULL)
		{
			for (ForkNumber fork = MAIN_FORKNUM; fork <= MAX_FORKNUM; fork++)
			{
				if (rewrite_segment_matches(entry->d_name,
											strrchr(forknames[fork], '/') + 1))
				{
					char	   *path = psprintf("%s/%s", dirpath, entry->d_name);
					const char *dot = strrchr(entry->d_name, '.');
					unsigned long segment = dot ? strtoul(dot + 1, NULL, 10) : 0;

					ForgetRelationSegmentSyncRequests(locator, fork, segment);
					if (unlink(path) != 0 && errno != ENOENT)
						ereport(ERROR,
								(errcode_for_file_access(),
								 errmsg("could not remove rewrite segment \"%s\": %m", path)));
					pfree(path);
					break;
				}
			}
		}
		FreeDir(dir);
		fsync_fname(dirpath, true);
	}
	for (ForkNumber fork = MAIN_FORKNUM; fork <= MAX_FORKNUM; fork++)
		pfree(forknames[fork]);
	pfree(dirpath);
	if (!redo)
		INJECTION_POINT("lsm-rewrite-after-reclaim-unlink");
	if (!rewrite_marker_matches(ownership, ".reclaimed"))
	{
		char	   *base = rewrite_ownership_path(locator);
		char	   *pending = psprintf("%s.reclaim-sync", base);
		char	   *completed = psprintf("%s.reclaimed", base);
		RewriteOwnership marker;

		if (read_rewrite_record(locator, ".reclaimed", &marker) != REWRITE_RECORD_MISSING)
			elog(ERROR, "conflicting rewrite completion marker for %s", base);
		if (unlink(pending) != 0 && errno != ENOENT)
			ereport(ERROR,
					(errcode_for_file_access(),
					 errmsg("could not remove temporary rewrite marker \"%s\": %m", pending)));
		write_rewrite_ownership(ownership, false, ".reclaim-sync");
		durable_rename(pending, completed, ERROR);
		pfree(completed);
		pfree(pending);
		pfree(base);
	}
}

/*
 * Diagnostic evidence only. Transaction and file state may change during
 * inspection, so none of these labels grants permission to remove storage.
 */
static const char *
rewrite_reservation_status(const RewriteOwnership *ownership)
{
	RewriteOwnership aborted;
	RewriteOwnership published;
	RewriteOwnership obsolete;
	RewriteOwnership abandoned;
	RewriteRecordState abort_state;
	RewriteRecordState publish_state;
	RewriteRecordState obsolete_state;
	RewriteRecordState abandoned_state;
	int			matches;
	TransactionId topxid = XidFromFullTransactionId(ownership->top_creator);
	FullTransactionId next;
	FullTransactionId oldest;
	const char *status = "unresolved";

	if (RecoveryInProgress())
		return "recovery";

	abort_state = read_rewrite_record(ownership->replacement, ".aborted", &aborted);
	publish_state = read_rewrite_record(ownership->replacement, ".published", &published);
	obsolete_state = read_rewrite_record(ownership->replacement, ".obsolete", &obsolete);
	abandoned_state = read_rewrite_record(ownership->replacement, ".abandoned", &abandoned);
	matches = (abort_state == REWRITE_RECORD_VALID) +
		(publish_state == REWRITE_RECORD_VALID) +
		(obsolete_state == REWRITE_RECORD_VALID) +
		(abandoned_state == REWRITE_RECORD_VALID);
	if (abort_state == REWRITE_RECORD_INVALID ||
		publish_state == REWRITE_RECORD_INVALID ||
		obsolete_state == REWRITE_RECORD_INVALID ||
		abandoned_state == REWRITE_RECORD_INVALID ||
		(abort_state == REWRITE_RECORD_VALID &&
		 memcmp(&aborted, ownership, sizeof(aborted)) != 0) ||
		(publish_state == REWRITE_RECORD_VALID &&
		 memcmp(&published, ownership, sizeof(published)) != 0) ||
		(obsolete_state == REWRITE_RECORD_VALID &&
		 memcmp(&obsolete, ownership, sizeof(obsolete)) != 0) ||
		(abandoned_state == REWRITE_RECORD_VALID &&
		 memcmp(&abandoned, ownership, sizeof(abandoned)) != 0) ||
		matches > 1)
		return "ambiguous";
	if (publish_state == REWRITE_RECORD_MISSING && matches == 1)
	{
		RewriteOwnership marker;
		RewriteRecordState intent;
		RewriteRecordState done;

		intent = read_rewrite_record(ownership->replacement, ".reclaiming", &marker);
		if (intent != REWRITE_RECORD_MISSING &&
			(intent != REWRITE_RECORD_VALID || memcmp(&marker, ownership, sizeof(marker)) != 0))
			return "ambiguous";
		done = read_rewrite_record(ownership->replacement, ".reclaimed", &marker);
		if (done != REWRITE_RECORD_MISSING &&
			(done != REWRITE_RECORD_VALID || intent != REWRITE_RECORD_VALID ||
			 memcmp(&marker, ownership, sizeof(marker)) != 0))
			return "ambiguous";
		if (done == REWRITE_RECORD_VALID)
		{
			RewriteRecordState retired;

			retired = read_rewrite_record(ownership->replacement, ".retired", &marker);
			if (retired == REWRITE_RECORD_MISSING)
				return "reclaimed";
			if (retired == REWRITE_RECORD_VALID &&
				memcmp(&marker, ownership, sizeof(marker)) == 0)
				return "retired";
			return "ambiguous";
		}
		if (intent == REWRITE_RECORD_VALID)
			return "reclaiming";
	}
	if (abort_state == REWRITE_RECORD_VALID)
		return "aborted";
	if (publish_state == REWRITE_RECORD_VALID)
		return "published";
	if (obsolete_state == REWRITE_RECORD_VALID)
		return "obsolete";
	if (abandoned_state == REWRITE_RECORD_VALID)
		return "abandoned";

	if (!TransactionIdIsNormal(topxid))
		return "ambiguous";
	if (TwoPhaseHasPreparedXid(ownership->top_creator, ownership->replacement.dbOid))
		return "prepared";

	LWLockAcquire(XactTruncationLock, LW_SHARED);
	next = ReadNextFullTransactionId();
	oldest = FullTransactionIdFromAllowableAt(next, TransamVariables->oldestClogXid);
	if (FullTransactionIdPrecedes(ownership->top_creator, next) &&
		!FullTransactionIdPrecedes(ownership->top_creator, oldest))
	{
		if (TransactionIdIsInProgress(topxid))
			status = "active";
		else if (TransactionIdDidCommit(topxid))
			status = "unresolved_committed";
		else if (TransactionIdDidAbort(topxid))
			status = "unresolved_aborted";
		else
			status = "unresolved_inactive";
	}
	LWLockRelease(XactTruncationLock);
	return status;
}

/*
 * This proof is deliberately limited to a surviving source relation. The
 * allocator continues to reserve the replacement even after reconciliation.
 */
Datum
lsm_rewrite_reconcile(PG_FUNCTION_ARGS)
{
	RelFileLocator locator;
	RewriteOwnership ownership;
	Relation	source;
	const char *status;
	FullTransactionId next;
	FullTransactionId oldest;
	TransactionId creator;
	bool		eligible;
	XLogRecPtr	lsn;

	if (!superuser())
		ereport(ERROR,
				(errcode(ERRCODE_INSUFFICIENT_PRIVILEGE),
				 errmsg("must be superuser to reconcile LSM rewrite reservations")));
	if (RecoveryInProgress() || XactReadOnly || IsInParallelMode())
		ereport(ERROR,
				(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
				 errmsg("LSM rewrite reconciliation requires a writable primary")));

	locator.spcOid = PG_GETARG_OID(0);
	locator.dbOid = MyDatabaseId;
	locator.relNumber = PG_GETARG_OID(1);
	if (read_rewrite_record(locator, "", &ownership) != REWRITE_RECORD_VALID ||
		ownership.source.dbOid != MyDatabaseId ||
		!OidIsValid(ownership.relation) ||
		!ConditionalLockRelationOid(ownership.relation, AccessExclusiveLock))
		PG_RETURN_BOOL(false);

	source = try_relation_open(ownership.relation, NoLock);
	if (source == NULL)
	{
		UnlockRelationOid(ownership.relation, AccessExclusiveLock);
		PG_RETURN_BOOL(false);
	}

	/*
	 * The exclusive relation lock excludes any active or prepared rewrite of
	 * the source. Recheck the sidecars, retained XID range and creator status
	 * because completing transactions may have changed them before the lock.
	 */
	status = rewrite_reservation_status(&ownership);
	creator = XidFromFullTransactionId(ownership.creator);
	eligible = (strcmp(status, "unresolved_inactive") == 0 ||
				strcmp(status, "unresolved_aborted") == 0) &&
		RelFileLocatorEquals(source->rd_locator, ownership.source) &&
		!RelFileLocatorEquals(source->rd_locator, locator) &&
		!OidIsValid(RelidByRelfilenumber(locator.spcOid, locator.relNumber));

	if (eligible)
	{
		LWLockAcquire(XactTruncationLock, LW_SHARED);
		next = ReadNextFullTransactionId();
		oldest = FullTransactionIdFromAllowableAt(next, TransamVariables->oldestClogXid);
		eligible = TransactionIdIsNormal(creator) &&
			!FullTransactionIdPrecedes(ownership.creator, ownership.top_creator) &&
			!FullTransactionIdPrecedes(ownership.top_creator, oldest) &&
			FullTransactionIdPrecedes(ownership.creator, next) &&
			!TransactionIdDidCommit(creator);
		LWLockRelease(XactTruncationLock);
	}

	if (eligible)
	{
		START_CRIT_SECTION();
		Assert(!(MyProc->delayChkptFlags & DELAY_CHKPT_START));
		MyProc->delayChkptFlags |= DELAY_CHKPT_START;
		XLogBeginInsert();
		XLogRegisterData((char *) &ownership, sizeof(ownership));
		lsn = XLogInsert(RM_SMGR_ID, XLOG_SMGR_REWRITE_ABANDON);
		XLogFlush(lsn);
		write_rewrite_ownership(&ownership, true, ".abandoned");
		MyProc->delayChkptFlags &= ~DELAY_CHKPT_START;
		END_CRIT_SECTION();
	}
	relation_close(source, AccessExclusiveLock);
	PG_RETURN_BOOL(eligible);
}

/*
 * Administrative reclamation retains the original reservation as a tombstone.
 * There is no locator reuse while earlier reserve WAL can still be replayed.
 */
Datum
lsm_rewrite_reclaim(PG_FUNCTION_ARGS)
{
	RelFileLocator locator;
	RewriteOwnership ownership;
	const char *status;
	FullTransactionId next;
	TransactionId xid;
	bool		active;
	bool		eligible;
	uint32		code;

	if (!superuser())
		ereport(ERROR,
				(errcode(ERRCODE_INSUFFICIENT_PRIVILEGE),
				 errmsg("must be superuser to reclaim LSM rewrite storage")));
	if (RecoveryInProgress() || XactReadOnly || IsInParallelMode())
		ereport(ERROR,
				(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
				 errmsg("LSM rewrite reclamation requires a writable primary")));

	locator.spcOid = PG_GETARG_OID(0);
	locator.dbOid = MyDatabaseId;
	locator.relNumber = PG_GETARG_OID(1);

	/*
	 * The connected database protects its directory from DROP DATABASE.
	 * Restrict cleanup to pg_default until cross-tablespace DDL is interlocked.
	 */
	if (locator.spcOid != DEFAULTTABLESPACE_OID ||
		read_rewrite_record(locator, "", &ownership) != REWRITE_RECORD_VALID ||
		ownership.source.dbOid != MyDatabaseId ||
		!OidIsValid(ownership.relation) ||
		!ConditionalLockRelationOid(ownership.relation, AccessExclusiveLock))
		PG_RETURN_BOOL(false);

	status = rewrite_reservation_status(&ownership);
	xid = XidFromFullTransactionId(ownership.top_creator);
	next = ReadNextFullTransactionId();
	active = TransactionIdIsNormal(xid) &&
		TransactionIdPrecedes(xid, XidFromFullTransactionId(next)) &&
		FullTransactionIdEquals(ownership.top_creator,
								 FullTransactionIdFromAllowableAt(next, xid)) &&
		TransactionIdIsInProgress(xid);
	eligible = TransactionIdIsNormal(xid) &&
		FullTransactionIdPrecedes(ownership.top_creator, next) && !active &&
		!TwoPhaseHasPreparedXid(ownership.top_creator, MyDatabaseId) &&
		(strcmp(status, "aborted") == 0 || strcmp(status, "obsolete") == 0 ||
		 strcmp(status, "abandoned") == 0 || strcmp(status, "reclaiming") == 0) &&
		!OidIsValid(RelidByRelfilenumber(locator.spcOid, locator.relNumber));

	code = eligible ? rewrite_reclaim_evidence(&ownership, 0) : 0;
	eligible = code != 0;
	if (eligible)
	{
		XLogRecPtr	lsn;

		START_CRIT_SECTION();
		Assert(!(MyProc->delayChkptFlags & DELAY_CHKPT_START));
		MyProc->delayChkptFlags |= DELAY_CHKPT_START;
		XLogBeginInsert();
		XLogRegisterData((char *) &ownership, sizeof(ownership));
		XLogRegisterData((char *) &code, sizeof(code));
		lsn = XLogInsert(RM_SMGR_ID, XLOG_SMGR_REWRITE_RECLAIM_PROVEN);
		XLogFlush(lsn);
		write_rewrite_ownership(&ownership, true, ".reclaiming");
		END_CRIT_SECTION();

		PG_TRY();
		{
			INJECTION_POINT("lsm-rewrite-before-reclaim-unlink");
			rewrite_finish_reclaim(&ownership, false);
		}
		PG_FINALLY();
		{
			/* On error the durable intent still allows an explicit retry. */
			MyProc->delayChkptFlags &= ~DELAY_CHKPT_START;
		}
		PG_END_TRY();
	}
	UnlockRelationOid(ownership.relation, AccessExclusiveLock);
	PG_RETURN_BOOL(eligible);
}

/*
 * Record retirement of this exact owner. The locator remains reserved
 * until redo and physical backup can distinguish successive owners.
 */
Datum
lsm_rewrite_retire(PG_FUNCTION_ARGS)
{
	RelFileLocator locator;
	RewriteOwnership ownership;
	bool		eligible;

	if (!superuser())
		ereport(ERROR,
				(errcode(ERRCODE_INSUFFICIENT_PRIVILEGE),
				 errmsg("must be superuser to retire LSM rewrite ownership")));
	if (RecoveryInProgress() || XactReadOnly || IsInParallelMode())
		ereport(ERROR,
				(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
				 errmsg("LSM rewrite retirement requires a writable primary")));

	locator.spcOid = PG_GETARG_OID(0);
	locator.dbOid = MyDatabaseId;
	locator.relNumber = PG_GETARG_OID(1);
	if (locator.spcOid != DEFAULTTABLESPACE_OID ||
		read_rewrite_record(locator, "", &ownership) != REWRITE_RECORD_VALID ||
		ownership.source.dbOid != MyDatabaseId ||
		!OidIsValid(ownership.relation) ||
		!ConditionalLockRelationOid(ownership.relation, AccessExclusiveLock))
		PG_RETURN_BOOL(false);

	eligible = strcmp(rewrite_reservation_status(&ownership), "reclaimed") == 0 &&
		!OidIsValid(RelidByRelfilenumber(locator.spcOid, locator.relNumber));
	if (eligible)
	{
		XLogRecPtr	lsn;

		START_CRIT_SECTION();
		Assert(!(MyProc->delayChkptFlags & DELAY_CHKPT_START));
		MyProc->delayChkptFlags |= DELAY_CHKPT_START;
		XLogBeginInsert();
		XLogRegisterData((char *) &ownership, sizeof(ownership));
		lsn = XLogInsert(RM_SMGR_ID, XLOG_SMGR_REWRITE_RETIRE);
		XLogFlush(lsn);
		write_rewrite_ownership(&ownership, true, ".retired");
		write_rewrite_history(&ownership, ".retired");
		MyProc->delayChkptFlags &= ~DELAY_CHKPT_START;
		END_CRIT_SECTION();
	}
	UnlockRelationOid(ownership.relation, AccessExclusiveLock);
	PG_RETURN_BOOL(eligible);
}

Datum
lsm_rewrite_reservations(PG_FUNCTION_ARGS)
{
	ReturnSetInfo *rsinfo = (ReturnSetInfo *) fcinfo->resultinfo;
	DIR		   *dir;
	struct dirent *entry;

	if (!superuser())
		ereport(ERROR,
				(errcode(ERRCODE_INSUFFICIENT_PRIVILEGE),
				 errmsg("must be superuser to inspect LSM rewrite reservations")));

	InitMaterializedSRF(fcinfo, MAT_SRF_USE_EXPECTED_DESC | MAT_SRF_BLESS);
	dir = AllocateDir(REWRITE_OWNERSHIP_DIR);
	if (dir == NULL && errno == ENOENT)
		return (Datum) 0;

	while ((entry = ReadDir(dir, REWRITE_OWNERSHIP_DIR)) != NULL)
	{
		RelFileLocator locator;
		RewriteOwnership ownership;
		RewriteRecordState state;
		char	   *canonical;
		Datum		values[5];
		bool		nulls[5] = {false};
		unsigned int spc;
		unsigned int db;
		unsigned int number;
		char		trailing;

		CHECK_FOR_INTERRUPTS();
		if (sscanf(entry->d_name, "%u.%u.%u%c", &spc, &db, &number, &trailing) != 3 ||
			db != MyDatabaseId)
			continue;
		locator.spcOid = spc;
		locator.dbOid = db;
		locator.relNumber = number;
		canonical = rewrite_ownership_path(locator);
		if (strcmp(strrchr(canonical, '/') + 1, entry->d_name) != 0)
		{
			pfree(canonical);
			continue;
		}
		pfree(canonical);

		state = read_rewrite_record(locator, "", &ownership);
		if (state == REWRITE_RECORD_MISSING)
			continue;
		values[0] = ObjectIdGetDatum(locator.spcOid);
		values[1] = ObjectIdGetDatum(locator.relNumber);
		values[2] = values[3] = (Datum) 0;
		if (state == REWRITE_RECORD_VALID)
		{
			values[2] = ObjectIdGetDatum(ownership.relation);
			values[3] = FullTransactionIdGetDatum(ownership.creator);
			values[4] = CStringGetTextDatum(rewrite_reservation_status(&ownership));
		}
		else
		{
			nulls[2] = nulls[3] = true;
			values[4] = CStringGetTextDatum("ambiguous");
		}
		tuplestore_putvalues(rsinfo->setResult, rsinfo->setDesc, values, nulls);
		pfree(DatumGetPointer(values[4]));
#ifndef USE_FLOAT8_BYVAL
		if (!nulls[3])
			pfree(DatumGetPointer(values[3]));
#endif
	}
	FreeDir(dir);
	return (Datum) 0;
}

/* GUC variables */
int			wal_skip_threshold = 2048;	/* in kilobytes */

/*
 * We keep a list of all relations (represented as RelFileLocator values)
 * that have been created or deleted in the current transaction.  When
 * a relation is created, we create the physical file immediately, but
 * remember it so that we can delete the file again if the current
 * transaction is aborted.  Conversely, a deletion request is NOT
 * executed immediately, but is just entered in the list.  When and if
 * the transaction commits, we can delete the physical file.
 *
 * To handle subtransactions, every entry is marked with its transaction
 * nesting level.  At subtransaction commit, we reassign the subtransaction's
 * entries to the parent nesting level.  At subtransaction abort, we can
 * immediately execute the abort-time actions for all entries of the current
 * nesting level.
 *
 * NOTE: the list is kept in TopMemoryContext to be sure it won't disappear
 * unbetimes.  It'd probably be OK to keep it in TopTransactionContext,
 * but I'm being paranoid.
 */

typedef struct PendingRelDelete
{
	RelFileLocator rlocator;	/* relation that may need to be deleted */
	ProcNumber	procNumber;		/* INVALID_PROC_NUMBER if not a temp rel */
	bool		atCommit;		/* T=delete at commit; F=delete at abort */
	int			nestLevel;		/* xact nesting level of request */
	struct PendingRelDelete *next;	/* linked-list link */
} PendingRelDelete;

typedef struct PendingRelSync
{
	RelFileLocator rlocator;
	bool		is_truncated;	/* Has the file experienced truncation? */
} PendingRelSync;

static PendingRelDelete *pendingDeletes = NULL; /* head of linked list */
static HTAB *pendingSyncHash = NULL;


static PendingRelDelete *
allocate_abort_delete(MemoryContext context, RelFileLocator locator,
					  ProcNumber procNumber)
{
	PendingRelDelete *pending = MemoryContextAlloc(context, sizeof(*pending));

	pending->rlocator = locator;
	pending->procNumber = procNumber;
	pending->atCommit = false;
	pending->nestLevel = GetCurrentTransactionNestLevel();
	return pending;
}

void
RelationReserveRewrite(Relation relation, RelFileLocator replacement,
					   uint64 previous_generation)
{
	RewriteOwnership record;
	PendingRelDelete *pending;

	INJECTION_POINT("lsm-rewrite-before-ownership");
	MemSet(&record, 0, sizeof(record));
	record.version = REWRITE_OWNERSHIP_VERSION;
	record.relation = RelationGetRelid(relation);
	record.source = relation->rd_locator;
	record.replacement = replacement;
	record.source_generation = previous_generation;
	record.replacement_generation = previous_generation + 1;
	record.creator = GetCurrentFullTransactionId();
	record.top_creator = GetTopFullTransactionId();
	INIT_CRC32C(record.crc);
	COMP_CRC32C(record.crc, &record, offsetof(RewriteOwnership, crc));
	FIN_CRC32C(record.crc);

	/* Allocate before writing ownership, then enroll before creating storage. */
	pending = allocate_abort_delete(TopTransactionContext, replacement,
									INVALID_PROC_NUMBER);
	write_rewrite_ownership(&record, false, "");
	write_rewrite_history(&record, ".reserved");
	pending->next = pendingDeletes;
	pendingDeletes = pending;
	XLogBeginInsert();
	XLogRegisterData((char *) &record, sizeof(record));
	XLogInsert(RM_SMGR_ID, XLOG_SMGR_REWRITE_RESERVE);
	INJECTION_POINT("lsm-rewrite-after-ownership");
}

/*
 * AddPendingSync
 *		Queue an at-commit fsync.
 */
static void
AddPendingSync(const RelFileLocator *rlocator)
{
	PendingRelSync *pending;
	bool		found;

	/* create the hash if not yet */
	if (!pendingSyncHash)
	{
		HASHCTL		ctl;

		ctl.keysize = sizeof(RelFileLocator);
		ctl.entrysize = sizeof(PendingRelSync);
		ctl.hcxt = TopTransactionContext;
		pendingSyncHash = hash_create("pending sync hash", 16, &ctl,
									  HASH_ELEM | HASH_BLOBS | HASH_CONTEXT);
	}

	pending = hash_search(pendingSyncHash, rlocator, HASH_ENTER, &found);
	Assert(!found);
	pending->is_truncated = false;
}

/*
 * RelationCreateStorage
 *		Create physical storage for a relation.
 *
 * Create the underlying disk file storage for the relation. This only
 * creates the main fork; additional forks are created lazily by the
 * modules that need them.
 *
 * This function is transactional. The creation is WAL-logged, and if the
 * transaction aborts later on, the storage will be destroyed.  A caller
 * that does not want the storage to be destroyed in case of an abort may
 * pass register_delete = false.
 */
SMgrRelation
RelationCreateStorage(RelFileLocator rlocator, char relpersistence,
					  bool register_delete)
{
	SMgrRelation srel;
	ProcNumber	procNumber;
	bool		needs_wal;

	Assert(!IsInParallelMode());	/* couldn't update pendingSyncHash */

	switch (relpersistence)
	{
		case RELPERSISTENCE_TEMP:
			procNumber = ProcNumberForTempRelations();
			needs_wal = false;
			break;
		case RELPERSISTENCE_UNLOGGED:
			procNumber = INVALID_PROC_NUMBER;
			needs_wal = false;
			break;
		case RELPERSISTENCE_PERMANENT:
			procNumber = INVALID_PROC_NUMBER;
			needs_wal = true;
			break;
		default:
			elog(ERROR, "invalid relpersistence: %c", relpersistence);
			return NULL;		/* placate compiler */
	}

	srel = smgropen(rlocator, procNumber);
	smgrcreate(srel, MAIN_FORKNUM, false);

	if (needs_wal)
		log_smgrcreate(&srel->smgr_rlocator.locator, MAIN_FORKNUM);

	/*
	 * Add the relation to the list of stuff to delete at abort, if we are
	 * asked to do so.
	 */
	/* RelationReserveRewrite enrolls the replacement immediately before creation. */
	if (register_delete &&
		!(pendingDeletes != NULL &&
		  !pendingDeletes->atCommit &&
		  pendingDeletes->nestLevel == GetCurrentTransactionNestLevel() &&
		  pendingDeletes->procNumber == procNumber &&
		  RelFileLocatorEquals(pendingDeletes->rlocator, rlocator)))
	{
		PendingRelDelete *pending;

		pending = allocate_abort_delete(TopMemoryContext, rlocator, procNumber);
		pending->next = pendingDeletes;
		pendingDeletes = pending;
	}

	if (relpersistence == RELPERSISTENCE_PERMANENT && !XLogIsNeeded())
	{
		Assert(procNumber == INVALID_PROC_NUMBER);
		AddPendingSync(&rlocator);
	}

	return srel;
}

/*
 * Perform XLogInsert of an XLOG_SMGR_CREATE record to WAL.
 */
void
log_smgrcreate(const RelFileLocator *rlocator, ForkNumber forkNum)
{
	xl_smgr_create xlrec;

	/*
	 * Make an XLOG entry reporting the file creation.
	 */
	xlrec.rlocator = *rlocator;
	xlrec.forkNum = forkNum;

	XLogBeginInsert();
	XLogRegisterData((char *) &xlrec, sizeof(xlrec));
	XLogInsert(RM_SMGR_ID, XLOG_SMGR_CREATE | XLR_SPECIAL_REL_UPDATE);
}

/*
 * RelationDropStorage
 *		Schedule unlinking of physical storage at transaction commit.
 */
void
RelationDropStorage(Relation rel)
{
	PendingRelDelete *pending;

	/* Add the relation to the list of stuff to delete at commit */
	pending = (PendingRelDelete *)
		MemoryContextAlloc(TopMemoryContext, sizeof(PendingRelDelete));
	pending->rlocator = rel->rd_locator;
	pending->procNumber = rel->rd_backend;
	pending->atCommit = true;	/* delete if commit */
	pending->nestLevel = GetCurrentTransactionNestLevel();
	pending->next = pendingDeletes;
	pendingDeletes = pending;

	/*
	 * NOTE: if the relation was created in this transaction, it will now be
	 * present in the pending-delete list twice, once with atCommit true and
	 * once with atCommit false.  Hence, it will be physically deleted at end
	 * of xact in either case (and the other entry will be ignored by
	 * smgrDoPendingDeletes, so no error will occur).  We could instead remove
	 * the existing list entry and delete the physical file immediately, but
	 * for now I'll keep the logic simple.
	 */

	RelationCloseSmgr(rel);
}

/*
 * RelationPreserveStorage
 *		Mark a relation as not to be deleted after all.
 *
 * We need this function because relation mapping changes are committed
 * separately from commit of the whole transaction, so it's still possible
 * for the transaction to abort after the mapping update is done.
 * When a new physical relation is installed in the map, it would be
 * scheduled for delete-on-abort, so we'd delete it, and be in trouble.
 * The relation mapper fixes this by telling us to not delete such relations
 * after all as part of its commit.
 *
 * We also use this to reuse an old build of an index during ALTER TABLE, this
 * time removing the delete-at-commit entry.
 *
 * No-op if the relation is not among those scheduled for deletion.
 */
void
RelationPreserveStorage(RelFileLocator rlocator, bool atCommit)
{
	PendingRelDelete *pending;
	PendingRelDelete *prev;
	PendingRelDelete *next;

	prev = NULL;
	for (pending = pendingDeletes; pending != NULL; pending = next)
	{
		next = pending->next;
		if (RelFileLocatorEquals(rlocator, pending->rlocator)
			&& pending->atCommit == atCommit)
		{
			/* unlink and delete list entry */
			if (prev)
				prev->next = next;
			else
				pendingDeletes = next;
			pfree(pending);
			/* prev does not change */
		}
		else
		{
			/* unrelated entry, don't touch it */
			prev = pending;
		}
	}
}

/*
 * RelationTruncate
 *		Physically truncate a relation to the specified number of blocks.
 *
 * This includes getting rid of any buffers for the blocks that are to be
 * dropped.
 */
void
RelationTruncate(Relation rel, BlockNumber nblocks)
{
	bool		fsm;
	bool		vm;
	bool		need_fsm_vacuum = false;
	ForkNumber	forks[MAX_FORKNUM];
	BlockNumber old_blocks[MAX_FORKNUM];
	BlockNumber blocks[MAX_FORKNUM];
	int			nforks = 0;
	SMgrRelation reln;

	/*
	 * Make sure smgr_targblock etc aren't pointing somewhere past new end.
	 * (Note: don't rely on this reln pointer below this loop.)
	 */
	reln = RelationGetSmgr(rel);
	reln->smgr_targblock = InvalidBlockNumber;
	for (int i = 0; i <= MAX_FORKNUM; ++i)
		reln->smgr_cached_nblocks[i] = InvalidBlockNumber;

	/* Prepare for truncation of MAIN fork of the relation */
	forks[nforks] = MAIN_FORKNUM;
	old_blocks[nforks] = smgrnblocks(reln, MAIN_FORKNUM);
	blocks[nforks] = nblocks;
	nforks++;

	/* Prepare for truncation of the FSM if it exists */
	fsm = smgrexists(RelationGetSmgr(rel), FSM_FORKNUM);
	if (fsm)
	{
		blocks[nforks] = FreeSpaceMapPrepareTruncateRel(rel, nblocks);
		if (BlockNumberIsValid(blocks[nforks]))
		{
			forks[nforks] = FSM_FORKNUM;
			old_blocks[nforks] = smgrnblocks(reln, FSM_FORKNUM);
			nforks++;
			need_fsm_vacuum = true;
		}
	}

	/* Prepare for truncation of the visibility map too if it exists */
	vm = smgrexists(RelationGetSmgr(rel), VISIBILITYMAP_FORKNUM);
	if (vm)
	{
		blocks[nforks] = visibilitymap_prepare_truncate(rel, nblocks);
		if (BlockNumberIsValid(blocks[nforks]))
		{
			forks[nforks] = VISIBILITYMAP_FORKNUM;
			old_blocks[nforks] = smgrnblocks(reln, VISIBILITYMAP_FORKNUM);
			nforks++;
		}
	}

	if (nblocks == 0 && smgrexists(reln, BTREE_PENDING_FORKNUM))
	{
		forks[nforks] = BTREE_PENDING_FORKNUM;
		old_blocks[nforks] = smgrnblocks(reln, BTREE_PENDING_FORKNUM);
		blocks[nforks++] = 0;
	}

	RelationPreTruncate(rel);

	/*
	 * The code which follows can interact with concurrent checkpoints in two
	 * separate ways.
	 *
	 * First, the truncation operation might drop buffers that the checkpoint
	 * otherwise would have flushed. If it does, then it's essential that the
	 * files actually get truncated on disk before the checkpoint record is
	 * written. Otherwise, if reply begins from that checkpoint, the
	 * to-be-truncated blocks might still exist on disk but have older
	 * contents than expected, which can cause replay to fail. It's OK for the
	 * blocks to not exist on disk at all, but not for them to have the wrong
	 * contents. For this reason, we need to set DELAY_CHKPT_COMPLETE while
	 * this code executes.
	 *
	 * Second, the call to smgrtruncate() below will in turn call
	 * RegisterSyncRequest(). We need the sync request created by that call to
	 * be processed before the checkpoint completes. CheckPointGuts() will
	 * call ProcessSyncRequests(), but if we register our sync request after
	 * that happens, then the WAL record for the truncation could end up
	 * preceding the checkpoint record, while the actual sync doesn't happen
	 * until the next checkpoint. To prevent that, we need to set
	 * DELAY_CHKPT_START here. That way, if the XLOG_SMGR_TRUNCATE precedes
	 * the redo pointer of a concurrent checkpoint, we're guaranteed that the
	 * corresponding sync request will be processed before the checkpoint
	 * completes.
	 */
	Assert((MyProc->delayChkptFlags & (DELAY_CHKPT_START | DELAY_CHKPT_COMPLETE)) == 0);
	MyProc->delayChkptFlags |= DELAY_CHKPT_START | DELAY_CHKPT_COMPLETE;

	/*
	 * We WAL-log the truncation first and then truncate in a critical
	 * section. Truncation drops buffers, even if dirty, and then truncates
	 * disk files. All of that work needs to complete before the lock is
	 * released, or else old versions of pages on disk that are missing recent
	 * changes would become accessible again.  We'll try the whole operation
	 * again in crash recovery if we panic, but even then we can't give up
	 * because we don't want standbys' relation sizes to diverge and break
	 * replay or visibility invariants downstream.  The critical section also
	 * suppresses interrupts.
	 *
	 * (See also pg_visibilitymap.c if changing this code.)
	 */
	START_CRIT_SECTION();

	if (RelationNeedsWAL(rel))
	{
		/*
		 * Make an XLOG entry reporting the file truncation.
		 */
		XLogRecPtr	lsn;
		xl_smgr_truncate xlrec;

		xlrec.blkno = nblocks;
		xlrec.rlocator = rel->rd_locator;
		xlrec.flags = SMGR_TRUNCATE_ALL;
		if (nblocks == 0)
			xlrec.flags |= SMGR_TRUNCATE_BTP;

		XLogBeginInsert();
		XLogRegisterData((char *) &xlrec, sizeof(xlrec));

		lsn = XLogInsert(RM_SMGR_ID,
						 XLOG_SMGR_TRUNCATE | XLR_SPECIAL_REL_UPDATE);

		/*
		 * Flush, because otherwise the truncation of the main relation might
		 * hit the disk before the WAL record, and the truncation of the FSM
		 * or visibility map. If we crashed during that window, we'd be left
		 * with a truncated heap, but the FSM or visibility map would still
		 * contain entries for the non-existent heap pages, and standbys would
		 * also never replay the truncation.
		 */
		XLogFlush(lsn);
	}

	/*
	 * This will first remove any buffers from the buffer pool that should no
	 * longer exist after truncation is complete, and then truncate the
	 * corresponding files on disk.
	 */
	smgrtruncate2(RelationGetSmgr(rel), forks, nforks, old_blocks, blocks);

	END_CRIT_SECTION();

	/* We've done all the critical work, so checkpoints are OK now. */
	MyProc->delayChkptFlags &= ~(DELAY_CHKPT_START | DELAY_CHKPT_COMPLETE);

	/*
	 * Update upper-level FSM pages to account for the truncation. This is
	 * important because the just-truncated pages were likely marked as
	 * all-free, and would be preferentially selected.
	 *
	 * NB: There's no point in delaying checkpoints until this is done.
	 * Because the FSM is not WAL-logged, we have to be prepared for the
	 * possibility of corruption after a crash anyway.
	 */
	if (need_fsm_vacuum)
		FreeSpaceMapVacuumRange(rel, nblocks, InvalidBlockNumber);
}

/*
 * RelationPreTruncate
 *		Perform AM-independent work before a physical truncation.
 *
 * If an access method's relation_nontransactional_truncate does not call
 * RelationTruncate(), it must call this before decreasing the table size.
 */
void
RelationPreTruncate(Relation rel)
{
	PendingRelSync *pending;

	if (!pendingSyncHash)
		return;

	pending = hash_search(pendingSyncHash,
						  &(RelationGetSmgr(rel)->smgr_rlocator.locator),
						  HASH_FIND, NULL);
	if (pending)
		pending->is_truncated = true;
}

/*
 * Copy a fork's data, block by block.
 *
 * Note that this requires that there is no dirty data in shared buffers. If
 * it's possible that there are, callers need to flush those using
 * e.g. FlushRelationBuffers(rel).
 *
 * Also note that this is frequently called via locutions such as
 *		RelationCopyStorage(RelationGetSmgr(rel), ...);
 * That's safe only because we perform only smgr and WAL operations here.
 * If we invoked anything else, a relcache flush could cause our SMgrRelation
 * argument to become a dangling pointer.
 */
void
RelationCopyStorage(SMgrRelation src, SMgrRelation dst,
					ForkNumber forkNum, char relpersistence)
{
	bool		use_wal;
	bool		copying_initfork;
	BlockNumber nblocks;
	BlockNumber blkno;
	BulkWriteState *bulkstate;

	/*
	 * The init fork for an unlogged relation in many respects has to be
	 * treated the same as normal relation, changes need to be WAL logged and
	 * it needs to be synced to disk.
	 */
	copying_initfork = relpersistence == RELPERSISTENCE_UNLOGGED &&
		forkNum == INIT_FORKNUM;

	/*
	 * We need to log the copied data in WAL iff WAL archiving/streaming is
	 * enabled AND it's a permanent relation.  This gives the same answer as
	 * "RelationNeedsWAL(rel) || copying_initfork", because we know the
	 * current operation created new relation storage.
	 */
	use_wal = XLogIsNeeded() &&
		(relpersistence == RELPERSISTENCE_PERMANENT || copying_initfork);

	bulkstate = smgr_bulk_start_smgr(dst, forkNum, use_wal);

	nblocks = smgrnblocks(src, forkNum);

	for (blkno = 0; blkno < nblocks; blkno++)
	{
		BulkWriteBuffer buf;

		/* If we got a cancel signal during the copy of the data, quit */
		CHECK_FOR_INTERRUPTS();

		buf = smgr_bulk_get_buf(bulkstate);
		smgrread(src, forkNum, blkno, (Page) buf);

		if (!PageIsVerifiedExtended((Page) buf, blkno,
									PIV_LOG_WARNING | PIV_REPORT_STAT))
		{
			/*
			 * For paranoia's sake, capture the file path before invoking the
			 * ereport machinery.  This guards against the possibility of a
			 * relcache flush caused by, e.g., an errcontext callback.
			 * (errcontext callbacks shouldn't be risking any such thing, but
			 * people have been known to forget that rule.)
			 */
			char	   *relpath = relpathbackend(src->smgr_rlocator.locator,
												 src->smgr_rlocator.backend,
												 forkNum);

			ereport(ERROR,
					(errcode(ERRCODE_DATA_CORRUPTED),
					 errmsg("invalid page in block %u of relation %s",
							blkno, relpath)));
		}

		/*
		 * Queue the page for WAL-logging and writing out.  Unfortunately we
		 * don't know what kind of a page this is, so we have to log the full
		 * page including any unused space.
		 */
		smgr_bulk_write(bulkstate, blkno, buf, false);
	}
	smgr_bulk_finish(bulkstate);
}

/*
 * RelFileLocatorSkippingWAL
 *		Check if a BM_PERMANENT relfilelocator is using WAL.
 *
 * Changes to certain relations must not write WAL; see "Skipping WAL for
 * New RelFileLocator" in src/backend/access/transam/README.  Though it is
 * known from Relation efficiently, this function is intended for the code
 * paths not having access to Relation.
 */
bool
RelFileLocatorSkippingWAL(RelFileLocator rlocator)
{
	if (!pendingSyncHash ||
		hash_search(pendingSyncHash, &rlocator, HASH_FIND, NULL) == NULL)
		return false;

	return true;
}

/*
 * EstimatePendingSyncsSpace
 *		Estimate space needed to pass syncs to parallel workers.
 */
Size
EstimatePendingSyncsSpace(void)
{
	long		entries;

	entries = pendingSyncHash ? hash_get_num_entries(pendingSyncHash) : 0;
	return mul_size(1 + entries, sizeof(RelFileLocator));
}

/*
 * SerializePendingSyncs
 *		Serialize syncs for parallel workers.
 */
void
SerializePendingSyncs(Size maxSize, char *startAddress)
{
	HTAB	   *tmphash;
	HASHCTL		ctl;
	HASH_SEQ_STATUS scan;
	PendingRelSync *sync;
	PendingRelDelete *delete;
	RelFileLocator *src;
	RelFileLocator *dest = (RelFileLocator *) startAddress;

	if (!pendingSyncHash)
		goto terminate;

	/* Create temporary hash to collect active relfilelocators */
	ctl.keysize = sizeof(RelFileLocator);
	ctl.entrysize = sizeof(RelFileLocator);
	ctl.hcxt = CurrentMemoryContext;
	tmphash = hash_create("tmp relfilelocators",
						  hash_get_num_entries(pendingSyncHash), &ctl,
						  HASH_ELEM | HASH_BLOBS | HASH_CONTEXT);

	/* collect all rlocator from pending syncs */
	hash_seq_init(&scan, pendingSyncHash);
	while ((sync = (PendingRelSync *) hash_seq_search(&scan)))
		(void) hash_search(tmphash, &sync->rlocator, HASH_ENTER, NULL);

	/* remove deleted rnodes */
	for (delete = pendingDeletes; delete != NULL; delete = delete->next)
		if (delete->atCommit)
			(void) hash_search(tmphash, &delete->rlocator,
							   HASH_REMOVE, NULL);

	hash_seq_init(&scan, tmphash);
	while ((src = (RelFileLocator *) hash_seq_search(&scan)))
		*dest++ = *src;

	hash_destroy(tmphash);

terminate:
	MemSet(dest, 0, sizeof(RelFileLocator));
}

/*
 * RestorePendingSyncs
 *		Restore syncs within a parallel worker.
 *
 * RelationNeedsWAL() and RelFileLocatorSkippingWAL() must offer the correct
 * answer to parallel workers.  Only smgrDoPendingSyncs() reads the
 * is_truncated field, at end of transaction.  Hence, don't restore it.
 */
void
RestorePendingSyncs(char *startAddress)
{
	RelFileLocator *rlocator;

	Assert(pendingSyncHash == NULL);
	for (rlocator = (RelFileLocator *) startAddress; rlocator->relNumber != 0;
		 rlocator++)
		AddPendingSync(rlocator);
}

/*
 *	smgrDoPendingDeletes() -- Take care of relation deletes at end of xact.
 *
 * This also runs when aborting a subxact; we want to clean up a failed
 * subxact immediately.
 *
 * Note: It's possible that we're being asked to remove a relation that has
 * no physical storage in any fork. In particular, it's possible that we're
 * cleaning up an old temporary relation for which RemovePgTempFiles has
 * already recovered the physical storage.
 */
void
smgrDoPendingDeletes(bool isCommit)
{
	int			nestLevel = GetCurrentTransactionNestLevel();
	PendingRelDelete *pending;
	PendingRelDelete *prev;
	PendingRelDelete *next;
	int			nrels = 0,
				maxrels = 0;
	SMgrRelation *srels = NULL;

	prev = NULL;
	for (pending = pendingDeletes; pending != NULL; pending = next)
	{
		next = pending->next;
		if (pending->nestLevel < nestLevel)
		{
			/* outer-level entries should not be processed yet */
			prev = pending;
		}
		else
		{
			/* unlink list entry first, so we don't retry on failure */
			if (prev)
				prev->next = next;
			else
				pendingDeletes = next;
			/* do deletion if called for */
			if (pending->atCommit == isCommit)
			{
				SMgrRelation srel;

				srel = smgropen(pending->rlocator, pending->procNumber);

				/* allocate the initial array, or extend it, if needed */
				if (maxrels == 0)
				{
					maxrels = 8;
					srels = palloc(sizeof(SMgrRelation) * maxrels);
				}
				else if (maxrels <= nrels)
				{
					maxrels *= 2;
					srels = repalloc(srels, sizeof(SMgrRelation) * maxrels);
				}

				srels[nrels++] = srel;
			}
			/* must explicitly free the list entry */
			pfree(pending);
			/* prev does not change */
		}
	}

	if (nrels > 0)
	{
		smgrdounlinkall(srels, nrels, false);

		for (int i = 0; i < nrels; i++)
			smgrclose(srels[i]);

		pfree(srels);
	}
}

/*
 *	smgrDoPendingSyncs() -- Take care of relation syncs at end of xact.
 */
void
smgrDoPendingSyncs(bool isCommit, bool isParallelWorker)
{
	PendingRelDelete *pending;
	int			nrels = 0,
				maxrels = 0;
	SMgrRelation *srels = NULL;
	HASH_SEQ_STATUS scan;
	PendingRelSync *pendingsync;

	Assert(GetCurrentTransactionNestLevel() == 1);

	if (!pendingSyncHash)
		return;					/* no relation needs sync */

	/* Abort -- just throw away all pending syncs */
	if (!isCommit)
	{
		pendingSyncHash = NULL;
		return;
	}

	AssertPendingSyncs_RelationCache();

	/* Parallel worker -- just throw away all pending syncs */
	if (isParallelWorker)
	{
		pendingSyncHash = NULL;
		return;
	}

	/* Skip syncing nodes that smgrDoPendingDeletes() will delete. */
	for (pending = pendingDeletes; pending != NULL; pending = pending->next)
		if (pending->atCommit)
			(void) hash_search(pendingSyncHash, &pending->rlocator,
							   HASH_REMOVE, NULL);

	hash_seq_init(&scan, pendingSyncHash);
	while ((pendingsync = (PendingRelSync *) hash_seq_search(&scan)))
	{
		ForkNumber	fork;
		BlockNumber nblocks[MAX_FORKNUM + 1];
		uint64		total_blocks = 0;
		SMgrRelation srel;

		srel = smgropen(pendingsync->rlocator, INVALID_PROC_NUMBER);

		/*
		 * We emit newpage WAL records for smaller relations.
		 *
		 * Small WAL records have a chance to be flushed along with other
		 * backends' WAL records.  We emit WAL records instead of syncing for
		 * files that are smaller than a certain threshold, expecting faster
		 * commit.  The threshold is defined by the GUC wal_skip_threshold.
		 */
		if (!pendingsync->is_truncated)
		{
			for (fork = 0; fork <= MAX_FORKNUM; fork++)
			{
				if (smgrexists(srel, fork))
				{
					BlockNumber n = smgrnblocks(srel, fork);

					/* we shouldn't come here for unlogged relations */
					Assert(fork != INIT_FORKNUM);
					nblocks[fork] = n;
					total_blocks += n;
				}
				else
					nblocks[fork] = InvalidBlockNumber;
			}
		}

		/*
		 * Sync file or emit WAL records for its contents.
		 *
		 * Although we emit WAL record if the file is small enough, do file
		 * sync regardless of the size if the file has experienced a
		 * truncation. It is because the file would be followed by trailing
		 * garbage blocks after a crash recovery if, while a past longer file
		 * had been flushed out, we omitted syncing-out of the file and
		 * emitted WAL instead.  You might think that we could choose WAL if
		 * the current main fork is longer than ever, but there's a case where
		 * main fork is longer than ever but FSM fork gets shorter.
		 */
		if (pendingsync->is_truncated ||
			total_blocks >= wal_skip_threshold * (uint64) 1024 / BLCKSZ)
		{
			/* allocate the initial array, or extend it, if needed */
			if (maxrels == 0)
			{
				maxrels = 8;
				srels = palloc(sizeof(SMgrRelation) * maxrels);
			}
			else if (maxrels <= nrels)
			{
				maxrels *= 2;
				srels = repalloc(srels, sizeof(SMgrRelation) * maxrels);
			}

			srels[nrels++] = srel;
		}
		else
		{
			/* Emit WAL records for all blocks.  The file is small enough. */
			for (fork = 0; fork <= MAX_FORKNUM; fork++)
			{
				int			n = nblocks[fork];
				Relation	rel;

				if (!BlockNumberIsValid(n))
					continue;

				/*
				 * Emit WAL for the whole file.  Unfortunately we don't know
				 * what kind of a page this is, so we have to log the full
				 * page including any unused space.  ReadBufferExtended()
				 * counts some pgstat events; unfortunately, we discard them.
				 */
				rel = CreateFakeRelcacheEntry(srel->smgr_rlocator.locator);
				log_newpage_range(rel, fork, 0, n, false);
				FreeFakeRelcacheEntry(rel);
			}
		}
	}

	pendingSyncHash = NULL;

	if (nrels > 0)
	{
		smgrdosyncall(srels, nrels);
		pfree(srels);
	}
}

/*
 * smgrGetPendingDeletes() -- Get a list of non-temp relations to be deleted.
 *
 * The return value is the number of relations scheduled for termination.
 * *ptr is set to point to a freshly-palloc'd array of RelFileLocators.
 * If there are no relations to be deleted, *ptr is set to NULL.
 *
 * Only non-temporary relations are included in the returned list.  This is OK
 * because the list is used only in contexts where temporary relations don't
 * matter: we're either writing to the two-phase state file (and transactions
 * that have touched temp tables can't be prepared) or we're writing to xlog
 * (and all temporary files will be zapped if we restart anyway, so no need
 * for redo to do it also).
 *
 * Note that the list does not include anything scheduled for termination
 * by upper-level transactions.
 */
int
smgrGetPendingDeletes(bool forCommit, RelFileLocator **ptr)
{
	int			nestLevel = GetCurrentTransactionNestLevel();
	int			nrels;
	RelFileLocator *rptr;
	PendingRelDelete *pending;

	nrels = 0;
	for (pending = pendingDeletes; pending != NULL; pending = pending->next)
	{
		if (pending->nestLevel >= nestLevel && pending->atCommit == forCommit
			&& pending->procNumber == INVALID_PROC_NUMBER)
			nrels++;
	}
	if (nrels == 0)
	{
		*ptr = NULL;
		return 0;
	}
	rptr = (RelFileLocator *) palloc(nrels * sizeof(RelFileLocator));
	*ptr = rptr;
	for (pending = pendingDeletes; pending != NULL; pending = pending->next)
	{
		if (pending->nestLevel >= nestLevel && pending->atCommit == forCommit
			&& pending->procNumber == INVALID_PROC_NUMBER)
		{
			*rptr = pending->rlocator;
			rptr++;
		}
	}
	return nrels;
}

/*
 *	PostPrepare_smgr -- Clean up after a successful PREPARE
 *
 * What we have to do here is throw away the in-memory state about pending
 * relation deletes.  It's all been recorded in the 2PC state file and
 * it's no longer smgr's job to worry about it.
 */
void
PostPrepare_smgr(void)
{
	PendingRelDelete *pending;
	PendingRelDelete *next;

	for (pending = pendingDeletes; pending != NULL; pending = next)
	{
		next = pending->next;
		pendingDeletes = next;
		/* must explicitly free the list entry */
		pfree(pending);
	}
}


/*
 * AtSubCommit_smgr() --- Take care of subtransaction commit.
 *
 * Reassign all items in the pending-deletes list to the parent transaction.
 */
void
AtSubCommit_smgr(void)
{
	int			nestLevel = GetCurrentTransactionNestLevel();
	PendingRelDelete *pending;

	for (pending = pendingDeletes; pending != NULL; pending = pending->next)
	{
		if (pending->nestLevel >= nestLevel)
			pending->nestLevel = nestLevel - 1;
	}
}

/*
 * AtSubAbort_smgr() --- Take care of subtransaction abort.
 *
 * Delete created relations and forget about deleted relations.
 * We can execute these operations immediately because we know this
 * subtransaction will not commit.
 */
void
AtSubAbort_smgr(void)
{
	smgrDoPendingDeletes(false);
}

void
smgr_redo(XLogReaderState *record)
{
	XLogRecPtr	lsn = record->EndRecPtr;
	uint8		info = XLogRecGetInfo(record) & ~XLR_INFO_MASK;

	/* Backup blocks are not used in smgr records */
	Assert(!XLogRecHasAnyBlockRefs(record));

	if (info == XLOG_SMGR_CREATE)
	{
		xl_smgr_create *xlrec = (xl_smgr_create *) XLogRecGetData(record);
		SMgrRelation reln;

		reln = smgropen(xlrec->rlocator, INVALID_PROC_NUMBER);
		smgrcreate(reln, xlrec->forkNum, true);
		if (xlrec->forkNum == MAIN_FORKNUM)
			rewrite_replay_create(xlrec->rlocator);
	}
	else if (info == XLOG_SMGR_REWRITE_RESERVE || info == XLOG_SMGR_REWRITE_ABANDON ||
			 info == XLOG_SMGR_REWRITE_RECLAIM || info == XLOG_SMGR_REWRITE_RECLAIM_PROVEN ||
			 info == XLOG_SMGR_REWRITE_RETIRE)
	{
		RewriteOwnership ownership;
		pg_crc32c	crc;
		uint32		code = 0;
		Size		length = sizeof(ownership);

		if (info == XLOG_SMGR_REWRITE_RECLAIM_PROVEN)
			length += sizeof(code);
		if (XLogRecGetDataLen(record) != length)
			elog(PANIC, "invalid rewrite ownership WAL record length");
		memcpy(&ownership, XLogRecGetData(record), sizeof(ownership));
		INIT_CRC32C(crc);
		COMP_CRC32C(crc, &ownership, offsetof(RewriteOwnership, crc));
		FIN_CRC32C(crc);
		if (ownership.version != REWRITE_OWNERSHIP_VERSION ||
			!EQ_CRC32C(ownership.crc, crc))
			elog(PANIC, "invalid rewrite ownership WAL record");
		if (info != XLOG_SMGR_REWRITE_RESERVE)
			XLogFlush(record->EndRecPtr);
		if (info == XLOG_SMGR_REWRITE_RECLAIM_PROVEN)
		{
			memcpy(&code, XLogRecGetData(record) + sizeof(ownership), sizeof(code));
			if (code == 0 || code > lengthof(rewrite_outcomes))
				elog(PANIC, "invalid rewrite reclamation outcome code");
		}
		if (info == XLOG_SMGR_REWRITE_RECLAIM || info == XLOG_SMGR_REWRITE_RECLAIM_PROVEN)
		{
			if (rewrite_replay_is_historical(&ownership))
			{
				rewrite_replay_historical_reclaim(&ownership, code);
				return;
			}
		}
		if (info == XLOG_SMGR_REWRITE_RESERVE ||
			info == XLOG_SMGR_REWRITE_ABANDON || info == XLOG_SMGR_REWRITE_RETIRE)
		{
			const char *event = info == XLOG_SMGR_REWRITE_RESERVE ? ".reserved" :
				info == XLOG_SMGR_REWRITE_ABANDON ? ".abandoned" : ".retired";

			if (rewrite_replay_is_historical(&ownership))
			{
				write_rewrite_history(&ownership, event);
				if (info == XLOG_SMGR_REWRITE_RESERVE)
					rewrite_replay_reserve(&ownership);
				else if (info == XLOG_SMGR_REWRITE_RETIRE && rewrite_replay_incarnations)
					hash_search(rewrite_replay_incarnations, &ownership.replacement,
								HASH_REMOVE, NULL);
				return;
			}
		}
		write_rewrite_ownership(&ownership, true, "");
		if (info == XLOG_SMGR_REWRITE_RESERVE)
			write_rewrite_history(&ownership, ".reserved");
		if (info == XLOG_SMGR_REWRITE_ABANDON)
		{
			write_rewrite_ownership(&ownership, true, ".abandoned");
			write_rewrite_history(&ownership, ".abandoned");
		}
		if (info == XLOG_SMGR_REWRITE_RECLAIM || info == XLOG_SMGR_REWRITE_RECLAIM_PROVEN)
		{
			if (ownership.replacement.spcOid != DEFAULTTABLESPACE_OID ||
				!OidIsValid(ownership.replacement.dbOid) ||
				!rewrite_reclaim_evidence(&ownership, code))
				elog(PANIC, "invalid rewrite reclamation evidence");
			if (code != 0)
				write_rewrite_ownership(&ownership, true, rewrite_outcomes[code - 1]);
			write_rewrite_ownership(&ownership, true, ".reclaiming");
			rewrite_finish_reclaim(&ownership, true);
		}
		if (info == XLOG_SMGR_REWRITE_RETIRE)
		{
			if (!rewrite_marker_matches(&ownership, ".reclaimed") ||
				!rewrite_reclaim_evidence(&ownership, 0))
				elog(PANIC, "invalid rewrite retirement evidence");
			write_rewrite_ownership(&ownership, true, ".retired");
			write_rewrite_history(&ownership, ".retired");
		}
	}
	else if (info == XLOG_SMGR_TRUNCATE)
	{
		xl_smgr_truncate *xlrec = (xl_smgr_truncate *) XLogRecGetData(record);
		SMgrRelation reln;
		Relation	rel;
		ForkNumber	forks[MAX_FORKNUM];
		BlockNumber blocks[MAX_FORKNUM];
		BlockNumber old_blocks[MAX_FORKNUM];
		int			nforks = 0;
		bool		need_fsm_vacuum = false;

		RewriteReplayIncarnation *incarnation;

		incarnation = rewrite_replay_incarnation(xlrec->rlocator);
		if (incarnation != NULL && incarnation->deleted)
			hash_search(rewrite_replay_incarnations, &xlrec->rlocator, HASH_REMOVE, NULL);
		reln = smgropen(xlrec->rlocator, INVALID_PROC_NUMBER);

		/*
		 * Forcibly create relation if it doesn't exist (which suggests that
		 * it was dropped somewhere later in the WAL sequence).  As in
		 * XLogReadBufferForRedo, we prefer to recreate the rel and replay the
		 * log as best we can until the drop is seen.
		 */
		smgrcreate(reln, MAIN_FORKNUM, true);

		/*
		 * Before we perform the truncation, update minimum recovery point to
		 * cover this WAL record. Once the relation is truncated, there's no
		 * going back. The buffer manager enforces the WAL-first rule for
		 * normal updates to relation files, so that the minimum recovery
		 * point is always updated before the corresponding change in the data
		 * file is flushed to disk. We have to do the same manually here.
		 *
		 * Doing this before the truncation means that if the truncation fails
		 * for some reason, you cannot start up the system even after restart,
		 * until you fix the underlying situation so that the truncation will
		 * succeed. Alternatively, we could update the minimum recovery point
		 * after truncation, but that would leave a small window where the
		 * WAL-first rule could be violated.
		 */
		XLogFlush(lsn);

		/* Prepare for truncation of MAIN fork */
		if ((xlrec->flags & SMGR_TRUNCATE_HEAP) != 0)
		{
			forks[nforks] = MAIN_FORKNUM;
			old_blocks[nforks] = smgrnblocks(reln, MAIN_FORKNUM);
			blocks[nforks] = xlrec->blkno;
			nforks++;

			/* Also tell xlogutils.c about it */
			XLogTruncateRelation(xlrec->rlocator, MAIN_FORKNUM, xlrec->blkno);
		}

		/* Prepare for truncation of FSM and VM too */
		rel = CreateFakeRelcacheEntry(xlrec->rlocator);

		if ((xlrec->flags & SMGR_TRUNCATE_FSM) != 0 &&
			smgrexists(reln, FSM_FORKNUM))
		{
			blocks[nforks] = FreeSpaceMapPrepareTruncateRel(rel, xlrec->blkno);
			if (BlockNumberIsValid(blocks[nforks]))
			{
				forks[nforks] = FSM_FORKNUM;
				old_blocks[nforks] = smgrnblocks(reln, FSM_FORKNUM);
				nforks++;
				need_fsm_vacuum = true;
			}
		}
		if ((xlrec->flags & SMGR_TRUNCATE_VM) != 0)
		{
			/*
			 * Also tell xlogutils.c about it. Do this even if the VM fork is
			 * already short enough (e.g. replaying again after a crash), as
			 * earlier records may have logged invalid pages for it.
			 */
			XLogTruncateRelation(xlrec->rlocator, VISIBILITYMAP_FORKNUM,
								 visibilitymap_truncation_length(xlrec->blkno));

			blocks[nforks] = visibilitymap_prepare_truncate(rel, xlrec->blkno);

			if (BlockNumberIsValid(blocks[nforks]))
			{
				forks[nforks] = VISIBILITYMAP_FORKNUM;
				old_blocks[nforks] = smgrnblocks(reln, VISIBILITYMAP_FORKNUM);
				nforks++;
			}
		}

		if ((xlrec->flags & SMGR_TRUNCATE_BTP) != 0)
		{
			XLogTruncateRelation(xlrec->rlocator, BTREE_PENDING_FORKNUM, 0);
			if (smgrexists(reln, BTREE_PENDING_FORKNUM))
			{
				forks[nforks] = BTREE_PENDING_FORKNUM;
				old_blocks[nforks] = smgrnblocks(reln, BTREE_PENDING_FORKNUM);
				blocks[nforks++] = 0;
			}
		}

		/* Do the real work to truncate relation forks */
		if (nforks > 0)
		{
			START_CRIT_SECTION();
			smgrtruncate2(reln, forks, nforks, old_blocks, blocks);
			END_CRIT_SECTION();
		}

		/*
		 * Update upper-level FSM pages to account for the truncation. This is
		 * important because the just-truncated pages were likely marked as
		 * all-free, and would be preferentially selected.
		 */
		if (need_fsm_vacuum)
			FreeSpaceMapVacuumRange(rel, xlrec->blkno,
									InvalidBlockNumber);

		FreeFakeRelcacheEntry(rel);
	}
	else
		elog(PANIC, "smgr_redo: unknown op code %u", info);
}
