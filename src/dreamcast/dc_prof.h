#ifndef DC_PROF_H
#define DC_PROF_H

#include <stdint.h>

/* On-console profiler (-DDC_PROFILE); see dc_prof.c. */
typedef struct {
    uint32_t workUs;      /* game thread, vblank wait end to the next wait */
    uint32_t updateUs;    /* GameState_Update (game logic + display-list building) */
    uint32_t drawUs;      /* of which Play_Draw (display-list building; 0 outside Play) */
    uint32_t roomUs;      /* renderer: room-mesh DLs (segment 3) */
    uint32_t roomTris, tris; /* triangles in, room meshes and all */
    uint32_t roomDirect, roomClip; /* room triangles drawn straight to the TA / clipped */
    uint32_t vtx, drawn, emits; /* emits: after the affine-shade split; vertices transformed, triangles sent to the PVR (after culling) */
    uint32_t renderUs;    /* display-list walk + list flush */
    uint32_t gpuWaitUs;   /* waiting for the PVR to finish the previous frame */
    uint32_t audioUs;     /* audio thread */
    uint32_t discUs;      /* disc reads on the game thread */
    uint32_t texUploads;
    uint32_t vblanks;     /* displayed period */
    uint32_t targetVblanks;
} DcProfFrame;

void DcProf_Start(void* mainThread);
/* Debug information (-DDC_DEBUG_INFO): the VMU pages alone, no sampling profiler. */
void DcProf_StartVmu(void);
/* Last 1-second performance page (the VMU's first page), for the pause screen. */
extern char gDcPerfLines[5][16];
/* Game state for the VMU's second page, written by Play_Main every frame. */
typedef struct {
    int16_t scene, room;
    uint16_t entrance, time;
    uint8_t day, valid;
} DcDbgState;
extern volatile DcDbgState gDcDbgState;
/* The last few frames of 100 ms or more (game thread), newest first, for the pause screen. */
typedef struct {
    uint32_t stampS;                    /* seconds since boot when it ended */
    uint16_t workMs, updMs, rndMs, gpuMs, discMs, tex;
    int16_t scene, room;
    uint8_t paused;
} DcLongFrame;
#define DC_LONG_FRAMES 3
extern DcLongFrame gDcLongFrames[DC_LONG_FRAMES];
uint32_t DcProf_NowS(void); /* seconds since boot */
void DcProf_Frame(const DcProfFrame* f);
/* Report lines to draw while paused (0 when not paused or not ready). */
int DcProf_ReportLines(const char** lines, int max);
extern volatile int gDcProfPaused;

#endif
