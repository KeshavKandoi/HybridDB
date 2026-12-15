#ifndef LSM_BLOOM_SCAN_H
#define LSM_BLOOM_SCAN_H

#include "access/genam.h"

extern PGDLLIMPORT bool lsm_shared_bloom;
extern void LsmBloomInvalidateIndex(Relation index);
extern void LsmBloomPublishIndexKey(Relation index, Datum value);
typedef struct LsmBloomSample
{
	uint64		token;
	uint64		ns[3];
	bool		pass[3];
} LsmBloomSample;

extern bool LsmBloomRejectScan(IndexScanDesc scan, LsmBloomSample *sample);
extern void LsmBloomRecordSample(IndexScanDesc scan, const LsmBloomSample *sample,
								bool found, uint64 exact_ns);

#endif
