/* Native LSM Bloom filters over caller-owned storage and canonical keys. */
#ifndef LSM_BLOOM_H
#define LSM_BLOOM_H

typedef struct LsmBloom
{
	uint8	   *bits;
	uint32		bytes;
	uint32		hashes;
	uint64		seed;
} LsmBloom;

typedef enum LsmBloomMode
{
	LSM_BLOOM_OFF,
	LSM_BLOOM_SINGLE,
	LSM_BLOOM_DUAL
} LsmBloomMode;

typedef struct LsmBloomCosts
{
	double		hit_rate;
	double		first_false_positive;
	double		both_false_positive;
	double		exact_cost;
	double		first_cost;
	double		second_cost;
} LsmBloomCosts;

extern bool LsmBloomEstimateCosts(const LsmBloomCosts *sample, double costs[3]);

extern bool LsmBloomSize(uint64 distinct, double probability, uint32 budget,
						 uint32 *bytes, uint32 *hashes);
extern bool LsmBloomInit(LsmBloom *filter, void *bits, uint32 bytes,
						 uint32 hashes, uint64 seed);
extern void LsmBloomAdd(LsmBloom *filter, const void *key, int len);
extern bool LsmBloomMayContain(const LsmBloom *filter, const void *key, int len);

#endif
