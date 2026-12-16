#ifndef DC_DIAG_H
#define DC_DIAG_H

/* Real-hardware diagnostics without a serial cable (-DDC_DIAG); see dc_diag.c. */
#ifndef DC_DIAG_BUILD_ID
#define DC_DIAG_BUILD_ID __DATE__ " " __TIME__
#endif

#ifdef DC_DIAG
void DcDiag_Init(void* mainThread);
void DcDiag_Stage(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
void DcDiag_FrameTick(void);
void DcDiag_Fail(const char* what); /* draw the report screen and stop */
#define DC_DIAG_STAGE(...) DcDiag_Stage(__VA_ARGS__)
#else
#define DC_DIAG_STAGE(...) ((void)0)
#endif

#endif
