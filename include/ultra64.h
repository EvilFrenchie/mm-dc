#ifndef ULTRA64_H
#define ULTRA64_H

#if defined(__DREAMCAST__) && !defined(ASSET_BUILD) /* the asset build is plain sh-elf-gcc, no KOS */
/* SH4 fast math (kos-ports sh4zam), as in oot-dc's include/ultra64.h. */
#include <arch/arch.h>
#include <sh4zam/shz_sh4zam.h>
#include <stdio.h>
#define sqrtf shz_sqrtf
#define fabsf shz_fabsf
#define floorf shz_floorf
#define ceilf shz_ceilf
#define fmodf shz_fmodf
#define cosf shz_cosf
#define sinf shz_sinf
#define acosf shz_acosf
#define asinf shz_asinf
#define tanf shz_tanf
#endif

#include "PR/ultratypes.h"
#include "PR/gbi.h"

#include "PR/gu.h"
#include "PR/guint.h"
#include "PR/controller_voice.h"
#include "PR/os.h"
#include "PR/osint.h"
#include "PR/piint.h"
#include "PR/siint.h"
#include "PR/sptask.h"
#include "PR/rcp.h"
#include "PR/rdp.h"
#include "PR/R4300.h"
#include "PR/ucode.h"
#include "PR/viint.h"
#include "PR/xstdio.h"

#endif
