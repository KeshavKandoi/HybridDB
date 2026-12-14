/* Test fixture for a backup copy containing a later exact owner record. */
#include "postgres_fe.h"
#include "catalog/storage_xlog.h"

static void
read_record(const char *path, RewriteOwnership *record)
{
	FILE	   *file = fopen(path, "rb");

	if (!file || fread(record, sizeof(*record), 1, file) != 1 ||
		fclose(file) != 0)
		exit(EXIT_FAILURE);
}

int
main(int argc, char **argv)
{
	RewriteOwnership old;
	RewriteOwnership later;
	FILE	   *output;
	const unsigned char *bytes;
	uint32		crc = ~((uint32) 0);

	if (argc != 4)
		return EXIT_FAILURE;
	read_record(argv[1], &old);
	read_record(argv[2], &later);
	later.replacement = old.replacement;
	bytes = (const unsigned char *) &later;
	for (Size byte = 0; byte < offsetof(RewriteOwnership, crc); byte++)
	{
		crc ^= bytes[byte];
		for (int bit = 0; bit < 8; bit++)
			crc = (crc >> 1) ^ ((crc & 1) ? 0x82f63b78U : 0);
	}
	later.crc = ~crc;
	output = fopen(argv[3], "wb");
	if (!output || fwrite(&later, sizeof(later), 1, output) != 1 ||
		fclose(output) != 0)
		return EXIT_FAILURE;
	return EXIT_SUCCESS;
}
