#ifndef LSM_BLOOM_SCAN_H
#define LSM_BLOOM_SCAN_H

#include "access/genam.h"

extern bool LsmBloomRejectScan(IndexScanDesc scan);

#endif
