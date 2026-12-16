/* Build id for the debug screen (Makefile.dc writes dc_build_id.h: commit, '+' if src/ had
   uncommitted changes, build date and time). */
#include "dc_build_id.h"

const char gDcBuildId[] = DC_BUILD_ID;
