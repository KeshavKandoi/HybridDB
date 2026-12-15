#ifndef LSM_BLOOM_SCAN_H
#define LSM_BLOOM_SCAN_H

#include "access/genam.h"

extern PGDLLIMPORT bool lsm_shared_bloom;
extern void LsmBloomInvalidateIndex(Relation index);
extern void LsmBloomPublishIndexKey(Relation index, Datum value);
extern bool LsmBloomRejectScan(IndexScanDesc scan);

#endif
