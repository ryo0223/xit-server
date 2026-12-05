/* GENERATED FILE - do not edit.
 * generator : tools/gen_tables.py 1.0.0
 * table     : 167-event session-open (startup phase) command sequence (BRIEF-CCP4)
 * source    : artifacts/ccp4-startup-app.txt
 * capture   : pcaps/xit_square_start_app_watch_5minutes.pcapng, OUT frames 0..166 of an app session (a session-open phase, not the plug-in init)
 * note      : no sequence bytes; every command is reframed with the device's running sequence at replay time
 * note      : the two 0x4900 card-data deliveries (steps 104 and 163, 24 args bytes each = 6 framing bytes + an 18-byte payload) are replayed verbatim although they are session-specific and knowingly stale; every response payload is discarded, never compared
 * full-delay: BRIEF-CCP6 E1 - xit_startup_table_fulldelay carries the same
 *             167 steps with the capture's true, uncapped delays from
 *             artifacts/ccp6-startup-fulldelay.txt (verified
 *             extraction; cross-checked here, never re-derived from a pcap).
 *             (cmd, args) and the startup_args_N arrays are the capped
 *             table's: only delay_ms differs, at the three steps the capped
 *             artifact holds at 250 ms (1 = 5009 ms, 157 = 551 ms,
 *             160 = 631 ms); the other 164 agree exactly.
 */

#include "xit_generated.h"

static const uint8_t startup_args_0[6] = {
    0x01, 0x02, 0x00, 0x00, 0x49, 0x6d,
};

static const uint8_t startup_args_1[5] = {
    0x01, 0x01, 0x01, 0x00, 0x10,
};

static const uint8_t startup_args_2[6] = {
    0x01, 0x02, 0x00, 0x00, 0x49, 0x6d,
};

static const uint8_t startup_args_3[5] = {
    0x01, 0x01, 0x02, 0x00, 0x11,
};

static const uint8_t startup_args_4[6] = {
    0x01, 0x02, 0x00, 0x00, 0x49, 0x6d,
};

static const uint8_t startup_args_5[5] = {
    0x01, 0x01, 0x02, 0x00, 0x12,
};

static const uint8_t startup_args_6[6] = {
    0x01, 0x02, 0x00, 0x00, 0x49, 0x6d,
};

static const uint8_t startup_args_7[5] = {
    0x01, 0x01, 0x02, 0x00, 0x13,
};

static const uint8_t startup_args_8[6] = {
    0x01, 0x02, 0x00, 0x00, 0x49, 0x6d,
};

static const uint8_t startup_args_9[5] = {
    0x01, 0x01, 0x02, 0x00, 0x14,
};

static const uint8_t startup_args_10[6] = {
    0x01, 0x02, 0x00, 0x00, 0x49, 0x6d,
};

static const uint8_t startup_args_11[5] = {
    0x01, 0x01, 0x02, 0x00, 0x15,
};

static const uint8_t startup_args_12[6] = {
    0x01, 0x02, 0x00, 0x00, 0x49, 0x6d,
};

static const uint8_t startup_args_13[5] = {
    0x01, 0x01, 0x02, 0x00, 0x16,
};

static const uint8_t startup_args_14[6] = {
    0x01, 0x02, 0x00, 0x00, 0x49, 0x6d,
};

static const uint8_t startup_args_15[5] = {
    0x01, 0x01, 0x02, 0x00, 0x17,
};

static const uint8_t startup_args_16[6] = {
    0x01, 0x02, 0x00, 0x00, 0x49, 0x6d,
};

static const uint8_t startup_args_17[5] = {
    0x01, 0x01, 0x02, 0x00, 0x18,
};

static const uint8_t startup_args_18[6] = {
    0x01, 0x02, 0x00, 0x00, 0x49, 0x6d,
};

static const uint8_t startup_args_19[5] = {
    0x01, 0x01, 0x02, 0x00, 0x19,
};

static const uint8_t startup_args_20[6] = {
    0x01, 0x02, 0x00, 0x00, 0x49, 0x6d,
};

static const uint8_t startup_args_21[5] = {
    0x01, 0x01, 0x02, 0x00, 0x1a,
};

static const uint8_t startup_args_22[6] = {
    0x01, 0x02, 0x00, 0x00, 0x49, 0x6d,
};

static const uint8_t startup_args_23[5] = {
    0x01, 0x01, 0x02, 0x00, 0x1b,
};

static const uint8_t startup_args_24[6] = {
    0x01, 0x02, 0x00, 0x00, 0x49, 0x6d,
};

static const uint8_t startup_args_25[5] = {
    0x01, 0x01, 0x02, 0x00, 0x1c,
};

static const uint8_t startup_args_26[6] = {
    0x01, 0x02, 0x00, 0x00, 0x49, 0x6d,
};

static const uint8_t startup_args_27[5] = {
    0x01, 0x01, 0x02, 0x00, 0x1d,
};

static const uint8_t startup_args_28[6] = {
    0x01, 0x02, 0x00, 0x00, 0x49, 0x6d,
};

static const uint8_t startup_args_29[5] = {
    0x01, 0x01, 0x02, 0x00, 0x1e,
};

static const uint8_t startup_args_30[6] = {
    0x01, 0x02, 0x00, 0x00, 0x49, 0x6d,
};

static const uint8_t startup_args_31[5] = {
    0x01, 0x01, 0x02, 0x00, 0x1f,
};

