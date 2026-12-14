/* Only the data-copy operation used by the upstream Libc execvp fixture.
 * The flag and signature follow apple-oss-distributions/copyfile, copyfile.h.
 * Keep this test input independent of Alchemy's product SDK. */
#pragma once
#include <stdint.h>

struct _copyfile_state;
#define COPYFILE_DATA 0x00000008u
int fcopyfile(int source, int destination, struct _copyfile_state *state, uint32_t flags);
