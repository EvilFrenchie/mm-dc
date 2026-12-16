#ifndef LIBC64_SLEEP_H
#define LIBC64_SLEEP_H

#include "ultra64.h"

#ifdef LINUX
/* DC: MM's sleep/usleep clash with POSIX's (newlib <unistd.h>, pulled in by KallistiOS). */
#define usleep GameSleep_usleep
#define sleep GameSleep_sleep
#endif

void csleep(OSTime time);
void nsleep(u32 nsec);
void usleep(u32 usec);
void msleep(u32 msec);
void sleep(u32 sec);

#endif