static const uint8_t startup_args_32[6] = {
    0x01, 0x02, 0x00, 0x00, 0x49, 0x6d,
};

static const uint8_t startup_args_33[5] = {
    0x01, 0x01, 0x02, 0x00, 0x20,
};

static const uint8_t startup_args_34[6] = {
    0x01, 0x02, 0x00, 0x00, 0x49, 0x6d,
};

static const uint8_t startup_args_35[5] = {
    0x01, 0x01, 0x02, 0x00, 0x21,
};

static const uint8_t startup_args_36[6] = {
    0x01, 0x02, 0x00, 0x00, 0x49, 0x6d,
};

static const uint8_t startup_args_37[5] = {
    0x01, 0x01, 0x02, 0x00, 0x22,
};

static const uint8_t startup_args_38[6] = {
    0x01, 0x02, 0x00, 0x00, 0x49, 0x6d,
};

static const uint8_t startup_args_39[5] = {
    0x01, 0x01, 0x02, 0x00, 0x23,
};

static const uint8_t startup_args_40[6] = {
    0x01, 0x02, 0x00, 0x00, 0x49, 0x6d,
};

static const uint8_t startup_args_41[5] = {
    0x01, 0x01, 0x02, 0x00, 0x24,
};

static const uint8_t startup_args_42[6] = {
    0x01, 0x02, 0x00, 0x00, 0x49, 0x6d,
};

static const uint8_t startup_args_43[5] = {
    0x01, 0x01, 0x02, 0x00, 0x25,
};

static const uint8_t startup_args_44[6] = {
    0x01, 0x02, 0x00, 0x00, 0x49, 0x6d,
};

static const uint8_t startup_args_45[5] = {
    0x01, 0x01, 0x02, 0x00, 0x26,
};

static const uint8_t startup_args_46[6] = {
    0x01, 0x02, 0x00, 0x00, 0x49, 0x6d,
};

static const uint8_t startup_args_47[5] = {
    0x01, 0x01, 0x02, 0x00, 0x27,
};

static const uint8_t startup_args_48[6] = {
    0x01, 0x02, 0x00, 0x00, 0x49, 0x6d,
};

static const uint8_t startup_args_49[5] = {
    0x01, 0x01, 0x02, 0x00, 0x28,
};

static const uint8_t startup_args_50[6] = {
    0x01, 0x02, 0x00, 0x00, 0x49, 0x6d,
};

static const uint8_t startup_args_51[5] = {
    0x01, 0x01, 0x02, 0x00, 0x29,
};

static const uint8_t startup_args_52[6] = {
    0x01, 0x02, 0x00, 0x00, 0x49, 0x6d,
};

static const uint8_t startup_args_53[5] = {
    0x01, 0x01, 0x02, 0x00, 0x2a,
};

static const uint8_t startup_args_54[6] = {
    0x01, 0x02, 0x00, 0x00, 0x49, 0x6d,
};

static const uint8_t startup_args_55[5] = {
    0x01, 0x01, 0x02, 0x00, 0x2b,
};

static const uint8_t startup_args_56[6] = {
    0x01, 0x02, 0x00, 0x00, 0x49, 0x6d,
};

static const uint8_t startup_args_57[5] = {
    0x01, 0x01, 0x02, 0x00, 0x2c,
};

static const uint8_t startup_args_58[6] = {
    0x01, 0x02, 0x00, 0x00, 0x49, 0x6d,
};

static const uint8_t startup_args_59[5] = {
    0x01, 0x01, 0x02, 0x00, 0x2d,
};

static const uint8_t startup_args_60[6] = {
    0x01, 0x02, 0x00, 0x00, 0x49, 0x6d,
};

static const uint8_t startup_args_61[5] = {
    0x01, 0x01, 0x02, 0x00, 0x2e,
};

static const uint8_t startup_args_62[6] = {
    0x01, 0x02, 0x00, 0x00, 0x49, 0x6d,
};

static const uint8_t startup_args_63[5] = {
    0x01, 0x01, 0x02, 0x00, 0x2f,
};

static const uint8_t startup_args_64[6] = {
    0x01, 0x02, 0x00, 0x00, 0x49, 0x6d,
};

static const uint8_t startup_args_65[5] = {
    0x01, 0x01, 0x02, 0x01, 0x20,
};

static const uint8_t startup_args_66[6] = {
    0x01, 0x02, 0x00, 0x00, 0x49, 0x6d,
};

static const uint8_t startup_args_67[5] = {
    0x01, 0x01, 0x02, 0x01, 0x21,
};

static const uint8_t startup_args_68[6] = {
    0x01, 0x02, 0x00, 0x00, 0x49, 0x6d,
};

static const uint8_t startup_args_69[5] = {
    0x01, 0x01, 0x02, 0x01, 0x22,
};

static const uint8_t startup_args_70[6] = {
    0x01, 0x02, 0x00, 0x00, 0x49, 0x6d,
};

static const uint8_t startup_args_71[5] = {
    0x01, 0x01, 0x02, 0x01, 0x23,
};

static const uint8_t startup_args_72[6] = {
    0x01, 0x02, 0x00, 0x00, 0x49, 0x6d,
};

static const uint8_t startup_args_73[5] = {
    0x01, 0x01, 0x02, 0x01, 0x24,
};

static const uint8_t startup_args_74[6] = {
    0x01, 0x02, 0x00, 0x00, 0x49, 0x6d,
};

