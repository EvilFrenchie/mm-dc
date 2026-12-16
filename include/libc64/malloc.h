#ifndef LIBC64_MALLOC_H
#define LIBC64_MALLOC_H

#include "ultra64.h"
#include "libc64/os_malloc.h"

#ifdef LINUX
/* DC: MM's game-heap allocator is called malloc/free/..., the same names as newlib's,
   which KallistiOS itself uses. Rename the game's so both can exist: game code including
   this header gets the game heap, the platform layer keeps newlib's. */
#define malloc GameHeap_malloc
#define malloc_r GameHeap_malloc_r
#define realloc GameHeap_realloc
#define free GameHeap_free
#define calloc GameHeap_calloc
#endif

void* malloc(size_t size);
void* malloc_r(size_t size);
void* realloc(void* oldPtr, size_t newSize);
void free(void* ptr);
void* calloc(size_t num, size_t size);
void GetFreeArena(size_t* maxFreeBlock, size_t* bytesFree, size_t* bytesAllocated);
s32 CheckArena(void);
void MallocInit(void* start, size_t size);
void MallocCleanup(void);
s32 MallocIsInitialized(void);

extern Arena malloc_arena;

#endif
