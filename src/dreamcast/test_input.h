/* Scripted presses for -DDC_TEST_INPUT (see PC_UpdateInput in src/linux/reimpl.c).
   { first input poll, number of polls held, KallistiOS CONT_* buttons | stick bits }. One poll
   per game frame. Stick bits: 0x01000000 up, 0x02000000 down, 0x04000000 left, 0x08000000 right;
   0x10000000 is the R trigger. */
#if   defined(DC_TEST_PAUSELATE)
/* use with -DDC_TEST_ENTRANCE=0x2E20 -DDC_TEST_FORM=3: A through the Skull Kid scene, then pause,
   flip to the map page (loads object_mag), back, unpause, walk (a reported hang on unpause) */
#define DC_TA(n) { 320 + 40 * (n), 2, CONT_A },
DC_TA(0) DC_TA(1) DC_TA(2) DC_TA(3) DC_TA(4) DC_TA(5) DC_TA(6) DC_TA(7) DC_TA(8) DC_TA(9) DC_TA(10) DC_TA(11) DC_TA(12) DC_TA(13) DC_TA(14) DC_TA(15) DC_TA(16) DC_TA(17) DC_TA(18) DC_TA(19) DC_TA(20) DC_TA(21) DC_TA(22) DC_TA(23) DC_TA(24) DC_TA(25) DC_TA(26) DC_TA(27) DC_TA(28) DC_TA(29) DC_TA(30) DC_TA(31) DC_TA(32) DC_TA(33) DC_TA(34) DC_TA(35) DC_TA(36) DC_TA(37) DC_TA(38) DC_TA(39)
#undef DC_TA
{ 2100, 40, 0x01000000 },
{ 2300, 2, CONT_START },
{ 2400, 2, 0x10000000 }, /* R: next page */
{ 2500, 2, 0x10000000 },
{ 2700, 2, CONT_START },
{ 2900, 60, 0x01000000 },
{ 3100, 2, CONT_START },
{ 3300, 2, CONT_START },
{ 3400, 60, 0x02000000 },
#elif defined(DC_TEST_NEWGAME)
/* title -> file select -> new file named "A" -> start it (empty flash), then press A every
   2 s through the opening cutscene's dialog. */
{ 260, 2, CONT_START }, /* title: skip the logo fade-in */
{ 300, 2, CONT_START }, /* title: to file select */
{ 450, 2, CONT_A },     /* file select: file 1 (empty) -> name entry */
{ 500, 2, CONT_A },     /* name entry: type "A" */
{ 530, 2, CONT_START }, /* cursor to END */
{ 560, 2, CONT_A },     /* END: file 1 created, back to the main menu */
{ 640, 2, CONT_A },     /* select file 1 */
{ 700, 2, CONT_A },     /* confirm: start */
{ 760, 2, CONT_A },
#define DC_TEST_A(n) { 900 + 40 * (n), 2, CONT_A },
DC_TEST_A(0) DC_TEST_A(1) DC_TEST_A(2) DC_TEST_A(3) DC_TEST_A(4) DC_TEST_A(5) DC_TEST_A(6) DC_TEST_A(7)
DC_TEST_A(8) DC_TEST_A(9) DC_TEST_A(10) DC_TEST_A(11) DC_TEST_A(12) DC_TEST_A(13) DC_TEST_A(14) DC_TEST_A(15)
DC_TEST_A(16) DC_TEST_A(17) DC_TEST_A(18) DC_TEST_A(19) DC_TEST_A(20) DC_TEST_A(21) DC_TEST_A(22) DC_TEST_A(23)
DC_TEST_A(24) DC_TEST_A(25) DC_TEST_A(26) DC_TEST_A(27) DC_TEST_A(28) DC_TEST_A(29) DC_TEST_A(30) DC_TEST_A(31)
#undef DC_TEST_A
#elif defined(DC_TEST_PAUSEAT)
/* press START at play frame DC_TEST_PAUSEAT (comparison runs: freeze once the menu is open) */
{ DC_TEST_PAUSEAT, 2, CONT_START },
#ifdef DC_TEST_PAUSE_R
{ DC_TEST_PAUSEAT + 40, 2, 0x10000000 }, /* R: next page (the map) */
#endif
#elif defined(DC_TEST_WALKAT)
/* one forward walk: -DDC_WALK_AT=<poll> -DDC_WALK_LEN=<polls> (to frame a spot in a cutscene room) */
{ DC_WALK_AT, DC_WALK_LEN, 0x01000000 },
#elif defined(DC_TEST_OPENING)
/* use with -DDC_TEST_ENTRANCE=0x2E00: A every 40 polls through the opening cutscene's
   dialog (~3600 polls), then walk forward into the tunnel */