static const uint8_t startup_args_75[5] = {
    0x01, 0x01, 0x02, 0x01, 0x25,
};

static const uint8_t startup_args_76[6] = {
    0x01, 0x02, 0x00, 0x00, 0x49, 0x6d,
};

static const uint8_t startup_args_77[5] = {
    0x01, 0x01, 0x02, 0x01, 0x26,
};

static const uint8_t startup_args_78[6] = {
    0x01, 0x02, 0x00, 0x00, 0x49, 0x6d,
};

static const uint8_t startup_args_79[5] = {
    0x01, 0x01, 0x02, 0x01, 0x27,
};

static const uint8_t startup_args_80[6] = {
    0x01, 0x02, 0x00, 0x00, 0x49, 0x6d,
};

static const uint8_t startup_args_81[5] = {
    0x01, 0x01, 0x02, 0x01, 0x28,
};

static const uint8_t startup_args_82[6] = {
    0x01, 0x02, 0x00, 0x00, 0x49, 0x6d,
};

static const uint8_t startup_args_83[5] = {
    0x01, 0x01, 0x02, 0x01, 0x29,
};

static const uint8_t startup_args_84[6] = {
    0x01, 0x02, 0x00, 0x00, 0x49, 0x6d,
};

static const uint8_t startup_args_85[5] = {
    0x01, 0x01, 0x02, 0x01, 0x2a,
};

static const uint8_t startup_args_86[6] = {
    0x01, 0x02, 0x00, 0x00, 0x49, 0x6d,
};

static const uint8_t startup_args_87[5] = {
    0x01, 0x01, 0x02, 0x01, 0x2b,
};

static const uint8_t startup_args_88[6] = {
    0x01, 0x02, 0x00, 0x00, 0x49, 0x6d,
};

static const uint8_t startup_args_89[5] = {
    0x01, 0x01, 0x02, 0x01, 0x2c,
};

static const uint8_t startup_args_90[6] = {
    0x01, 0x02, 0x00, 0x00, 0x49, 0x6d,
};

static const uint8_t startup_args_91[5] = {
    0x01, 0x01, 0x02, 0x01, 0x2d,
};

static const uint8_t startup_args_92[6] = {
    0x01, 0x02, 0x00, 0x00, 0x49, 0x6d,
};

static const uint8_t startup_args_93[5] = {
    0x01, 0x01, 0x02, 0x01, 0x2e,
};

static const uint8_t startup_args_94[6] = {
    0x01, 0x02, 0x00, 0x00, 0x49, 0x6d,
};

static const uint8_t startup_args_95[5] = {
    0x01, 0x01, 0x02, 0x01, 0x2f,
};

static const uint8_t startup_args_96[7] = {
    0x01, 0x02, 0x00, 0x00, 0xd8, 0xe9, 0x01,
};

static const uint8_t startup_args_97[7] = {
    0x01, 0x02, 0x00, 0x00, 0xd8, 0xe8, 0x00,
};

static const uint8_t startup_args_98[6] = {
    0x01, 0x02, 0x00, 0x00, 0xd8, 0xe6,
};

static const uint8_t startup_args_99[7] = {
    0x01, 0x02, 0x00, 0x00, 0xd8, 0xe9, 0x01,
};

static const uint8_t startup_args_100[7] = {
    0x01, 0x02, 0x00, 0x00, 0xd8, 0xe8, 0x00,
};

static const uint8_t startup_args_101[6] = {
    0x01, 0x02, 0x00, 0x00, 0xd8, 0xe6,
};

static const uint8_t startup_args_102[1] = {
    0x02,
};

static const uint8_t startup_args_103[1] = {
    0x05,
};

static const uint8_t startup_args_104[24] = {
    0x12, 0x02, 0x00, 0x00, 0x49, 0x00, 0xb0, 0x10, 0xb0, 0x87, 0x61, 0xa3,
    0x5e, 0x40, 0x26, 0xeb, 0xaa, 0xd4, 0x85, 0x6a, 0x8b, 0xb1, 0xcf, 0xa8,
};

static const uint8_t startup_args_105[7] = {
    0x01, 0x02, 0x00, 0x00, 0x7f, 0x87, 0x01,
};

static const uint8_t startup_args_106[7] = {
    0x01, 0x02, 0x00, 0x00, 0xda, 0xae, 0x01,
};

static const uint8_t startup_args_107[7] = {
    0x01, 0x02, 0x00, 0x00, 0xda, 0xb0, 0x00,
};

static const uint8_t startup_args_108[7] = {
    0x01, 0x02, 0x00, 0x00, 0xd8, 0xe9, 0x01,
};

static const uint8_t startup_args_109[7] = {
    0x01, 0x02, 0x00, 0x00, 0xd8, 0xe8, 0x00,
};

static const uint8_t startup_args_110[6] = {
    0x01, 0x02, 0x00, 0x00, 0xd8, 0xe6,
};

static const uint8_t startup_args_111[7] = {
    0x01, 0x02, 0x00, 0x00, 0xd8, 0xe9, 0x01,
};

static const uint8_t startup_args_112[7] = {
    0x01, 0x02, 0x00, 0x00, 0xd8, 0xe8, 0x00,
};

static const uint8_t startup_args_113[6] = {
    0x01, 0x02, 0x00, 0x00, 0xd8, 0xe6,
};

static const uint8_t startup_args_114[1] = {
    0x00,
};

