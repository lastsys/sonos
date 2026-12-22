/*
 * tonegen: write a sine (or silence) as S32_LE stereo 44.1 kHz (the board's rate) to stdout, for
 *   tonegen <freq_hz> <dBFS> <L|R|LR|none> <seconds> | aplay -D plughw:0,0 -t raw -f S32_LE -c 2 -r 44100 -
 *   (the DAI itself takes S32_BE; plughw converts)
 * Streams, so no test files sit in the unit's RAM-backed /tmp.
 */
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int main(int argc, char **argv)
{
	if (argc != 5) {
		fprintf(stderr, "usage: %s freq dBFS L|R|LR|none seconds\n", argv[0]);
		return 1;
	}
	double f = atof(argv[1]), amp = pow(10, atof(argv[2]) / 20) * 2147483647.0;
	int l = strchr(argv[3], 'L') != NULL, r = strchr(argv[3], 'R') != NULL;
	long n = (long)(atof(argv[4]) * 44100), i;
	int32_t buf[2 * 480];

	for (i = 0; i < n; ) {
		int k;
		for (k = 0; k < 480 && i < n; k++, i++) {
			int32_t v = (int32_t)lrint(amp * sin(2 * M_PI * f * (double)i / 44100));
			buf[2 * k] = l ? v : 0;
			buf[2 * k + 1] = r ? v : 0;
		}
		/* aplay -f S32_LE expects little-endian; this CPU is big-endian. */
		for (int j = 0; j < 2 * k; j++)
			buf[j] = (int32_t)__builtin_bswap32((uint32_t)buf[j]);
		if (fwrite(buf, sizeof(int32_t), 2 * k, stdout) != (size_t)(2 * k))
			return 1;
	}
	return 0;
}
