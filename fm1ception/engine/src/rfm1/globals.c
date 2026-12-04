/* The globals of an .rfm1's module, for its save-states (FM-1Ception, MIT).
 *
 * wasm3 keeps each global's value in the module it loaded (M3Global.intValue, which a float's value
 * shares), and the code it compiled reads and writes it there. A save-state carries those values
 * in the module's order; restoring sets the mutable ones (the others are what the module says). */
#include <string.h>
#include "m3_env.h"

/* How many globals the runtime's module has; the first `cap` of their values go to `out`. */
uint32_t fm1c_rfm1_globals(IM3Runtime rt, uint64_t *out, uint32_t cap)
{
    IM3Module m = rt ? rt->modules : NULL;
    if (!m)
        return 0;
    for (u32 i = 0; i < m->numGlobals && i < cap; i++)
        memcpy(&out[i], &m->globals[i].intValue, sizeof out[i]);
    return m->numGlobals;
}

/* Sets the mutable globals from `in` (as many as the module has); -1 if the count differs. */
int fm1c_rfm1_set_globals(IM3Runtime rt, const uint64_t *in, uint32_t n)
{
    IM3Module m = rt ? rt->modules : NULL;
    if (!m || m->numGlobals != n)
        return -1;
    for (u32 i = 0; i < n; i++)
        if (m->globals[i].isMutable)
            memcpy(&m->globals[i].intValue, &in[i], sizeof in[i]);
    return 0;
}