static const uint8_t startup_args_115[7] = {
    0x01, 0x02, 0x00, 0x00, 0xd8, 0xc5, 0x01,
};

static const uint8_t startup_args_116[7] = {
    0x01, 0x02, 0x00, 0x00, 0xd8, 0xc4, 0x01,
};

static const uint8_t startup_args_117[7] = {
    0x01, 0x02, 0x00, 0x00, 0xd8, 0xc3, 0x00,
};

static const uint8_t startup_args_118[7] = {
    0x01, 0x02, 0x00, 0x00, 0xd8, 0xb0, 0x01,
};

static const uint8_t startup_args_119[7] = {
    0x01, 0x02, 0x00, 0x00, 0xd8, 0xb1, 0x01,
};

static const uint8_t startup_args_120[7] = {
    0x01, 0x02, 0x00, 0x00, 0xd8, 0xaf, 0x00,
};

static const uint8_t startup_args_121[7] = {
    0x01, 0x02, 0x00, 0x00, 0xd8, 0xaf, 0x01,
};

static const uint8_t startup_args_122[6] = {
    0x02, 0x02, 0x00, 0x00, 0x49, 0x56,
};

static const uint8_t startup_args_123[6] = {
    0x02, 0x02, 0x00, 0x00, 0x49, 0x56,
};

static const uint8_t startup_args_124[6] = {
    0x02, 0x02, 0x00, 0x00, 0x49, 0x56,
};

static const uint8_t startup_args_125[6] = {
    0x02, 0x02, 0x00, 0x00, 0x49, 0x56,
};

static const uint8_t startup_args_126[6] = {
    0x02, 0x02, 0x00, 0x00, 0x49, 0x56,
};

static const uint8_t startup_args_127[6] = {
    0x02, 0x02, 0x00, 0x00, 0x49, 0x56,
};

static const uint8_t startup_args_128[9] = {
    0x03, 0x02, 0x00, 0x00, 0x49, 0x00, 0xb1, 0x00, 0x0d,
};

static const uint8_t startup_args_129[1] = {
    0x0d,
};

static const uint8_t startup_args_130[1] = {
    0x01,
};

static const uint8_t startup_args_131[7] = {
    0x01, 0x02, 0x00, 0x00, 0x49, 0x53, 0x00,
};

static const uint8_t startup_args_132[7] = {
    0x01, 0x02, 0x00, 0x00, 0x49, 0x65, 0x01,
};

static const uint8_t startup_args_133[6] = {
    0x05, 0x06, 0xd9, 0xd6, 0xef, 0x9a,
};

static const uint8_t startup_args_134[6] = {
    0x02, 0x02, 0x00, 0x00, 0x49, 0x56,
};

static const uint8_t startup_args_135[9] = {
    0x03, 0x02, 0x00, 0x00, 0x49, 0x00, 0xb1, 0x00, 0x05,
};

static const uint8_t startup_args_136[1] = {
    0x05,
};

static const uint8_t startup_args_137[7] = {
    0x01, 0x02, 0x00, 0x00, 0x49, 0x53, 0x00,
};

static const uint8_t startup_args_138[7] = {
    0x01, 0x02, 0x00, 0x00, 0x49, 0x65, 0x01,
};

static const uint8_t startup_args_139[10] = {
    0x09, 0xbe, 0x72, 0x81, 0xfb, 0x10, 0x5b, 0x03, 0x5c, 0xb7,
};

static const uint8_t startup_args_140[6] = {
    0x02, 0x02, 0x00, 0x00, 0x49, 0x56,
};

static const uint8_t startup_args_141[9] = {
    0x03, 0x02, 0x00, 0x00, 0x49, 0x00, 0xb1, 0x00, 0x03,
};

static const uint8_t startup_args_142[1] = {
    0x03,
};

static const uint8_t startup_args_143[6] = {
    0x02, 0x02, 0x00, 0x00, 0x49, 0x56,
};

static const uint8_t startup_args_144[6] = {
    0x02, 0x02, 0x00, 0x00, 0x49, 0x56,
};

static const uint8_t startup_args_145[9] = {
    0x03, 0x02, 0x00, 0x00, 0x49, 0x00, 0xb1, 0x00, 0x3e,
};

static const uint8_t startup_args_146[1] = {
    0x30,
};

static const uint8_t startup_args_147[1] = {
    0x0e,
};

static const uint8_t startup_args_148[7] = {
    0x01, 0x02, 0x00, 0x00, 0x49, 0x53, 0x00,
};

static const uint8_t startup_args_149[7] = {
    0x01, 0x02, 0x00, 0x00, 0x49, 0x65, 0x01,
};

static const uint8_t startup_args_150[10] = {
    0x09, 0xdc, 0x41, 0x3d, 0x18, 0x9a, 0xf0, 0xff, 0x15, 0x52,
};

static const uint8_t startup_args_151[6] = {
    0x02, 0x02, 0x00, 0x00, 0x49, 0x56,
};

static const uint8_t startup_args_152[9] = {
    0x03, 0x02, 0x00, 0x00, 0x49, 0x00, 0xb1, 0x00, 0x03,
};

static const uint8_t startup_args_153[1] = {
    0x03,
};

static const uint8_t startup_args_154[6] = {
    0x02, 0x02, 0x00, 0x00, 0x49, 0x56,
};

static const uint8_t startup_args_155[9] = {
    0x03, 0x02, 0x00, 0x00, 0x49, 0x00, 0xb1, 0x00, 0x14,
};

