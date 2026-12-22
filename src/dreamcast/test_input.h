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
/* on through the rest of the opening (the Skull Kid's taunts, Link dragged by Epona, the fall) */
DC_TEST_A(32) DC_TEST_A(33) DC_TEST_A(34) DC_TEST_A(35) DC_TEST_A(36) DC_TEST_A(37) DC_TEST_A(38)
DC_TEST_A(39) DC_TEST_A(40) DC_TEST_A(41) DC_TEST_A(42) DC_TEST_A(43) DC_TEST_A(44) DC_TEST_A(45)
DC_TEST_A(46) DC_TEST_A(47) DC_TEST_A(48) DC_TEST_A(49) DC_TEST_A(50) DC_TEST_A(51) DC_TEST_A(52)
DC_TEST_A(53) DC_TEST_A(54) DC_TEST_A(55) DC_TEST_A(56) DC_TEST_A(57) DC_TEST_A(58) DC_TEST_A(59)
DC_TEST_A(60) DC_TEST_A(61) DC_TEST_A(62) DC_TEST_A(63) DC_TEST_A(64) DC_TEST_A(65) DC_TEST_A(66)
DC_TEST_A(67) DC_TEST_A(68) DC_TEST_A(69) DC_TEST_A(70) DC_TEST_A(71) DC_TEST_A(72) DC_TEST_A(73)
DC_TEST_A(74) DC_TEST_A(75) DC_TEST_A(76) DC_TEST_A(77) DC_TEST_A(78) DC_TEST_A(79) DC_TEST_A(80)
DC_TEST_A(81) DC_TEST_A(82) DC_TEST_A(83) DC_TEST_A(84) DC_TEST_A(85) DC_TEST_A(86) DC_TEST_A(87)
DC_TEST_A(88) DC_TEST_A(89) DC_TEST_A(90) DC_TEST_A(91) DC_TEST_A(92) DC_TEST_A(93) DC_TEST_A(94)
DC_TEST_A(95) DC_TEST_A(96) DC_TEST_A(97) DC_TEST_A(98) DC_TEST_A(99) DC_TEST_A(100) DC_TEST_A(101)
DC_TEST_A(102) DC_TEST_A(103) DC_TEST_A(104) DC_TEST_A(105) DC_TEST_A(106) DC_TEST_A(107) DC_TEST_A(108)
DC_TEST_A(109) DC_TEST_A(110) DC_TEST_A(111) DC_TEST_A(112) DC_TEST_A(113) DC_TEST_A(114) DC_TEST_A(115)
DC_TEST_A(116) DC_TEST_A(117) DC_TEST_A(118) DC_TEST_A(119) DC_TEST_A(120) DC_TEST_A(121) DC_TEST_A(122)
DC_TEST_A(123) DC_TEST_A(124) DC_TEST_A(125) DC_TEST_A(126) DC_TEST_A(127) DC_TEST_A(128) DC_TEST_A(129)
DC_TEST_A(130) DC_TEST_A(131) DC_TEST_A(132) DC_TEST_A(133) DC_TEST_A(134) DC_TEST_A(135) DC_TEST_A(136)
DC_TEST_A(137) DC_TEST_A(138) DC_TEST_A(139)
#undef DC_TEST_A
#elif defined(DC_TEST_PAUSEAT)
/* press START at play frame DC_TEST_PAUSEAT (comparison runs: freeze once the menu is open) */
{ DC_TEST_PAUSEAT, 2, CONT_START },
#ifdef DC_TEST_PAUSE_R
{ DC_TEST_PAUSEAT + 40, 2, 0x10000000 }, /* R: next page (the map) */
#endif
#elif defined(DC_TEST_WALKAT)
/* one forward walk: -DDC_WALK_AT=<poll> -DDC_WALK_LEN=<polls> (to frame a spot in a cutscene room);
   -DDC_WALK_DIR=<stick bits> for another direction (0x02000000 down: tilts the telescope up) */
