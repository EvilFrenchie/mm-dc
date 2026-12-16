#include "ultra64.h"

__OSThreadTail __osThreadTail = { NULL, -1 };
OSThread* __osRunQueue = (OSThread*)&__osThreadTail;
OSThread* __osActiveQueue = (OSThread*)&__osThreadTail;
OSThread* __osRunningThread = NULL;
OSThread* __osFaultedThread = NULL;

void __osDequeueThread(OSThread** queue, OSThread* t) {
    register OSThread* pred;
    register OSThread* succ;

#ifdef LINUX /* DC */
    /* __osEnqueueThread is a no-op on DC (src/linux/reimpl.c), so a started thread is
       RUNNABLE with queue NULL. osDestroyThread on it (the pause menu's "slowly" filter
       thread, on unpause) walked a list from address 0: the boot ROM on real hardware,
       whose words led to an address error (0x4328E3FF) or round a loop forever, the
       freeze after closing the pause menu. Flycast reads zeros there and never failed. */
    if (queue == NULL) {
        return;
    }
#endif
    pred = (OSThread*)queue;
    succ = pred->next;
    while (succ != NULL) {
        if (succ == t) {
            pred->next = t->next;
            return;
        }
        pred = succ;
        succ = pred->next;
    }
}