static const uint8_t startup_args_156[1] = {
    0x14,
};

static const uint8_t startup_args_157[7] = {
    0x01, 0x02, 0x00, 0x00, 0xd8, 0xe9, 0x01,
};

static const uint8_t startup_args_158[7] = {
    0x01, 0x02, 0x00, 0x00, 0xd8, 0xe8, 0x00,
};

static const uint8_t startup_args_159[6] = {
    0x01, 0x02, 0x00, 0x00, 0xd8, 0xe6,
};

static const uint8_t startup_args_160[7] = {
    0x01, 0x02, 0x00, 0x00, 0xd8, 0xe9, 0x01,
};

static const uint8_t startup_args_161[7] = {
    0x01, 0x02, 0x00, 0x00, 0xd8, 0xe8, 0x00,
};

static const uint8_t startup_args_162[6] = {
    0x01, 0x02, 0x00, 0x00, 0xd8, 0xe6,
};

static const uint8_t startup_args_163[24] = {
    0x12, 0x02, 0x00, 0x00, 0x49, 0x00, 0xb0, 0x10, 0x5d, 0x8f, 0x61, 0xa3,
    0xb3, 0x48, 0x26, 0xeb, 0x47, 0xdc, 0x85, 0x6a, 0x66, 0xb9, 0xcf, 0xa8,
};

static const uint8_t startup_args_164[7] = {
    0x01, 0x02, 0x00, 0x00, 0x7f, 0x87, 0x01,
};

static const uint8_t startup_args_165[7] = {
    0x01, 0x02, 0x00, 0x00, 0xda, 0xae, 0x01,
};

static const uint8_t startup_args_166[7] = {
    0x01, 0x02, 0x00, 0x00, 0xda, 0xb0, 0x00,
};

