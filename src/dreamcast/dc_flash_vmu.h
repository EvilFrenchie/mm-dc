#ifndef DC_FLASH_VMU_H
#define DC_FLASH_VMU_H

#include <stddef.h>

/* Load the flash image from the VMU save file into `image` (left as is when there is no
   card or file) and start the background writer. Call once, with the image erased. */
void DcFlashVmu_Init(void* image, size_t size);
/* The image changed: write it to the VMU once writes settle. */
void DcFlashVmu_MarkDirty(void);

#endif
