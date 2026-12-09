/*
 * What the runtime links against that the DS build leaves out.
 */
#include <stdint.h>
#include "dsi.h"
#include "md.h"

/* The register liveness tables are for the checker (MD_DECOMP=check) and
 * MD_SCRAMBLE, neither of which the DS build has: empty. */
const int md_live_n = 0, md_ret_n = 0;
const uint32_t md_live_addr[1], md_ret_addr[1];
const uint64_t md_live_mask[1], md_ret_mask[1];

/* No 68000 interpreter: every routine is C, so this is reached only by a
 * path the C doesn't cover (or a bad jump). */
uint32_t md_interpret(uint32_t pc)
{
    fatal("No C routine at $%06X\n(frame %ld)", (unsigned)pc, md_frames);
}
