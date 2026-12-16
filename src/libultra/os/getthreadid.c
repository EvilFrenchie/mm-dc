#include "ultra64.h"

OSId osGetThreadId(OSThread* t) {
#ifdef LINUX /* DC (from oot-dc) */

    (void)t;
    return 1;
#else
    if (t == NULL) {
        t = __osRunningThread;
    }
    return t->id;
#endif
}