#define DC_TA(n) { 320 + 40 * (n), 2, CONT_A },
DC_TA(0) DC_TA(1) DC_TA(2) DC_TA(3) DC_TA(4) DC_TA(5) DC_TA(6) DC_TA(7) DC_TA(8) DC_TA(9) DC_TA(10) DC_TA(11) DC_TA(12) DC_TA(13) DC_TA(14) DC_TA(15) DC_TA(16) DC_TA(17) DC_TA(18) DC_TA(19) DC_TA(20) DC_TA(21) DC_TA(22) DC_TA(23) DC_TA(24) DC_TA(25) DC_TA(26) DC_TA(27) DC_TA(28) DC_TA(29) DC_TA(30) DC_TA(31) DC_TA(32) DC_TA(33) DC_TA(34) DC_TA(35) DC_TA(36) DC_TA(37) DC_TA(38) DC_TA(39) DC_TA(40) DC_TA(41) DC_TA(42) DC_TA(43) DC_TA(44) DC_TA(45) DC_TA(46) DC_TA(47) DC_TA(48) DC_TA(49) DC_TA(50) DC_TA(51) DC_TA(52) DC_TA(53) DC_TA(54) DC_TA(55) DC_TA(56) DC_TA(57) DC_TA(58) DC_TA(59) DC_TA(60) DC_TA(61) DC_TA(62) DC_TA(63) DC_TA(64) DC_TA(65) DC_TA(66) DC_TA(67) DC_TA(68) DC_TA(69) DC_TA(70) DC_TA(71) DC_TA(72) DC_TA(73) DC_TA(74) DC_TA(75) DC_TA(76) DC_TA(77) DC_TA(78) DC_TA(79) DC_TA(80) DC_TA(81) DC_TA(82) DC_TA(83) DC_TA(84) DC_TA(85) DC_TA(86) DC_TA(87) DC_TA(88) DC_TA(89)
#undef DC_TA
{ 3950, 400, 0x01000000 },
#elif defined(DC_TEST_FILESEL)
/* title -> file select, then stay (to see which files exist) */
{ 260, 2, CONT_START },
{ 300, 2, CONT_START },
#elif defined(DC_TEST_WALKAROUND)
/* use with -DDC_TEST_ENTRANCE: ~60 s of walking in different directions (up/right/down/left
   stick bits), to exercise streaming, culling and camera movement in one area */
#define DC_WALK(t, len, dir) { t, len, dir },
DC_WALK(300, 80, 0x01000000) DC_WALK(380, 30, 0x08000000) DC_WALK(410, 100, 0x01000000)
DC_WALK(510, 40, 0x04000000) DC_WALK(550, 120, 0x01000000) DC_WALK(670, 60, 0x02000000)
DC_WALK(730, 30, 0x08000000) DC_WALK(760, 140, 0x01000000) DC_WALK(900, 50, 0x04000000)
DC_WALK(950, 160, 0x01000000) DC_WALK(1110, 40, 0x08000000) DC_WALK(1150, 150, 0x01000000)
DC_WALK(1300, 80, 0x02000000) DC_WALK(1380, 40, 0x04000000) DC_WALK(1420, 200, 0x01000000)
#undef DC_WALK
/* A every ~2.5 s: advances any dialog that stops Link (the town guards); in the open it rolls */
#define DC_TAP_A(n) { 320 + 50 * (n), 2, CONT_A },
DC_TAP_A(0) DC_TAP_A(1) DC_TAP_A(2) DC_TAP_A(3) DC_TAP_A(4) DC_TAP_A(5) DC_TAP_A(6) DC_TAP_A(7) DC_TAP_A(8)
DC_TAP_A(9) DC_TAP_A(10) DC_TAP_A(11) DC_TAP_A(12) DC_TAP_A(13) DC_TAP_A(14) DC_TAP_A(15) DC_TAP_A(16)
DC_TAP_A(17) DC_TAP_A(18) DC_TAP_A(19) DC_TAP_A(20) DC_TAP_A(21) DC_TAP_A(22) DC_TAP_A(23) DC_TAP_A(24)
DC_TAP_A(25) DC_TAP_A(26)
#undef DC_TAP_A
#ifdef DC_PROFPAUSE_AT /* optional pause for the dc_prof.c summary */
{ DC_PROFPAUSE_AT, 2, CONT_START },
{ DC_PROFPAUSE_AT + 300, 2, CONT_START },
#endif
#elif defined(DC_TEST_PROFPAUSE)
/* use with -DDC_TEST_ENTRANCE: walk, pause (dc_prof.c report), unpause 15 s later */
#ifndef DC_PROFPAUSE_AT
#define DC_PROFPAUSE_AT 900
#endif
{ 300, 40, 0x01000000 },
{ DC_PROFPAUSE_AT, 2, CONT_START },
{ DC_PROFPAUSE_AT + 300, 2, CONT_START },
#elif defined(DC_TEST_PAUSE)
/* walk forward, open the pause menu, close it again, walk */
{ 300, 40, 0x01000000 },
{ 420, 2, CONT_START },
{ 700, 2, CONT_START },
{ 820, 40, 0x01000000 },
#else
/* Default: walk forward for 2 s after spawning (use with -DDC_TEST_ENTRANCE). */
{ 300, 40, 0x01000000 },
#endif