#ifndef DC_WALK_DIR
#define DC_WALK_DIR 0x01000000
#endif
{ DC_WALK_AT, DC_WALK_LEN, DC_WALK_DIR },
#elif defined(DC_TEST_OPENING)
/* use with -DDC_TEST_ENTRANCE=0x2E00: A every 40 polls through the opening cutscene's
   dialog (~3600 polls), then walk forward into the tunnel */
#define DC_TA(n) { 320 + 40 * (n), 2, CONT_A },
DC_TA(0) DC_TA(1) DC_TA(2) DC_TA(3) DC_TA(4) DC_TA(5) DC_TA(6) DC_TA(7) DC_TA(8) DC_TA(9) DC_TA(10) DC_TA(11) DC_TA(12) DC_TA(13) DC_TA(14) DC_TA(15) DC_TA(16) DC_TA(17) DC_TA(18) DC_TA(19) DC_TA(20) DC_TA(21) DC_TA(22) DC_TA(23) DC_TA(24) DC_TA(25) DC_TA(26) DC_TA(27) DC_TA(28) DC_TA(29) DC_TA(30) DC_TA(31) DC_TA(32) DC_TA(33) DC_TA(34) DC_TA(35) DC_TA(36) DC_TA(37) DC_TA(38) DC_TA(39) DC_TA(40) DC_TA(41) DC_TA(42) DC_TA(43) DC_TA(44) DC_TA(45) DC_TA(46) DC_TA(47) DC_TA(48) DC_TA(49) DC_TA(50) DC_TA(51) DC_TA(52) DC_TA(53) DC_TA(54) DC_TA(55) DC_TA(56) DC_TA(57) DC_TA(58) DC_TA(59) DC_TA(60) DC_TA(61) DC_TA(62) DC_TA(63) DC_TA(64) DC_TA(65) DC_TA(66) DC_TA(67) DC_TA(68) DC_TA(69) DC_TA(70) DC_TA(71) DC_TA(72) DC_TA(73) DC_TA(74) DC_TA(75) DC_TA(76) DC_TA(77) DC_TA(78) DC_TA(79) DC_TA(80) DC_TA(81) DC_TA(82) DC_TA(83) DC_TA(84) DC_TA(85) DC_TA(86) DC_TA(87) DC_TA(88) DC_TA(89)
#undef DC_TA
{ 3950, 400, 0x01000000 },
#elif defined(DC_TEST_TITLECARD)
/* title: let the opening play ~4 s, then START to bring the title card up at once, and stay
   (issue #1: the title card slows the opening down) */
{ 260, 2, CONT_START },
#elif defined(DC_TEST_FILESEL)
/* title -> file select, then stay (to see which files exist) */
{ 260, 2, CONT_START },
{ 300, 2, CONT_START },
#elif defined(DC_TEST_TOWERVIEW)
/* South Clock Town where the user saw ~13 fps on hardware (pause readout 2026-12-21: LINK -348 0 -41
   YFE76): use with -DDC_TEST_ENTRANCE=0xD800 -DDC_TEST_PLACE_AT=280 -DDC_TEST_PLACE_X=-348
   -DDC_TEST_PLACE_Y=0 -DDC_TEST_PLACE_Z=-41 -DDC_TEST_PLACE_YAW=0xFE76 -DDC_TEST_PLACE2_AT=900
   -DDC_TEST_PLACE2_YAW=0x7E76. Link stands with the camera behind him (Z) facing the user's way for
   30 s, then is turned round (toward the clock tower) and stands 30 s more. Walking off took him
   out of the area. 0x20000000 = L trigger (Z). */
{ 300, 6, 0x20000000 },
#ifdef DC_PROFPAUSE_AT /* optional pause for the dc_prof.c summary (use 880: the end of the first view) */
{ DC_PROFPAUSE_AT, 2, CONT_START },
#else
{ 910, 6, 0x20000000 },
#endif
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
#elif defined(DC_TEST_MASHA)
/* walk forward 10 s (into the room: the Great Fairy reunion starts within 350 units of the
   fountain), then A every 40 polls for ~10 minutes of game time through long cutscene dialog
   (with -DDC_TEST_STRAY_FAIRIES) */
{ 300, 200, 0x01000000 },
{ 520, 2, CONT_A }, { 560, 2, CONT_A }, { 600, 2, CONT_A }, { 640, 2, CONT_A }, { 680, 2, CONT_A }, { 720, 2,
CONT_A }, { 760, 2, CONT_A }, { 800, 2, CONT_A }, { 840, 2, CONT_A }, { 880, 2, CONT_A }, { 920, 2, CONT_A },
{ 960, 2, CONT_A }, { 1000, 2, CONT_A }, { 1040, 2, CONT_A }, { 1080, 2, CONT_A }, { 1120, 2, CONT_A }, {
1160, 2, CONT_A }, { 1200, 2, CONT_A }, { 1240, 2, CONT_A }, { 1280, 2, CONT_A }, { 1320, 2, CONT_A }, { 1360,
2, CONT_A }, { 1400, 2, CONT_A }, { 1440, 2, CONT_A }, { 1480, 2, CONT_A }, { 1520, 2, CONT_A }, { 1560, 2,
CONT_A }, { 1600, 2, CONT_A }, { 1640, 2, CONT_A }, { 1680, 2, CONT_A }, { 1720, 2, CONT_A }, { 1760, 2,
CONT_A }, { 1800, 2, CONT_A }, { 1840, 2, CONT_A }, { 1880, 2, CONT_A }, { 1920, 2, CONT_A }, { 1960, 2,
CONT_A }, { 2000, 2, CONT_A }, { 2040, 2, CONT_A }, { 2080, 2, CONT_A }, { 2120, 2, CONT_A }, { 2160, 2,
CONT_A }, { 2200, 2, CONT_A }, { 2240, 2, CONT_A }, { 2280, 2, CONT_A }, { 2320, 2, CONT_A }, { 2360, 2,
CONT_A }, { 2400, 2, CONT_A }, { 2440, 2, CONT_A }, { 2480, 2, CONT_A }, { 2520, 2, CONT_A }, { 2560, 2,
CONT_A }, { 2600, 2, CONT_A }, { 2640, 2, CONT_A }, { 2680, 2, CONT_A }, { 2720, 2, CONT_A }, { 2760, 2,
CONT_A }, { 2800, 2, CONT_A }, { 2840, 2, CONT_A }, { 2880, 2, CONT_A }, { 2920, 2, CONT_A }, { 2960, 2,
CONT_A }, { 3000, 2, CONT_A }, { 3040, 2, CONT_A }, { 3080, 2, CONT_A }, { 3120, 2, CONT_A }, { 3160, 2,
CONT_A }, { 3200, 2, CONT_A }, { 3240, 2, CONT_A }, { 3280, 2, CONT_A }, { 3320, 2, CONT_A }, { 3360, 2,
CONT_A }, { 3400, 2, CONT_A }, { 3440, 2, CONT_A }, { 3480, 2, CONT_A }, { 3520, 2, CONT_A }, { 3560, 2,
CONT_A }, { 3600, 2, CONT_A }, { 3640, 2, CONT_A }, { 3680, 2, CONT_A }, { 3720, 2, CONT_A }, { 3760, 2,
CONT_A }, { 3800, 2, CONT_A }, { 3840, 2, CONT_A }, { 3880, 2, CONT_A }, { 3920, 2, CONT_A }, { 3960, 2,
CONT_A }, { 4000, 2, CONT_A }, { 4040, 2, CONT_A }, { 4080, 2, CONT_A }, { 4120, 2, CONT_A }, { 4160, 2,
CONT_A }, { 4200, 2, CONT_A }, { 4240, 2, CONT_A }, { 4280, 2, CONT_A }, { 4320, 2, CONT_A }, { 4360, 2,
CONT_A }, { 4400, 2, CONT_A }, { 4440, 2, CONT_A }, { 4480, 2, CONT_A }, { 4520, 2, CONT_A }, { 4560, 2,
CONT_A }, { 4600, 2, CONT_A }, { 4640, 2, CONT_A }, { 4680, 2, CONT_A }, { 4720, 2, CONT_A }, { 4760, 2,
CONT_A }, { 4800, 2, CONT_A }, { 4840, 2, CONT_A }, { 4880, 2, CONT_A }, { 4920, 2, CONT_A }, { 4960, 2,
CONT_A }, { 5000, 2, CONT_A }, { 5040, 2, CONT_A }, { 5080, 2, CONT_A }, { 5120, 2, CONT_A }, { 5160, 2,
CONT_A }, { 5200, 2, CONT_A }, { 5240, 2, CONT_A }, { 5280, 2, CONT_A }, { 5320, 2, CONT_A }, { 5360, 2,
CONT_A }, { 5400, 2, CONT_A }, { 5440, 2, CONT_A }, { 5480, 2, CONT_A }, { 5520, 2, CONT_A }, { 5560, 2,
CONT_A }, { 5600, 2, CONT_A }, { 5640, 2, CONT_A }, { 5680, 2, CONT_A }, { 5720, 2, CONT_A }, { 5760, 2,
CONT_A }, { 5800, 2, CONT_A }, { 5840, 2, CONT_A }, { 5880, 2, CONT_A }, { 5920, 2, CONT_A }, { 5960, 2,
CONT_A }, { 6000, 2, CONT_A }, { 6040, 2, CONT_A }, { 6080, 2, CONT_A }, { 6120, 2, CONT_A }, { 6160, 2,
CONT_A }, { 6200, 2, CONT_A }, { 6240, 2, CONT_A }, { 6280, 2, CONT_A }, { 6320, 2, CONT_A }, { 6360, 2,
CONT_A }, { 6400, 2, CONT_A }, { 6440, 2, CONT_A }, { 6480, 2, CONT_A }, { 6520, 2, CONT_A }, { 6560, 2,
CONT_A }, { 6600, 2, CONT_A }, { 6640, 2, CONT_A }, { 6680, 2, CONT_A }, { 6720, 2, CONT_A }, { 6760, 2,
CONT_A }, { 6800, 2, CONT_A }, { 6840, 2, CONT_A }, { 6880, 2, CONT_A }, { 6920, 2, CONT_A }, { 6960, 2,
CONT_A }, { 7000, 2, CONT_A }, { 7040, 2, CONT_A }, { 7080, 2, CONT_A }, { 7120, 2, CONT_A }, { 7160, 2,
CONT_A }, { 7200, 2, CONT_A }, { 7240, 2, CONT_A }, { 7280, 2, CONT_A }, { 7320, 2, CONT_A }, { 7360, 2,
CONT_A }, { 7400, 2, CONT_A }, { 7440, 2, CONT_A }, { 7480, 2, CONT_A }, { 7520, 2, CONT_A }, { 7560, 2,
CONT_A }, { 7600, 2, CONT_A }, { 7640, 2, CONT_A }, { 7680, 2, CONT_A }, { 7720, 2, CONT_A }, { 7760, 2,
CONT_A }, { 7800, 2, CONT_A }, { 7840, 2, CONT_A }, { 7880, 2, CONT_A }, { 7920, 2, CONT_A }, { 7960, 2,
CONT_A }, { 8000, 2, CONT_A }, { 8040, 2, CONT_A }, { 8080, 2, CONT_A }, { 8120, 2, CONT_A }, { 8160, 2,
CONT_A }, { 8200, 2, CONT_A }, { 8240, 2, CONT_A }, { 8280, 2, CONT_A }, { 8320, 2, CONT_A }, { 8360, 2,
CONT_A }, { 8400, 2, CONT_A }, { 8440, 2, CONT_A }, { 8480, 2, CONT_A }, { 8520, 2, CONT_A }, { 8560, 2,
CONT_A }, { 8600, 2, CONT_A }, { 8640, 2, CONT_A }, { 8680, 2, CONT_A }, { 8720, 2, CONT_A }, { 8760, 2,
CONT_A }, { 8800, 2, CONT_A }, { 8840, 2, CONT_A }, { 8880, 2, CONT_A }, { 8920, 2, CONT_A }, { 8960, 2,
CONT_A }, { 9000, 2, CONT_A }, { 9040, 2, CONT_A }, { 9080, 2, CONT_A }, { 9120, 2, CONT_A }, { 9160, 2,
CONT_A }, { 9200, 2, CONT_A }, { 9240, 2, CONT_A }, { 9280, 2, CONT_A }, { 9320, 2, CONT_A }, { 9360, 2,
CONT_A }, { 9400, 2, CONT_A }, { 9440, 2, CONT_A }, { 9480, 2, CONT_A }, { 9520, 2, CONT_A }, { 9560, 2,
CONT_A }, { 9600, 2, CONT_A }, { 9640, 2, CONT_A }, { 9680, 2, CONT_A }, { 9720, 2, CONT_A }, { 9760, 2,
CONT_A }, { 9800, 2, CONT_A }, { 9840, 2, CONT_A }, { 9880, 2, CONT_A }, { 9920, 2, CONT_A }, { 9960, 2,
CONT_A }, { 10000, 2, CONT_A }, { 10040, 2, CONT_A }, { 10080, 2, CONT_A }, { 10120, 2, CONT_A }, { 10160, 2,
CONT_A }, { 10200, 2, CONT_A }, { 10240, 2, CONT_A }, { 10280, 2, CONT_A }, { 10320, 2, CONT_A }, { 10360, 2,
CONT_A }, { 10400, 2, CONT_A }, { 10440, 2, CONT_A }, { 10480, 2, CONT_A }, { 10520, 2, CONT_A }, { 10560, 2,
CONT_A }, { 10600, 2, CONT_A }, { 10640, 2, CONT_A }, { 10680, 2, CONT_A }, { 10720, 2, CONT_A }, { 10760, 2,
CONT_A }, { 10800, 2, CONT_A }, { 10840, 2, CONT_A }, { 10880, 2, CONT_A }, { 10920, 2, CONT_A }, { 10960, 2,
CONT_A }, { 11000, 2, CONT_A }, { 11040, 2, CONT_A }, { 11080, 2, CONT_A }, { 11120, 2, CONT_A }, { 11160, 2,
CONT_A }, { 11200, 2, CONT_A }, { 11240, 2, CONT_A }, { 11280, 2, CONT_A }, { 11320, 2, CONT_A }, { 11360, 2,
CONT_A }, { 11400, 2, CONT_A }, { 11440, 2, CONT_A }, { 11480, 2, CONT_A }, { 11520, 2, CONT_A }, { 11560, 2,
CONT_A }, { 11600, 2, CONT_A }, { 11640, 2, CONT_A }, { 11680, 2, CONT_A }, { 11720, 2, CONT_A }, { 11760, 2,
CONT_A }, { 11800, 2, CONT_A }, { 11840, 2, CONT_A }, { 11880, 2, CONT_A }, { 11920, 2, CONT_A }, { 11960, 2,
CONT_A }, { 12000, 2, CONT_A }, { 12040, 2, CONT_A }, { 12080, 2, CONT_A }, { 12120, 2, CONT_A }, { 12160, 2,
CONT_A }, { 12200, 2, CONT_A }, { 12240, 2, CONT_A }, { 12280, 2, CONT_A }, { 12320, 2, CONT_A }, { 12360, 2,
CONT_A }, { 12400, 2, CONT_A }, { 12440, 2, CONT_A }, { 12480, 2, CONT_A },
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
