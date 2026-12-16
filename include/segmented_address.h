#ifndef SEGMENTED_ADDRESS_H
#define SEGMENTED_ADDRESS_H

#include "ultra64.h"

#include "stdint.h"

extern uintptr_t gSegments[NUM_SEGMENTS];

#ifdef LINUX
/* DC (from oot-dc): segment table entries are plain pointers (no K0BASE). Addresses whose
   top byte is above 0x0F are already real pointers (overlay-local Vtx/Gfx arrays, which
   the N64 relocates into KSEG0) and pass through unchanged. */
static inline void* Dc_SegmentedToVirtual(uintptr_t addr) {
    uintptr_t segment = addr >> 24;

    if (segment > 0x0F) {
        return (void*)addr;
    }
    return (void*)(gSegments[segment] + (addr & 0x00FFFFFF));
}
#define SEGMENTED_TO_K0(addr) Dc_SegmentedToVirtual((uintptr_t)(addr))
#else
#define SEGMENTED_TO_K0(addr) (void*)((gSegments[SEGMENT_NUMBER(addr)] + K0BASE) + SEGMENT_OFFSET(addr))
#endif

#endif