const struct xit_startup_step xit_startup_table[XIT_STARTUP_STEP_COUNT] = {
    {0x00u, 6u, 0u, startup_args_0},
    {0x04u, 5u, 250u, startup_args_1},
    {0x00u, 6u, 1u, startup_args_2},
    {0x04u, 5u, 0u, startup_args_3},
    {0x00u, 6u, 1u, startup_args_4},
    {0x04u, 5u, 0u, startup_args_5},
    {0x00u, 6u, 1u, startup_args_6},
    {0x04u, 5u, 0u, startup_args_7},
    {0x00u, 6u, 1u, startup_args_8},
    {0x04u, 5u, 0u, startup_args_9},
    {0x00u, 6u, 1u, startup_args_10},
    {0x04u, 5u, 0u, startup_args_11},
    {0x00u, 6u, 1u, startup_args_12},
    {0x04u, 5u, 0u, startup_args_13},
    {0x00u, 6u, 1u, startup_args_14},
    {0x04u, 5u, 0u, startup_args_15},
    {0x00u, 6u, 1u, startup_args_16},
    {0x04u, 5u, 0u, startup_args_17},
    {0x00u, 6u, 1u, startup_args_18},
    {0x04u, 5u, 0u, startup_args_19},
    {0x00u, 6u, 1u, startup_args_20},
    {0x04u, 5u, 0u, startup_args_21},
    {0x00u, 6u, 1u, startup_args_22},
    {0x04u, 5u, 0u, startup_args_23},
    {0x00u, 6u, 1u, startup_args_24},
    {0x04u, 5u, 0u, startup_args_25},
    {0x00u, 6u, 1u, startup_args_26},
    {0x04u, 5u, 0u, startup_args_27},
    {0x00u, 6u, 1u, startup_args_28},
    {0x04u, 5u, 0u, startup_args_29},
    {0x00u, 6u, 1u, startup_args_30},
    {0x04u, 5u, 0u, startup_args_31},
    {0x00u, 6u, 1u, startup_args_32},
    {0x04u, 5u, 0u, startup_args_33},
    {0x00u, 6u, 1u, startup_args_34},
    {0x04u, 5u, 0u, startup_args_35},
    {0x00u, 6u, 1u, startup_args_36},
    {0x04u, 5u, 0u, startup_args_37},
    {0x00u, 6u, 1u, startup_args_38},
    {0x04u, 5u, 0u, startup_args_39},
    {0x00u, 6u, 1u, startup_args_40},
    {0x04u, 5u, 0u, startup_args_41},
    {0x00u, 6u, 1u, startup_args_42},
    {0x04u, 5u, 0u, startup_args_43},
    {0x00u, 6u, 1u, startup_args_44},
    {0x04u, 5u, 0u, startup_args_45},
    {0x00u, 6u, 1u, startup_args_46},
    {0x04u, 5u, 0u, startup_args_47},
    {0x00u, 6u, 1u, startup_args_48},
    {0x04u, 5u, 0u, startup_args_49},
    {0x00u, 6u, 1u, startup_args_50},
    {0x04u, 5u, 0u, startup_args_51},
    {0x00u, 6u, 1u, startup_args_52},
    {0x04u, 5u, 0u, startup_args_53},
    {0x00u, 6u, 1u, startup_args_54},
    {0x04u, 5u, 0u, startup_args_55},
    {0x00u, 6u, 1u, startup_args_56},
    {0x04u, 5u, 0u, startup_args_57},
    {0x00u, 6u, 1u, startup_args_58},
    {0x04u, 5u, 0u, startup_args_59},
    {0x00u, 6u, 1u, startup_args_60},
    {0x04u, 5u, 0u, startup_args_61},
    {0x00u, 6u, 1u, startup_args_62},
    {0x04u, 5u, 0u, startup_args_63},
    {0x00u, 6u, 1u, startup_args_64},
    {0x04u, 5u, 0u, startup_args_65},
    {0x00u, 6u, 1u, startup_args_66},
    {0x04u, 5u, 0u, startup_args_67},
    {0x00u, 6u, 1u, startup_args_68},
    {0x04u, 5u, 0u, startup_args_69},
    {0x00u, 6u, 1u, startup_args_70},
    {0x04u, 5u, 0u, startup_args_71},
    {0x00u, 6u, 1u, startup_args_72},
    {0x04u, 5u, 0u, startup_args_73},
    {0x00u, 6u, 1u, startup_args_74},
    {0x04u, 5u, 0u, startup_args_75},
    {0x00u, 6u, 1u, startup_args_76},
    {0x04u, 5u, 0u, startup_args_77},
    {0x00u, 6u, 1u, startup_args_78},
    {0x04u, 5u, 0u, startup_args_79},
    {0x00u, 6u, 1u, startup_args_80},
    {0x04u, 5u, 0u, startup_args_81},
    {0x00u, 6u, 1u, startup_args_82},
    {0x04u, 5u, 0u, startup_args_83},
    {0x00u, 6u, 1u, startup_args_84},
    {0x04u, 5u, 0u, startup_args_85},
    {0x00u, 6u, 1u, startup_args_86},
    {0x04u, 5u, 0u, startup_args_87},
    {0x00u, 6u, 1u, startup_args_88},
    {0x04u, 5u, 0u, startup_args_89},
    {0x00u, 6u, 1u, startup_args_90},
    {0x04u, 5u, 0u, startup_args_91},
    {0x00u, 6u, 1u, startup_args_92},
    {0x04u, 5u, 0u, startup_args_93},
    {0x00u, 6u, 1u, startup_args_94},
    {0x04u, 5u, 0u, startup_args_95},
    {0x01u, 7u, 1u, startup_args_96},
    {0x01u, 7u, 0u, startup_args_97},
    {0x00u, 6u, 0u, startup_args_98},
    {0x01u, 7u, 0u, startup_args_99},
    {0x01u, 7u, 0u, startup_args_100},
    {0x00u, 6u, 0u, startup_args_101},
    {0x37u, 1u, 54u, startup_args_102},
    {0x37u, 1u, 0u, startup_args_103},
    {0x01u, 24u, 0u, startup_args_104},
    {0x01u, 7u, 6u, startup_args_105},
    {0x01u, 7u, 0u, startup_args_106},
    {0x01u, 7u, 0u, startup_args_107},
    {0x01u, 7u, 43u, startup_args_108},
    {0x01u, 7u, 0u, startup_args_109},
    {0x00u, 6u, 0u, startup_args_110},
    {0x01u, 7u, 0u, startup_args_111},
    {0x01u, 7u, 0u, startup_args_112},
    {0x00u, 6u, 0u, startup_args_113},
    {0x35u, 1u, 0u, startup_args_114},
    {0x01u, 7u, 0u, startup_args_115},
    {0x01u, 7u, 0u, startup_args_116},
    {0x01u, 7u, 0u, startup_args_117},
    {0x01u, 7u, 33u, startup_args_118},
    {0x01u, 7u, 0u, startup_args_119},
    {0x01u, 7u, 0u, startup_args_120},
    {0x01u, 7u, 15u, startup_args_121},
    {0x00u, 6u, 29u, startup_args_122},
    {0x00u, 6u, 21u, startup_args_123},
    {0x00u, 6u, 23u, startup_args_124},
    {0x00u, 6u, 21u, startup_args_125},
    {0x00u, 6u, 34u, startup_args_126},
    {0x00u, 6u, 32u, startup_args_127},
    {0x01u, 9u, 0u, startup_args_128},
    {0x33u, 1u, 0u, startup_args_129},
    {0x35u, 1u, 1u, startup_args_130},
    {0x01u, 7u, 0u, startup_args_131},
    {0x01u, 7u, 0u, startup_args_132},
    {0x34u, 6u, 0u, startup_args_133},
    {0x00u, 6u, 29u, startup_args_134},
    {0x01u, 9u, 0u, startup_args_135},
    {0x33u, 1u, 0u, startup_args_136},
    {0x01u, 7u, 1u, startup_args_137},
    {0x01u, 7u, 0u, startup_args_138},
    {0x34u, 10u, 0u, startup_args_139},
    {0x00u, 6u, 30u, startup_args_140},
    {0x01u, 9u, 0u, startup_args_141},
    {0x33u, 1u, 0u, startup_args_142},
    {0x00u, 6u, 31u, startup_args_143},
    {0x00u, 6u, 31u, startup_args_144},
    {0x01u, 9u, 0u, startup_args_145},
    {0x33u, 1u, 0u, startup_args_146},
    {0x33u, 1u, 2u, startup_args_147},
    {0x01u, 7u, 1u, startup_args_148},
    {0x01u, 7u, 0u, startup_args_149},
    {0x34u, 10u, 0u, startup_args_150},
    {0x00u, 6u, 43u, startup_args_151},
    {0x01u, 9u, 0u, startup_args_152},
    {0x33u, 1u, 0u, startup_args_153},
    {0x00u, 6u, 31u, startup_args_154},
    {0x01u, 9u, 0u, startup_args_155},
    {0x33u, 1u, 0u, startup_args_156},
    {0x01u, 7u, 250u, startup_args_157},
    {0x01u, 7u, 0u, startup_args_158},
    {0x00u, 6u, 0u, startup_args_159},
    {0x01u, 7u, 250u, startup_args_160},
    {0x01u, 7u, 0u, startup_args_161},
    {0x00u, 6u, 0u, startup_args_162},
    {0x01u, 24u, 142u, startup_args_163},
    {0x01u, 7u, 6u, startup_args_164},
    {0x01u, 7u, 0u, startup_args_165},
    {0x01u, 7u, 0u, startup_args_166},
};

