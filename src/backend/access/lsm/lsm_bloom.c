/* Native LSM Bloom filter sizing and membership. */
#include "postgres.h"

#include <math.h>

#include "access/lsm_bloom.h"
#include "common/hashfn.h"

#define LSM_BLOOM_MAX_HASHES 32

bool
LsmBloomEstimateCosts(const LsmBloomCosts *sample, double costs[3])
{
	double		hit = sample->hit_rate;
	double		miss = 1.0 - hit;
	double		first = sample->first_false_positive;
	double		both = sample->both_false_positive;

	if (!(hit >= 0.0 && hit <= 1.0 && first >= 0.0 && first <= 1.0 &&
		  both >= 0.0 && both <= first) ||
		!isfinite(sample->exact_cost) || sample->exact_cost < 0.0 ||
		!isfinite(sample->first_cost) || sample->first_cost < 0.0 ||
		!isfinite(sample->second_cost) || sample->second_cost < 0.0)
		return false;

	costs[LSM_BLOOM_OFF] = sample->exact_cost;
	costs[LSM_BLOOM_SINGLE] = sample->first_cost +
		(hit + miss * first) * sample->exact_cost;
	costs[LSM_BLOOM_DUAL] = sample->first_cost +
		(hit + miss * first) * sample->second_cost +
		(hit + miss * both) * sample->exact_cost;
	return isfinite(costs[LSM_BLOOM_SINGLE]) && isfinite(costs[LSM_BLOOM_DUAL]);
}

bool
LsmBloomSize(uint64 distinct, double probability, uint32 budget,
			 uint32 *bytes, uint32 *hashes)
{
	const double ln2 = log(2.0);
	double		needed;
	double		ideal_hashes;

	if (distinct == 0 || !(probability > 0.0 && probability < 1.0))
		return false;
	needed = ceil(-((double) distinct) * log(probability) / (8.0 * ln2 * ln2));
	if (needed > budget)
		return false;

	ideal_hashes = (needed * 8.0 / (double) distinct) * ln2;
	*bytes = (uint32) needed;
	*hashes = (uint32) Max(1.0, Min(round(ideal_hashes), LSM_BLOOM_MAX_HASHES));
	return true;
}

bool
LsmBloomInit(LsmBloom *filter, void *bits, uint32 bytes, uint32 hashes, uint64 seed)
{
	if (!bits || bytes == 0 || hashes == 0 || hashes > LSM_BLOOM_MAX_HASHES)
		return false;

	filter->bits = bits;
	filter->bytes = bytes;
	filter->hashes = hashes;
	filter->seed = seed;
	memset(bits, 0, bytes);
	return true;
}

static bool
bloom_probe(const LsmBloom *filter, const void *key, int len, bool insert)
{
	uint64		nbits = (uint64) filter->bytes * 8;
	uint64		position = hash_bytes_extended(key, len, filter->seed) % nbits;
	uint64		step = hash_bytes_extended(key, len,
										   filter->seed ^ UINT64CONST(0x9e3779b97f4a7c15)) % nbits;

	/* An odd step avoids confining probes to a subset of each byte. */
	step |= 1;
	for (uint32 i = 0; i < filter->hashes; i++)
	{
		uint8	   *byte = &filter->bits[position / 8];
		uint8		mask = 1U << (position % 8);

		if (insert)
			*byte |= mask;
		else if ((*byte & mask) == 0)
			return false;

		position += step;
		if (position >= nbits)
			position -= nbits;
	}
	return true;
}

void
LsmBloomAdd(LsmBloom *filter, const void *key, int len)
{
	(void) bloom_probe(filter, key, len, true);
}

bool
LsmBloomMayContain(const LsmBloom *filter, const void *key, int len)
{
	return bloom_probe(filter, key, len, false);
}
