/*
 * Majora's Mask symbols that only exist in N64-only files the Dreamcast build leaves out
 * (boot_main.c, z_std_dma.c, CIC6105.c, the voice-recognition library, RSP microcode).
 * Everything oot-dc already provides lives in src/linux/reimpl.c; this file has only
 * the MM additions.
 */
#include "ultra64.h"
#include "irqmgr.h"
#include "stack.h"
#include "z64dma.h"

/* boot/build.c (gBuildCreator/gBuildDate are in reimpl.c) */
const char gBuildMakeOption[] = "";

/* boot_main.c */
IrqMgr gIrqMgr;

/* RSP microcode and stacks: the PowerVR renderer interprets display lists itself. */
u64 gspS2DEX2_fifoTextStart[1] = { 0 };
u64 gspS2DEX2_fifoTextEnd[1] = { 0 };
u64 gspS2DEX2_fifoDataStart[1] = { 0 };
u64 gspS2DEX2_fifoDataEnd[1] = { 0 };
STACK(aspMainStack, 0x400);

/* CIC6105.c: N64 copy-protection chip info for the crash screen. */
void CIC6105_Noop2(void) {
}
void CIC6105_AddRomInfoFaultPage(void) {
}

/* z_std_dma.c: the Dreamcast assets are stored uncompressed at their VROM addresses,
   so VROM and "ROM" are the same address space. */
s32 DmaMgr_TranslateVromToRom(uintptr_t vrom) {
    return (s32)vrom;
}
const char* func_800809F4(uintptr_t vrom) {
    (void)vrom;
    return "??";
}

/* N64 Voice Recognition Unit (Hey You, Pikachu! accessory): never present. */
#define VOICE_NOT_PRESENT (-1)
s32 osVoiceInit(OSMesgQueue* mq, OSVoiceHandle* hd, int channel) {
    (void)mq;
    (void)hd;
    (void)channel;
    return VOICE_NOT_PRESENT;
}
s32 osVoiceSetWord(OSVoiceHandle* hd, u8* word) {
    (void)hd;
    (void)word;
    return VOICE_NOT_PRESENT;
}
s32 osVoiceStartReadData(OSVoiceHandle* hd) {
    (void)hd;
    return VOICE_NOT_PRESENT;
}
s32 osVoiceStopReadData(OSVoiceHandle* hd) {
    (void)hd;
    return VOICE_NOT_PRESENT;
}
s32 osVoiceGetReadData(OSVoiceHandle* hd, OSVoiceData* result) {
    (void)hd;
    (void)result;
    return VOICE_NOT_PRESENT;
}
s32 osVoiceClearDictionary(OSVoiceHandle* hd, u8 numWords) {
    (void)hd;
    (void)numWords;
    return VOICE_NOT_PRESENT;
}
s32 osVoiceMaskDictionary(OSVoiceHandle* hd, u8* maskPattern, int size) {
    (void)hd;
    (void)maskPattern;
    (void)size;
    return VOICE_NOT_PRESENT;
}
