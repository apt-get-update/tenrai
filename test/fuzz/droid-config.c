/* SPDX-License-Identifier: MIT */
/* libFuzzer: the droid audio policy XML parser (pa_parse_droid_audio_config),
 * fed by a file. Built and run by test/fuzz.sh. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <hardware/audio.h>
#include "droid/droid-config.h"

int LLVMFuzzerTestOneInput(const uint8_t *d, size_t n);

int LLVMFuzzerTestOneInput(const uint8_t *d, size_t n)
{
	char path[512];
	FILE *f;
	dm_config_device *c;

	snprintf(path, sizeof path, "%s/fz-%d.xml", getenv("FZDIR"), getpid());
	if (!(f = fopen(path, "wb")))
		return 0;
	fwrite(d, 1, n, f);
	fclose(f);
	if ((c = pa_parse_droid_audio_config(path)))
		dm_config_free(c);
	unlink(path);
	return 0;
}