/* BRIEF-CCP6 E1: the full-delay variant. The step order, the
 * command byte, the argument bytes and the arg arrays are the
 * capped table's (asserted equal at generation time), so the two
 * tables cannot disagree on a payload byte: the experiment's one
 * variable is delay_ms, and these values are honoured as written
 * because the replay path adds no cap. */
const struct xit_startup_step
xit_startup_table_fulldelay[XIT_STARTUP_FULLDELAY_STEP_COUNT] = {
    {0x00u, 6u, 0u, startup_args_0},
    {0x04u, 5u, 5009u, startup_args_1},
    {0x00u, 6u, 1u, startup_args_2},
    {0x04u, 5u, 0u, startup_args_3},
    {0x00u, 6u, 1u, startup_args_4},
    {0x04u, 5u, 0u, startup_args_5},
    {0x00u, 6u, 1u, startup_args_6},
    {0x04u, 5u, 0u, startup_args_7},
    {0x00u, 6u, 1u, startup_args_8},
    {0x04u, 5u, 0u, startup_args_9},
    {0x00u, 6u, 1u, startup_args_10},
    {0x04u, 5u, 0u, startup_args_11},
    {0x00u, 6u, 1u, startup_args_12},
    {0x04u, 5u, 0u, startup_args_13},
    {0x00u, 6u, 1u, startup_args_14},
    {0x04u, 5u, 0u, startup_args_15},
    {0x00u, 6u, 1u, startup_args_16},
    {0x04u, 5u, 0u, startup_args_17},
    {0x00u, 6u, 1u, startup_args_18},
    {0x04u, 5u, 0u, startup_args_19},
    {0x00u, 6u, 1u, startup_args_20},
    {0x04u, 5u, 0u, startup_args_21},
    {0x00u, 6u, 1u, startup_args_22},
    {0x04u, 5u, 0u, startup_args_23},
    {0x00u, 6u, 1u, startup_args_24},
    {0x04u, 5u, 0u, startup_args_25},
    {0x00u, 6u, 1u, startup_args_26},
    {0x04u, 5u, 0u, startup_args_27},
    {0x00u, 6u, 1u, startup_args_28},
    {0x04u, 5u, 0u, startup_args_29},
    {0x00u, 6u, 1u, startup_args_30},
    {0x04u, 5u, 0u, startup_args_31},
    {0x00u, 6u, 1u, startup_args_32},
    {0x04u, 5u, 0u, startup_args_33},
    {0x00u, 6u, 1u, startup_args_34},
    {0x04u, 5u, 0u, startup_args_35},
    {0x00u, 6u, 1u, startup_args_36},
    {0x04u, 5u, 0u, startup_args_37},
    {0x00u, 6u, 1u, startup_args_38},
    {0x04u, 5u, 0u, startup_args_39},
    {0x00u, 6u, 1u, startup_args_40},
    {0x04u, 5u, 0u, startup_args_41},
    {0x00u, 6u, 1u, startup_args_42},
    {0x04u, 5u, 0u, startup_args_43},
    {0x00u, 6u, 1u, startup_args_44},
    {0x04u, 5u, 0u, startup_args_45},
    {0x00u, 6u, 1u, startup_args_46},
    {0x04u, 5u, 0u, startup_args_47},
    {0x00u, 6u, 1u, startup_args_48},
    {0x04u, 5u, 0u, startup_args_49},
    {0x00u, 6u, 1u, startup_args_50},
    {0x04u, 5u, 0u, startup_args_51},
    {0x00u, 6u, 1u, startup_args_52},
    {0x04u, 5u, 0u, startup_args_53},
    {0x00u, 6u, 1u, startup_args_54},
    {0x04u, 5u, 0u, startup_args_55},
    {0x00u, 6u, 1u, startup_args_56},
    {0x04u, 5u, 0u, startup_args_57},
    {0x00u, 6u, 1u, startup_args_58},
    {0x04u, 5u, 0u, startup_args_59},
    {0x00u, 6u, 1u, startup_args_60},
    {0x04u, 5u, 0u, startup_args_61},
    {0x00u, 6u, 1u, startup_args_62},
    {0x04u, 5u, 0u, startup_args_63},
    {0x00u, 6u, 1u, startup_args_64},
    {0x04u, 5u, 0u, startup_args_65},
    {0x00u, 6u, 1u, startup_args_66},
    {0x04u, 5u, 0u, startup_args_67},
    {0x00u, 6u, 1u, startup_args_68},
    {0x04u, 5u, 0u, startup_args_69},
    {0x00u, 6u, 1u, startup_args_70},
    {0x04u, 5u, 0u, startup_args_71},
    {0x00u, 6u, 1u, startup_args_72},
    {0x04u, 5u, 0u, startup_args_73},
    {0x00u, 6u, 1u, startup_args_74},
    {0x04u, 5u, 0u, startup_args_75},
    {0x00u, 6u, 1u, startup_args_76},
    {0x04u, 5u, 0u, startup_args_77},
    {0x00u, 6u, 1u, startup_args_78},
    {0x04u, 5u, 0u, startup_args_79},
    {0x00u, 6u, 1u, startup_args_80},
    {0x04u, 5u, 0u, startup_args_81},
    {0x00u, 6u, 1u, startup_args_82},
    {0x04u, 5u, 0u, startup_args_83},
    {0x00u, 6u, 1u, startup_args_84},
    {0x04u, 5u, 0u, startup_args_85},
    {0x00u, 6u, 1u, startup_args_86},
    {0x04u, 5u, 0u, startup_args_87},
    {0x00u, 6u, 1u, startup_args_88},
    {0x04u, 5u, 0u, startup_args_89},
    {0x00u, 6u, 1u, startup_args_90},
    {0x04u, 5u, 0u, startup_args_91},
    {0x00u, 6u, 1u, startup_args_92},
    {0x04u, 5u, 0u, startup_args_93},
    {0x00u, 6u, 1u, startup_args_94},
    {0x04u, 5u, 0u, startup_args_95},
    {0x01u, 7u, 1u, startup_args_96},
    {0x01u, 7u, 0u, startup_args_97},
    {0x00u, 6u, 0u, startup_args_98},
    {0x01u, 7u, 0u, startup_args_99},
    {0x01u, 7u, 0u, startup_args_100},
    {0x00u, 6u, 0u, startup_args_101},
    {0x37u, 1u, 54u, startup_args_102},
    {0x37u, 1u, 0u, startup_args_103},
    {0x01u, 24u, 0u, startup_args_104},
    {0x01u, 7u, 6u, startup_args_105},
    {0x01u, 7u, 0u, startup_args_106},
    {0x01u, 7u, 0u, startup_args_107},
    {0x01u, 7u, 43u, startup_args_108},
    {0x01u, 7u, 0u, startup_args_109},
    {0x00u, 6u, 0u, startup_args_110},
    {0x01u, 7u, 0u, startup_args_111},
    {0x01u, 7u, 0u, startup_args_112},
    {0x00u, 6u, 0u, startup_args_113},
    {0x35u, 1u, 0u, startup_args_114},
    {0x01u, 7u, 0u, startup_args_115},
    {0x01u, 7u, 0u, startup_args_116},
    {0x01u, 7u, 0u, startup_args_117},
    {0x01u, 7u, 33u, startup_args_118},
    {0x01u, 7u, 0u, startup_args_119},
    {0x01u, 7u, 0u, startup_args_120},
    {0x01u, 7u, 15u, startup_args_121},
    {0x00u, 6u, 29u, startup_args_122},
    {0x00u, 6u, 21u, startup_args_123},
    {0x00u, 6u, 23u, startup_args_124},
    {0x00u, 6u, 21u, startup_args_125},
    {0x00u, 6u, 34u, startup_args_126},
    {0x00u, 6u, 32u, startup_args_127},
    {0x01u, 9u, 0u, startup_args_128},
    {0x33u, 1u, 0u, startup_args_129},
    {0x35u, 1u, 1u, startup_args_130},
    {0x01u, 7u, 0u, startup_args_131},
    {0x01u, 7u, 0u, startup_args_132},
    {0x34u, 6u, 0u, startup_args_133},
    {0x00u, 6u, 29u, startup_args_134},
    {0x01u, 9u, 0u, startup_args_135},
    {0x33u, 1u, 0u, startup_args_136},
    {0x01u, 7u, 1u, startup_args_137},
    {0x01u, 7u, 0u, startup_args_138},
    {0x34u, 10u, 0u, startup_args_139},
    {0x00u, 6u, 30u, startup_args_140},
    {0x01u, 9u, 0u, startup_args_141},
    {0x33u, 1u, 0u, startup_args_142},
    {0x00u, 6u, 31u, startup_args_143},
    {0x00u, 6u, 31u, startup_args_144},
    {0x01u, 9u, 0u, startup_args_145},
    {0x33u, 1u, 0u, startup_args_146},
    {0x33u, 1u, 2u, startup_args_147},
    {0x01u, 7u, 1u, startup_args_148},
    {0x01u, 7u, 0u, startup_args_149},
    {0x34u, 10u, 0u, startup_args_150},
    {0x00u, 6u, 43u, startup_args_151},
    {0x01u, 9u, 0u, startup_args_152},
    {0x33u, 1u, 0u, startup_args_153},
    {0x00u, 6u, 31u, startup_args_154},
    {0x01u, 9u, 0u, startup_args_155},
    {0x33u, 1u, 0u, startup_args_156},
    {0x01u, 7u, 551u, startup_args_157},
    {0x01u, 7u, 0u, startup_args_158},
    {0x00u, 6u, 0u, startup_args_159},
    {0x01u, 7u, 631u, startup_args_160},
    {0x01u, 7u, 0u, startup_args_161},
    {0x00u, 6u, 0u, startup_args_162},
    {0x01u, 24u, 142u, startup_args_163},
    {0x01u, 7u, 6u, startup_args_164},
    {0x01u, 7u, 0u, startup_args_165},
    {0x01u, 7u, 0u, startup_args_166},
};
