#ifndef DC_VMU_STATUS_H
#define DC_VMU_STATUS_H

#include <stdint.h>

/* What the VMU status screen shows; filled in by Play_Update every frame. */
typedef struct {
    uint16_t health;         /* 16 units per heart */
    uint16_t healthCapacity; /* 16 units per heart container */
    uint16_t rupees;
    int16_t magic;
    int16_t magicCapacity; /* 0 = no magic yet */
    int8_t keys;           /* small keys for this dungeon; < 0 = don't show */
    uint16_t dayTime;      /* 0x10000 = 24 hours, 0 = midnight */
    int32_t day;
} DcVmuStatus;

void DcVmuStatus_Set(const DcVmuStatus* status);

#endif
