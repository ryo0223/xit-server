/* GENERATED FILE - do not edit.
 * generator : tools/gen_tables.py 1.0.0
 * table     : per-band pre-tune demod block (BRIEF-CCP3, CCP3-ANALYSIS)
 * source    : artifacts/ccp3-pretune-terrestrial.txt, artifacts/ccp3-pretune-satellite.txt
 * capture   : app 229-807, bs-capture 230-716, bs102 230-702 demod subsequence (REGW + REGR + XDATA; B-CAS and doorbell removed)
 * note      : events are replayed in artifact order; the REGR values in the artifacts are capture evidence and are discarded at run time
 * note      : no delays; the block runs before the run-up, on a cold tune only (retune policy out of scope)
 */

#include "xit_generated.h"

static const uint8_t terr_pretune_0[1] = {
    0x00,
};

static const uint8_t terr_pretune_1[1] = {
    0x01,
};

static const uint8_t terr_pretune_2[1] = {
    0x01,
};

static const uint8_t terr_pretune_3[1] = {
    0x1f,
};

static const uint8_t terr_pretune_4[2] = {
    0x00, 0x00,
};

static const uint8_t terr_pretune_5[1] = {
    0x01,
};

static const uint8_t terr_pretune_6[1] = {
    0xfb,
};

static const uint8_t terr_pretune_7[1] = {
    0x00,
};

static const uint8_t terr_pretune_9[1] = {
    0x01,
};

static const uint8_t terr_pretune_10[1] = {
    0xfd,
};

static const uint8_t terr_pretune_11[1] = {
    0x00,
};

static const uint8_t terr_pretune_13[2] = {
    0x00, 0x00,
};

static const uint8_t terr_pretune_14[2] = {
    0x10, 0x01,
};

static const uint8_t terr_pretune_15[2] = {
    0x18, 0x01,
};

static const uint8_t terr_pretune_16[2] = {
    0x28, 0x13,
};

static const uint8_t terr_pretune_17[2] = {
    0x17, 0x01,
};

static const uint8_t terr_pretune_18[2] = {
    0x1d, 0x00,
};

static const uint8_t terr_pretune_19[2] = {
    0x14, 0x01,
};

static const uint8_t terr_pretune_20[2] = {
    0x1c, 0x03,
};

static const uint8_t terr_pretune_21[2] = {
    0x50, 0x00,
};

static const uint8_t terr_pretune_22[2] = {
    0x10, 0x00,
};

static const uint8_t terr_pretune_23[2] = {
    0x00, 0x00,
};

static const uint8_t terr_pretune_24[2] = {
    0x1a, 0x01,
};

static const uint8_t terr_pretune_25[2] = {
    0x00, 0x00,
};

static const uint8_t terr_pretune_26[2] = {
    0x1a, 0x01,
};

static const uint8_t terr_pretune_27[2] = {
    0x08, 0x01,
};

static const uint8_t terr_pretune_28[1] = {
    0x01,
};

static const uint8_t terr_pretune_29[1] = {
    0x7f,
};

static const uint8_t terr_pretune_30[1] = {
    0x00,
};

static const uint8_t terr_pretune_32[2] = {
    0x01, 0x00,
};

static const uint8_t terr_pretune_33[2] = {
    0x67, 0x00,
};

static const uint8_t terr_pretune_34[2] = {
    0x43, 0xc0,
};

static const uint8_t terr_pretune_35[4] = {
    0x5e, 0x15, 0x00, 0x00,
};

static const uint8_t terr_pretune_36[2] = {
    0x0c, 0x14,
};

static const uint8_t terr_pretune_37[4] = {
    0x79, 0x9e, 0x00, 0x00,
};

static const uint8_t terr_pretune_38[4] = {
    0x99, 0xa9, 0x01, 0x00,
};

static const uint8_t terr_pretune_39[21] = {
    0x81, 0x18, 0x84, 0xb0, 0x83, 0x00, 0x00, 0x84, 0x40, 0x10, 0x00, 0x45,
    0x75, 0x01, 0x00, 0x00, 0x00, 0x0a, 0x0c, 0x3f, 0x00,
};

static const uint8_t terr_pretune_40[3] = {
    0x22, 0x00, 0x08,
};

static const uint8_t terr_pretune_41[2] = {
    0x46, 0x00,
};

static const uint8_t terr_pretune_42[1] = {
    0x01,
};

static const uint8_t terr_pretune_43[1] = {
    0x1a,
};

static const uint8_t terr_pretune_44[1] = {
    0x00,
};

static const uint8_t terr_pretune_46[3] = {
    0x17, 0x7f, 0x06,
};

static const uint8_t terr_pretune_47[1] = {
    0x01,
};

static const uint8_t terr_pretune_48[1] = {
    0x19,
};

static const uint8_t terr_pretune_49[1] = {
    0x00,
};

static const uint8_t terr_pretune_51[2] = {
    0x79, 0x9e,
};

static const uint8_t terr_pretune_52[2] = {
    0x74, 0x02,
};

static const uint8_t terr_pretune_53[2] = {
    0xa0, 0x00,
};

static const uint8_t terr_pretune_54[2] = {
    0x88, 0x00,
};

static const uint8_t terr_pretune_55[2] = {
    0x87, 0x80,
};

static const uint8_t terr_pretune_56[2] = {
    0x80, 0x01,
};

static const uint8_t terr_pretune_57[3] = {
    0x41, 0x00, 0x00,
};

static const uint8_t terr_pretune_58[7] = {
    0x45, 0x0a, 0x00, 0x00, 0x11, 0x00, 0x03,
};

static const uint8_t terr_pretune_59[3] = {
    0xa6, 0x66, 0x08,
};

static const uint8_t terr_pretune_60[2] = {
    0x1e, 0xa0,
};

static const uint8_t terr_pretune_61[2] = {
    0x08, 0x00,
};

static const uint8_t terr_pretune_62[2] = {
    0x00, 0x00,
};

static const uint8_t terr_pretune_63[1] = {
    0x01,
};

static const uint8_t terr_pretune_64[1] = {
    0xc4,
};

static const uint8_t terr_pretune_65[1] = {
    0x00,
};

static const uint8_t terr_pretune_67[2] = {
    0xc4, 0xa9,
};

static const uint8_t terr_pretune_68[2] = {
    0x00, 0x00,
};

static const uint8_t terr_pretune_69[1] = {
    0x01,
};

static const uint8_t terr_pretune_70[1] = {
    0xc4,
};

static const uint8_t terr_pretune_71[1] = {
    0x00,
};

static const uint8_t terr_pretune_73[2] = {
    0xc4, 0xa1,
};

static const uint8_t terr_pretune_74[2] = {
    0x00, 0xa0,
};

static const uint8_t terr_pretune_75[1] = {
    0x01,
};

static const uint8_t terr_pretune_76[1] = {
    0xb9,
};

static const uint8_t terr_pretune_77[1] = {
    0x00,
};

static const uint8_t terr_pretune_79[2] = {
    0xb9, 0x01,
};

static const uint8_t terr_pretune_80[2] = {
    0x00, 0x00,
};

static const uint8_t terr_pretune_81[1] = {
    0x01,
};

static const uint8_t terr_pretune_82[1] = {
    0xc4,
};

static const uint8_t terr_pretune_83[1] = {
    0x00,
};

static const uint8_t terr_pretune_85[1] = {
    0x01,
};

static const uint8_t terr_pretune_86[1] = {
    0xd3,
};

static const uint8_t terr_pretune_87[1] = {
    0x00,
};

static const uint8_t terr_pretune_89[2] = {
    0xd3, 0x01,
};

static const uint8_t terr_pretune_90[1] = {
    0x01,
};

static const uint8_t terr_pretune_91[1] = {
    0xde,
};

static const uint8_t terr_pretune_92[1] = {
    0x00,
};

static const uint8_t terr_pretune_94[2] = {
    0xde, 0x00,
};

static const uint8_t terr_pretune_95[1] = {
    0x01,
};

static const uint8_t terr_pretune_96[1] = {
    0xda,
};

static const uint8_t terr_pretune_97[1] = {
    0x00,
};

static const uint8_t terr_pretune_99[2] = {
    0xda, 0x00,
};

static const uint8_t terr_pretune_100[1] = {
    0x01,
};

static const uint8_t terr_pretune_101[1] = {
    0xc4,
};

static const uint8_t terr_pretune_102[1] = {
    0x00,
};

static const uint8_t terr_pretune_104[2] = {
    0xc4, 0xa2,
};

static const uint8_t terr_pretune_105[1] = {
    0x01,
};

static const uint8_t terr_pretune_106[1] = {
    0xd1,
};

static const uint8_t terr_pretune_107[1] = {
    0x00,
};

static const uint8_t terr_pretune_109[2] = {
    0xd1, 0x02,
};

static const uint8_t terr_pretune_110[2] = {
    0xd9, 0x10,
};

static const uint8_t terr_pretune_111[2] = {
    0x32, 0x00,
};

static const uint8_t terr_pretune_112[2] = {
    0x33, 0x00,
};

static const uint8_t terr_pretune_113[2] = {
    0x32, 0x01,
};

static const uint8_t terr_pretune_114[2] = {
    0x00, 0x01,
};

static const uint8_t terr_pretune_115[1] = {
    0x01,
};

static const uint8_t terr_pretune_116[1] = {
    0xe7,
};

static const uint8_t terr_pretune_117[1] = {
    0x00,
};

static const uint8_t terr_pretune_119[2] = {
    0xe7, 0x01,
};

static const uint8_t terr_pretune_120[2] = {
    0x00, 0x10,
};

static const uint8_t terr_pretune_121[1] = {
    0x01,
};

static const uint8_t terr_pretune_122[1] = {
    0x66,
};

static const uint8_t terr_pretune_123[1] = {
    0x00,
};

static const uint8_t terr_pretune_125[2] = {
    0x66, 0x01,
};

static const uint8_t terr_pretune_126[2] = {
    0x00, 0x40,
};

static const uint8_t terr_pretune_127[1] = {
    0x01,
};

static const uint8_t terr_pretune_128[1] = {
    0x66,
};

static const uint8_t terr_pretune_129[1] = {
    0x00,
};

static const uint8_t terr_pretune_131[2] = {
    0x66, 0x01,
};

static const uint8_t terr_pretune_132[2] = {
    0x00, 0x00,
};

static const uint8_t terr_pretune_133[2] = {
    0x17, 0x06,
};

static const uint8_t terr_pretune_134[2] = {
    0x00, 0x00,
};

static const uint8_t terr_pretune_135[2] = {
    0xa9, 0x00,
};

static const uint8_t terr_pretune_136[2] = {
    0x2c, 0x01,
};

static const uint8_t terr_pretune_137[2] = {
    0x4b, 0x74,
};

static const uint8_t terr_pretune_138[2] = {
    0x49, 0x00,
};

static const uint8_t terr_pretune_139[2] = {
    0x18, 0x00,
};

static const uint8_t terr_pretune_140[2] = {
    0x00, 0x11,
};

static const uint8_t terr_pretune_141[2] = {
    0x6a, 0x50,
};

static const uint8_t terr_pretune_142[2] = {
    0x00, 0x10,
};

static const uint8_t terr_pretune_143[2] = {
    0xa5, 0x01,
};

static const uint8_t terr_pretune_144[2] = {
    0x00, 0x00,
};

static const uint8_t terr_pretune_145[3] = {
    0xce, 0x00, 0x00,
};

static const uint8_t terr_pretune_146[2] = {
    0x00, 0x10,
};

static const uint8_t terr_pretune_147[2] = {
    0x69, 0x04,
};

static const uint8_t terr_pretune_148[2] = {
    0x6b, 0x03,
};

static const uint8_t terr_pretune_149[2] = {
    0x9d, 0x50,
};

static const uint8_t terr_pretune_150[2] = {
    0xd3, 0x06,
};

static const uint8_t terr_pretune_151[2] = {
    0xed, 0x00,
};

static const uint8_t terr_pretune_152[2] = {
    0xe2, 0xce,
};

static const uint8_t terr_pretune_153[2] = {
    0xf2, 0x13,
};

static const uint8_t terr_pretune_154[2] = {
    0xde, 0x2e,
};

static const uint8_t terr_pretune_155[2] = {
    0x00, 0x15,
};

static const uint8_t terr_pretune_156[2] = {
    0xde, 0x02,
};

static const uint8_t terr_pretune_157[2] = {
    0x00, 0x17,
};

static const uint8_t terr_pretune_158[3] = {
    0x38, 0x00, 0x03,
};

static const uint8_t terr_pretune_159[2] = {
    0x00, 0x1e,
};

static const uint8_t terr_pretune_160[2] = {
    0x73, 0x68,
};

static const uint8_t terr_pretune_161[2] = {
    0x00, 0x63,
};

static const uint8_t terr_pretune_162[2] = {
    0x81, 0x00,
};

static const uint8_t terr_pretune_163[2] = {
    0x00, 0x11,
};

static const uint8_t terr_pretune_164[4] = {
    0x33, 0x00, 0x03, 0x3b,
};

static const uint8_t terr_pretune_165[2] = {
    0x00, 0x60,
};

static const uint8_t terr_pretune_166[3] = {
    0xa8, 0xb7, 0x1b,
};

static const uint8_t terr_pretune_167[2] = {
    0x00, 0x10,
};

static const uint8_t terr_pretune_168[6] = {
    0x9f, 0x17, 0xa0, 0x00, 0x00, 0x00,
};

static const uint8_t terr_pretune_169[15] = {
    0xa6, 0x31, 0xa8, 0x29, 0x9b, 0x27, 0x9c, 0x28, 0x9e, 0x29, 0xa4, 0x29,
    0xa2, 0x29, 0xa8,
};

static const uint8_t terr_pretune_170[4] = {
    0xb6, 0x12, 0xee, 0xef,
};

static const uint8_t terr_pretune_171[2] = {
    0xd7, 0x04,
};

static const uint8_t terr_pretune_172[3] = {
    0xd9, 0x1f, 0x79,
};

static const uint8_t terr_pretune_173[2] = {
    0x00, 0x12,
};

static const uint8_t terr_pretune_174[2] = {
    0x71, 0x07,
};

static const uint8_t terr_pretune_175[2] = {
    0x00, 0x15,
};

static const uint8_t terr_pretune_176[2] = {
    0xbe, 0x02,
};

static const uint8_t terr_pretune_177[2] = {
    0x00, 0x00,
};

static const uint8_t terr_pretune_178[1] = {
    0x01,
};

static const uint8_t terr_pretune_179[1] = {
    0x80,
};

static const uint8_t terr_pretune_180[1] = {
    0x00,
};

static const uint8_t terr_pretune_182[2] = {
    0x80, 0x28,
};

static const uint8_t terr_pretune_183[2] = {
    0x00, 0x00,
};

const struct xit_pretune_step xit_terr_pretune_table[XIT_TERR_PRETUNE_STEP_COUNT] = {
    {XIT_PRETUNE_XDATA, 0xd8b7u, 1u, terr_pretune_0},
    {XIT_PRETUNE_XDATA, 0xd8bbu, 1u, terr_pretune_1},
    {XIT_PRETUNE_XDATA, 0xd8b7u, 1u, terr_pretune_2},
    {XIT_PRETUNE_XDATA, 0xda5au, 1u, terr_pretune_3},
    {XIT_PRETUNE_REGW, 0x03ccu, 2u, terr_pretune_4},
    {XIT_PRETUNE_XDATA, 0xf424u, 1u, terr_pretune_5},
    {XIT_PRETUNE_REGW, 0x03ccu, 1u, terr_pretune_6},
    {XIT_PRETUNE_XDATA, 0xf424u, 1u, terr_pretune_7},
    {XIT_PRETUNE_REGR, 0x03ccu, 1u, NULL},
    {XIT_PRETUNE_XDATA, 0xf424u, 1u, terr_pretune_9},
    {XIT_PRETUNE_REGW, 0x03ccu, 1u, terr_pretune_10},
    {XIT_PRETUNE_XDATA, 0xf424u, 1u, terr_pretune_11},
    {XIT_PRETUNE_REGR, 0x03ccu, 1u, NULL},
    {XIT_PRETUNE_REGW, 0x03ccu, 2u, terr_pretune_13},
    {XIT_PRETUNE_REGW, 0x03ccu, 2u, terr_pretune_14},
    {XIT_PRETUNE_REGW, 0x03ccu, 2u, terr_pretune_15},
    {XIT_PRETUNE_REGW, 0x03ccu, 2u, terr_pretune_16},
    {XIT_PRETUNE_REGW, 0x03ccu, 2u, terr_pretune_17},
    {XIT_PRETUNE_REGW, 0x03ccu, 2u, terr_pretune_18},
    {XIT_PRETUNE_REGW, 0x03ccu, 2u, terr_pretune_19},
    {XIT_PRETUNE_REGW, 0x03ccu, 2u, terr_pretune_20},
    {XIT_PRETUNE_REGW, 0x03ccu, 2u, terr_pretune_21},
    {XIT_PRETUNE_REGW, 0x03ccu, 2u, terr_pretune_22},
    {XIT_PRETUNE_REGW, 0x03ccu, 2u, terr_pretune_23},
    {XIT_PRETUNE_REGW, 0x03ccu, 2u, terr_pretune_24},
    {XIT_PRETUNE_REGW, 0x03ccu, 2u, terr_pretune_25},
    {XIT_PRETUNE_REGW, 0x03ccu, 2u, terr_pretune_26},
    {XIT_PRETUNE_REGW, 0x03ccu, 2u, terr_pretune_27},
    {XIT_PRETUNE_XDATA, 0xf424u, 1u, terr_pretune_28},
    {XIT_PRETUNE_REGW, 0x03c0u, 1u, terr_pretune_29},
    {XIT_PRETUNE_XDATA, 0xf424u, 1u, terr_pretune_30},
    {XIT_PRETUNE_REGR, 0x03c0u, 1u, NULL},
    {XIT_PRETUNE_REGW, 0x03c0u, 2u, terr_pretune_32},
    {XIT_PRETUNE_REGW, 0x03c0u, 2u, terr_pretune_33},
    {XIT_PRETUNE_REGW, 0x03c0u, 2u, terr_pretune_34},
    {XIT_PRETUNE_REGW, 0x03c0u, 4u, terr_pretune_35},
    {XIT_PRETUNE_REGW, 0x03c0u, 2u, terr_pretune_36},
    {XIT_PRETUNE_REGW, 0x03c0u, 4u, terr_pretune_37},
    {XIT_PRETUNE_REGW, 0x03c0u, 4u, terr_pretune_38},
    {XIT_PRETUNE_REGW, 0x03c0u, 21u, terr_pretune_39},
    {XIT_PRETUNE_REGW, 0x03c0u, 3u, terr_pretune_40},
    {XIT_PRETUNE_REGW, 0x03c0u, 2u, terr_pretune_41},
    {XIT_PRETUNE_XDATA, 0xf424u, 1u, terr_pretune_42},
    {XIT_PRETUNE_REGW, 0x03c0u, 1u, terr_pretune_43},
    {XIT_PRETUNE_XDATA, 0xf424u, 1u, terr_pretune_44},
    {XIT_PRETUNE_REGR, 0x03c0u, 1u, NULL},
    {XIT_PRETUNE_REGW, 0x03c0u, 3u, terr_pretune_46},
    {XIT_PRETUNE_XDATA, 0xf424u, 1u, terr_pretune_47},
    {XIT_PRETUNE_REGW, 0x03c0u, 1u, terr_pretune_48},
    {XIT_PRETUNE_XDATA, 0xf424u, 1u, terr_pretune_49},
    {XIT_PRETUNE_REGR, 0x03c0u, 1u, NULL},
    {XIT_PRETUNE_REGW, 0x03c0u, 2u, terr_pretune_51},
    {XIT_PRETUNE_REGW, 0x03c0u, 2u, terr_pretune_52},
    {XIT_PRETUNE_REGW, 0x03c0u, 2u, terr_pretune_53},
    {XIT_PRETUNE_REGW, 0x03c0u, 2u, terr_pretune_54},
    {XIT_PRETUNE_REGW, 0x03c0u, 2u, terr_pretune_55},
    {XIT_PRETUNE_REGW, 0x03c0u, 2u, terr_pretune_56},
    {XIT_PRETUNE_REGW, 0x03c0u, 3u, terr_pretune_57},
    {XIT_PRETUNE_REGW, 0x03c0u, 7u, terr_pretune_58},
    {XIT_PRETUNE_REGW, 0x03c0u, 3u, terr_pretune_59},
    {XIT_PRETUNE_REGW, 0x03c0u, 2u, terr_pretune_60},
    {XIT_PRETUNE_REGW, 0x03ccu, 2u, terr_pretune_61},
    {XIT_PRETUNE_REGW, 0x03c8u, 2u, terr_pretune_62},
    {XIT_PRETUNE_XDATA, 0xf424u, 1u, terr_pretune_63},
    {XIT_PRETUNE_REGW, 0x03c8u, 1u, terr_pretune_64},
    {XIT_PRETUNE_XDATA, 0xf424u, 1u, terr_pretune_65},
    {XIT_PRETUNE_REGR, 0x03c8u, 1u, NULL},
    {XIT_PRETUNE_REGW, 0x03c8u, 2u, terr_pretune_67},
    {XIT_PRETUNE_REGW, 0x03c8u, 2u, terr_pretune_68},
    {XIT_PRETUNE_XDATA, 0xf424u, 1u, terr_pretune_69},
    {XIT_PRETUNE_REGW, 0x03c8u, 1u, terr_pretune_70},
    {XIT_PRETUNE_XDATA, 0xf424u, 1u, terr_pretune_71},
    {XIT_PRETUNE_REGR, 0x03c8u, 1u, NULL},
    {XIT_PRETUNE_REGW, 0x03c8u, 2u, terr_pretune_73},
    {XIT_PRETUNE_REGW, 0x03c8u, 2u, terr_pretune_74},
    {XIT_PRETUNE_XDATA, 0xf424u, 1u, terr_pretune_75},
    {XIT_PRETUNE_REGW, 0x03c8u, 1u, terr_pretune_76},
    {XIT_PRETUNE_XDATA, 0xf424u, 1u, terr_pretune_77},
    {XIT_PRETUNE_REGR, 0x03c8u, 1u, NULL},
    {XIT_PRETUNE_REGW, 0x03c8u, 2u, terr_pretune_79},
    {XIT_PRETUNE_REGW, 0x03c8u, 2u, terr_pretune_80},
    {XIT_PRETUNE_XDATA, 0xf424u, 1u, terr_pretune_81},
    {XIT_PRETUNE_REGW, 0x03c8u, 1u, terr_pretune_82},
    {XIT_PRETUNE_XDATA, 0xf424u, 1u, terr_pretune_83},
    {XIT_PRETUNE_REGR, 0x03c8u, 1u, NULL},
    {XIT_PRETUNE_XDATA, 0xf424u, 1u, terr_pretune_85},
    {XIT_PRETUNE_REGW, 0x03c8u, 1u, terr_pretune_86},
    {XIT_PRETUNE_XDATA, 0xf424u, 1u, terr_pretune_87},
    {XIT_PRETUNE_REGR, 0x03c8u, 1u, NULL},
    {XIT_PRETUNE_REGW, 0x03c8u, 2u, terr_pretune_89},
    {XIT_PRETUNE_XDATA, 0xf424u, 1u, terr_pretune_90},
    {XIT_PRETUNE_REGW, 0x03c8u, 1u, terr_pretune_91},
    {XIT_PRETUNE_XDATA, 0xf424u, 1u, terr_pretune_92},
    {XIT_PRETUNE_REGR, 0x03c8u, 1u, NULL},
    {XIT_PRETUNE_REGW, 0x03c8u, 2u, terr_pretune_94},
    {XIT_PRETUNE_XDATA, 0xf424u, 1u, terr_pretune_95},
    {XIT_PRETUNE_REGW, 0x03c8u, 1u, terr_pretune_96},
    {XIT_PRETUNE_XDATA, 0xf424u, 1u, terr_pretune_97},
    {XIT_PRETUNE_REGR, 0x03c8u, 1u, NULL},
    {XIT_PRETUNE_REGW, 0x03c8u, 2u, terr_pretune_99},
    {XIT_PRETUNE_XDATA, 0xf424u, 1u, terr_pretune_100},
    {XIT_PRETUNE_REGW, 0x03c8u, 1u, terr_pretune_101},
    {XIT_PRETUNE_XDATA, 0xf424u, 1u, terr_pretune_102},
    {XIT_PRETUNE_REGR, 0x03c8u, 1u, NULL},
    {XIT_PRETUNE_REGW, 0x03c8u, 2u, terr_pretune_104},
    {XIT_PRETUNE_XDATA, 0xf424u, 1u, terr_pretune_105},
    {XIT_PRETUNE_REGW, 0x03c8u, 1u, terr_pretune_106},
    {XIT_PRETUNE_XDATA, 0xf424u, 1u, terr_pretune_107},
    {XIT_PRETUNE_REGR, 0x03c8u, 1u, NULL},
    {XIT_PRETUNE_REGW, 0x03c8u, 2u, terr_pretune_109},
    {XIT_PRETUNE_REGW, 0x03c8u, 2u, terr_pretune_110},
    {XIT_PRETUNE_REGW, 0x03c8u, 2u, terr_pretune_111},
    {XIT_PRETUNE_REGW, 0x03c8u, 2u, terr_pretune_112},
    {XIT_PRETUNE_REGW, 0x03c8u, 2u, terr_pretune_113},
    {XIT_PRETUNE_REGW, 0x03c8u, 2u, terr_pretune_114},
    {XIT_PRETUNE_XDATA, 0xf424u, 1u, terr_pretune_115},
    {XIT_PRETUNE_REGW, 0x03c8u, 1u, terr_pretune_116},
    {XIT_PRETUNE_XDATA, 0xf424u, 1u, terr_pretune_117},
    {XIT_PRETUNE_REGR, 0x03c8u, 1u, NULL},
    {XIT_PRETUNE_REGW, 0x03c8u, 2u, terr_pretune_119},
    {XIT_PRETUNE_REGW, 0x03c8u, 2u, terr_pretune_120},
    {XIT_PRETUNE_XDATA, 0xf424u, 1u, terr_pretune_121},
    {XIT_PRETUNE_REGW, 0x03c8u, 1u, terr_pretune_122},
    {XIT_PRETUNE_XDATA, 0xf424u, 1u, terr_pretune_123},
    {XIT_PRETUNE_REGR, 0x03c8u, 1u, NULL},
    {XIT_PRETUNE_REGW, 0x03c8u, 2u, terr_pretune_125},
    {XIT_PRETUNE_REGW, 0x03c8u, 2u, terr_pretune_126},
    {XIT_PRETUNE_XDATA, 0xf424u, 1u, terr_pretune_127},
    {XIT_PRETUNE_REGW, 0x03c8u, 1u, terr_pretune_128},
    {XIT_PRETUNE_XDATA, 0xf424u, 1u, terr_pretune_129},
    {XIT_PRETUNE_REGR, 0x03c8u, 1u, NULL},
    {XIT_PRETUNE_REGW, 0x03c8u, 2u, terr_pretune_131},
    {XIT_PRETUNE_REGW, 0x03ccu, 2u, terr_pretune_132},
    {XIT_PRETUNE_REGW, 0x03ccu, 2u, terr_pretune_133},
    {XIT_PRETUNE_REGW, 0x03c8u, 2u, terr_pretune_134},
    {XIT_PRETUNE_REGW, 0x03c8u, 2u, terr_pretune_135},
    {XIT_PRETUNE_REGW, 0x03c8u, 2u, terr_pretune_136},
    {XIT_PRETUNE_REGW, 0x03c8u, 2u, terr_pretune_137},
    {XIT_PRETUNE_REGW, 0x03c8u, 2u, terr_pretune_138},
    {XIT_PRETUNE_REGW, 0x03ccu, 2u, terr_pretune_139},
    {XIT_PRETUNE_REGW, 0x03c8u, 2u, terr_pretune_140},
    {XIT_PRETUNE_REGW, 0x03c8u, 2u, terr_pretune_141},
    {XIT_PRETUNE_REGW, 0x03c8u, 2u, terr_pretune_142},
    {XIT_PRETUNE_REGW, 0x03c8u, 2u, terr_pretune_143},
    {XIT_PRETUNE_REGW, 0x03c8u, 2u, terr_pretune_144},
    {XIT_PRETUNE_REGW, 0x03c8u, 3u, terr_pretune_145},
    {XIT_PRETUNE_REGW, 0x03c8u, 2u, terr_pretune_146},
    {XIT_PRETUNE_REGW, 0x03c8u, 2u, terr_pretune_147},
    {XIT_PRETUNE_REGW, 0x03c8u, 2u, terr_pretune_148},
    {XIT_PRETUNE_REGW, 0x03c8u, 2u, terr_pretune_149},
    {XIT_PRETUNE_REGW, 0x03c8u, 2u, terr_pretune_150},
    {XIT_PRETUNE_REGW, 0x03c8u, 2u, terr_pretune_151},
    {XIT_PRETUNE_REGW, 0x03c8u, 2u, terr_pretune_152},
    {XIT_PRETUNE_REGW, 0x03c8u, 2u, terr_pretune_153},
    {XIT_PRETUNE_REGW, 0x03c8u, 2u, terr_pretune_154},
    {XIT_PRETUNE_REGW, 0x03c8u, 2u, terr_pretune_155},
    {XIT_PRETUNE_REGW, 0x03c8u, 2u, terr_pretune_156},
    {XIT_PRETUNE_REGW, 0x03c8u, 2u, terr_pretune_157},
    {XIT_PRETUNE_REGW, 0x03c8u, 3u, terr_pretune_158},
    {XIT_PRETUNE_REGW, 0x03c8u, 2u, terr_pretune_159},
    {XIT_PRETUNE_REGW, 0x03c8u, 2u, terr_pretune_160},
    {XIT_PRETUNE_REGW, 0x03c8u, 2u, terr_pretune_161},
    {XIT_PRETUNE_REGW, 0x03c8u, 2u, terr_pretune_162},
    {XIT_PRETUNE_REGW, 0x03c8u, 2u, terr_pretune_163},
    {XIT_PRETUNE_REGW, 0x03c8u, 4u, terr_pretune_164},
    {XIT_PRETUNE_REGW, 0x03c8u, 2u, terr_pretune_165},
    {XIT_PRETUNE_REGW, 0x03c8u, 3u, terr_pretune_166},
    {XIT_PRETUNE_REGW, 0x03c8u, 2u, terr_pretune_167},
    {XIT_PRETUNE_REGW, 0x03c8u, 6u, terr_pretune_168},
    {XIT_PRETUNE_REGW, 0x03c8u, 15u, terr_pretune_169},
    {XIT_PRETUNE_REGW, 0x03c8u, 4u, terr_pretune_170},
    {XIT_PRETUNE_REGW, 0x03c8u, 2u, terr_pretune_171},
    {XIT_PRETUNE_REGW, 0x03c8u, 3u, terr_pretune_172},
    {XIT_PRETUNE_REGW, 0x03c8u, 2u, terr_pretune_173},
    {XIT_PRETUNE_REGW, 0x03c8u, 2u, terr_pretune_174},
    {XIT_PRETUNE_REGW, 0x03c8u, 2u, terr_pretune_175},
    {XIT_PRETUNE_REGW, 0x03c8u, 2u, terr_pretune_176},
    {XIT_PRETUNE_REGW, 0x03c8u, 2u, terr_pretune_177},
    {XIT_PRETUNE_XDATA, 0xf424u, 1u, terr_pretune_178},
    {XIT_PRETUNE_REGW, 0x03c8u, 1u, terr_pretune_179},
    {XIT_PRETUNE_XDATA, 0xf424u, 1u, terr_pretune_180},
    {XIT_PRETUNE_REGR, 0x03c8u, 1u, NULL},
    {XIT_PRETUNE_REGW, 0x03c8u, 2u, terr_pretune_182},
    {XIT_PRETUNE_REGW, 0x03c8u, 2u, terr_pretune_183},
};

static const uint8_t sat_pretune_0[1] = {
    0x00,
};

static const uint8_t sat_pretune_1[1] = {
    0x01,
};

static const uint8_t sat_pretune_2[1] = {
    0x01,
};

static const uint8_t sat_pretune_3[1] = {
    0x1f,
};

static const uint8_t sat_pretune_4[2] = {
    0x00, 0x00,
};

static const uint8_t sat_pretune_5[1] = {
    0x01,
};

static const uint8_t sat_pretune_6[1] = {
    0xfb,
};

static const uint8_t sat_pretune_7[1] = {
    0x00,
};

static const uint8_t sat_pretune_9[1] = {
    0x01,
};

static const uint8_t sat_pretune_10[1] = {
    0xfd,
};

static const uint8_t sat_pretune_11[1] = {
    0x00,
};

static const uint8_t sat_pretune_13[2] = {
    0x00, 0x00,
};

static const uint8_t sat_pretune_14[2] = {
    0x10, 0x01,
};

static const uint8_t sat_pretune_15[2] = {
    0x18, 0x01,
};

static const uint8_t sat_pretune_16[2] = {
    0x28, 0x13,
};

static const uint8_t sat_pretune_17[2] = {
    0x17, 0x01,
};

static const uint8_t sat_pretune_18[2] = {
    0x1d, 0x00,
};

static const uint8_t sat_pretune_19[2] = {
    0x14, 0x01,
};

static const uint8_t sat_pretune_20[2] = {
    0x1c, 0x03,
};

static const uint8_t sat_pretune_21[2] = {
    0x50, 0x00,
};

static const uint8_t sat_pretune_22[2] = {
    0x10, 0x00,
};

static const uint8_t sat_pretune_23[2] = {
    0x00, 0x00,
};

static const uint8_t sat_pretune_24[2] = {
    0x1a, 0x01,
};

static const uint8_t sat_pretune_25[2] = {
    0x00, 0x00,
};

static const uint8_t sat_pretune_26[2] = {
    0x1a, 0x01,
};

static const uint8_t sat_pretune_27[2] = {
    0x08, 0x01,
};

static const uint8_t sat_pretune_28[1] = {
    0x01,
};

static const uint8_t sat_pretune_29[1] = {
    0x7f,
};

static const uint8_t sat_pretune_30[1] = {
    0x00,
};

static const uint8_t sat_pretune_32[2] = {
    0x01, 0x00,
};

static const uint8_t sat_pretune_33[2] = {
    0x67, 0x00,
};

static const uint8_t sat_pretune_34[2] = {
    0x43, 0xc0,
};

static const uint8_t sat_pretune_35[4] = {
    0x5e, 0x15, 0x00, 0x00,
};

static const uint8_t sat_pretune_36[2] = {
    0x0c, 0x14,
};

static const uint8_t sat_pretune_37[4] = {
    0x79, 0x9e, 0x00, 0x00,
};

static const uint8_t sat_pretune_38[4] = {
    0x99, 0xa9, 0x01, 0x00,
};

static const uint8_t sat_pretune_39[21] = {
    0x81, 0x18, 0x84, 0xb0, 0x83, 0x00, 0x00, 0x84, 0x40, 0x10, 0x00, 0x45,
    0x75, 0x01, 0x00, 0x00, 0x00, 0x0a, 0x0c, 0x3f, 0x00,
};

static const uint8_t sat_pretune_40[3] = {
    0x22, 0x00, 0x08,
};

static const uint8_t sat_pretune_41[2] = {
    0x46, 0x00,
};

static const uint8_t sat_pretune_42[1] = {
    0x01,
};

static const uint8_t sat_pretune_43[1] = {
    0x1a,
};

static const uint8_t sat_pretune_44[1] = {
    0x00,
};

static const uint8_t sat_pretune_46[3] = {
    0x17, 0x7f, 0x06,
};

static const uint8_t sat_pretune_47[1] = {
    0x01,
};

static const uint8_t sat_pretune_48[1] = {
    0x19,
};

static const uint8_t sat_pretune_49[1] = {
    0x00,
};

static const uint8_t sat_pretune_51[2] = {
    0x79, 0x9e,
};

static const uint8_t sat_pretune_52[2] = {
    0x74, 0x02,
};

static const uint8_t sat_pretune_53[2] = {
    0xa0, 0x00,
};

static const uint8_t sat_pretune_54[2] = {
    0x88, 0x00,
};

static const uint8_t sat_pretune_55[2] = {
    0x87, 0x80,
};

static const uint8_t sat_pretune_56[2] = {
    0x80, 0x01,
};

static const uint8_t sat_pretune_57[3] = {
    0x41, 0x00, 0x00,
};

static const uint8_t sat_pretune_58[7] = {
    0x45, 0x0a, 0x00, 0x00, 0x11, 0x00, 0x03,
};

static const uint8_t sat_pretune_59[3] = {
    0xa6, 0x66, 0x08,
};

static const uint8_t sat_pretune_60[2] = {
    0x1e, 0xa0,
};

static const uint8_t sat_pretune_61[2] = {
    0x08, 0x00,
};

static const uint8_t sat_pretune_62[2] = {
    0x00, 0x00,
};

static const uint8_t sat_pretune_63[1] = {
    0x01,
};

static const uint8_t sat_pretune_64[1] = {
    0xc4,
};

static const uint8_t sat_pretune_65[1] = {
    0x00,
};

static const uint8_t sat_pretune_67[2] = {
    0xc4, 0xa9,
};

static const uint8_t sat_pretune_68[2] = {
    0x00, 0x00,
};

static const uint8_t sat_pretune_69[1] = {
    0x01,
};

static const uint8_t sat_pretune_70[1] = {
    0xc4,
};

static const uint8_t sat_pretune_71[1] = {
    0x00,
};

static const uint8_t sat_pretune_73[2] = {
    0xc4, 0xa1,
};

static const uint8_t sat_pretune_74[2] = {
    0x00, 0xa0,
};

static const uint8_t sat_pretune_75[1] = {
    0x01,
};

static const uint8_t sat_pretune_76[1] = {
    0xb9,
};

static const uint8_t sat_pretune_77[1] = {
    0x00,
};

static const uint8_t sat_pretune_79[2] = {
    0xb9, 0x01,
};

static const uint8_t sat_pretune_80[2] = {
    0x00, 0xc0,
};

static const uint8_t sat_pretune_81[4] = {
    0xe9, 0x40, 0xf1, 0x00,
};

static const uint8_t sat_pretune_82[2] = {
    0x00, 0x00,
};

static const uint8_t sat_pretune_83[1] = {
    0x01,
};

static const uint8_t sat_pretune_84[1] = {
    0xc4,
};

static const uint8_t sat_pretune_85[1] = {
    0x00,
};

static const uint8_t sat_pretune_87[1] = {
    0x01,
};

static const uint8_t sat_pretune_88[1] = {
    0xd3,
};

static const uint8_t sat_pretune_89[1] = {
    0x00,
};

static const uint8_t sat_pretune_91[2] = {
    0xd3, 0x01,
};

static const uint8_t sat_pretune_92[1] = {
    0x01,
};

static const uint8_t sat_pretune_93[1] = {
    0xde,
};

static const uint8_t sat_pretune_94[1] = {
    0x00,
};

static const uint8_t sat_pretune_96[2] = {
    0xde, 0x00,
};

static const uint8_t sat_pretune_97[1] = {
    0x01,
};

static const uint8_t sat_pretune_98[1] = {
    0xda,
};

static const uint8_t sat_pretune_99[1] = {
    0x00,
};

static const uint8_t sat_pretune_101[2] = {
    0xda, 0x00,
};

static const uint8_t sat_pretune_102[1] = {
    0x01,
};

static const uint8_t sat_pretune_103[1] = {
    0xc4,
};

static const uint8_t sat_pretune_104[1] = {
    0x00,
};

static const uint8_t sat_pretune_106[2] = {
    0xc4, 0xa1,
};

static const uint8_t sat_pretune_107[1] = {
    0x01,
};

static const uint8_t sat_pretune_108[1] = {
    0xd1,
};

static const uint8_t sat_pretune_109[1] = {
    0x00,
};

static const uint8_t sat_pretune_111[2] = {
    0xd1, 0x01,
};

static const uint8_t sat_pretune_112[2] = {
    0xd9, 0x08,
};

static const uint8_t sat_pretune_113[2] = {
    0x32, 0x00,
};

static const uint8_t sat_pretune_114[2] = {
    0x33, 0x01,
};

static const uint8_t sat_pretune_115[2] = {
    0x32, 0x01,
};

static const uint8_t sat_pretune_116[2] = {
    0x00, 0x01,
};

static const uint8_t sat_pretune_117[1] = {
    0x01,
};

static const uint8_t sat_pretune_118[1] = {
    0xe7,
};

static const uint8_t sat_pretune_119[1] = {
    0x00,
};

static const uint8_t sat_pretune_121[2] = {
    0xe7, 0x01,
};

static const uint8_t sat_pretune_122[2] = {
    0x00, 0x10,
};

static const uint8_t sat_pretune_123[1] = {
    0x01,
};

static const uint8_t sat_pretune_124[1] = {
    0x66,
};

static const uint8_t sat_pretune_125[1] = {
    0x00,
};

static const uint8_t sat_pretune_127[2] = {
    0x66, 0x01,
};

static const uint8_t sat_pretune_128[2] = {
    0x00, 0x40,
};

static const uint8_t sat_pretune_129[1] = {
    0x01,
};

static const uint8_t sat_pretune_130[1] = {
    0x66,
};

static const uint8_t sat_pretune_131[1] = {
    0x00,
};

static const uint8_t sat_pretune_133[2] = {
    0x66, 0x01,
};

static const uint8_t sat_pretune_134[2] = {
    0x00, 0x00,
};

static const uint8_t sat_pretune_135[2] = {
    0x17, 0x0c,
};

static const uint8_t sat_pretune_136[2] = {
    0x00, 0x00,
};

static const uint8_t sat_pretune_137[2] = {
    0x2d, 0x00,
};

static const uint8_t sat_pretune_138[2] = {
    0xa9, 0x00,
};

static const uint8_t sat_pretune_139[2] = {
    0x2c, 0x01,
};

static const uint8_t sat_pretune_140[2] = {
    0x28, 0x31,
};

static const uint8_t sat_pretune_141[2] = {
    0x4b, 0x31,
};

static const uint8_t sat_pretune_142[2] = {
    0x6a, 0x00,
};

static const uint8_t sat_pretune_143[2] = {
    0x18, 0x00,
};

static const uint8_t sat_pretune_144[2] = {
    0x00, 0x00,
};

static const uint8_t sat_pretune_145[2] = {
    0x20, 0x01,
};

static const uint8_t sat_pretune_146[3] = {
    0xce, 0x00, 0x00,
};

static const uint8_t sat_pretune_147[2] = {
    0x00, 0xae,
};

static const uint8_t sat_pretune_148[4] = {
    0x20, 0x07, 0x37, 0x0a,
};

static const uint8_t sat_pretune_149[2] = {
    0x00, 0xa0,
};

static const uint8_t sat_pretune_150[2] = {
    0x00, 0x00,
};

static const uint8_t sat_pretune_151[1] = {
    0x01,
};

static const uint8_t sat_pretune_152[1] = {
    0x80,
};

static const uint8_t sat_pretune_153[1] = {
    0x00,
};

static const uint8_t sat_pretune_155[2] = {
    0x80, 0x30,
};

static const uint8_t sat_pretune_156[2] = {
    0x00, 0x00,
};

const struct xit_pretune_step xit_sat_pretune_table[XIT_SAT_PRETUNE_STEP_COUNT] = {
    {XIT_PRETUNE_XDATA, 0xd8b7u, 1u, sat_pretune_0},
    {XIT_PRETUNE_XDATA, 0xd8bbu, 1u, sat_pretune_1},
    {XIT_PRETUNE_XDATA, 0xd8b7u, 1u, sat_pretune_2},
    {XIT_PRETUNE_XDATA, 0xda5au, 1u, sat_pretune_3},
    {XIT_PRETUNE_REGW, 0x03ccu, 2u, sat_pretune_4},
    {XIT_PRETUNE_XDATA, 0xf424u, 1u, sat_pretune_5},
    {XIT_PRETUNE_REGW, 0x03ccu, 1u, sat_pretune_6},
    {XIT_PRETUNE_XDATA, 0xf424u, 1u, sat_pretune_7},
    {XIT_PRETUNE_REGR, 0x03ccu, 1u, NULL},
    {XIT_PRETUNE_XDATA, 0xf424u, 1u, sat_pretune_9},
    {XIT_PRETUNE_REGW, 0x03ccu, 1u, sat_pretune_10},
    {XIT_PRETUNE_XDATA, 0xf424u, 1u, sat_pretune_11},
    {XIT_PRETUNE_REGR, 0x03ccu, 1u, NULL},
    {XIT_PRETUNE_REGW, 0x03ccu, 2u, sat_pretune_13},
    {XIT_PRETUNE_REGW, 0x03ccu, 2u, sat_pretune_14},
    {XIT_PRETUNE_REGW, 0x03ccu, 2u, sat_pretune_15},
    {XIT_PRETUNE_REGW, 0x03ccu, 2u, sat_pretune_16},
    {XIT_PRETUNE_REGW, 0x03ccu, 2u, sat_pretune_17},
    {XIT_PRETUNE_REGW, 0x03ccu, 2u, sat_pretune_18},
    {XIT_PRETUNE_REGW, 0x03ccu, 2u, sat_pretune_19},
    {XIT_PRETUNE_REGW, 0x03ccu, 2u, sat_pretune_20},
    {XIT_PRETUNE_REGW, 0x03ccu, 2u, sat_pretune_21},
    {XIT_PRETUNE_REGW, 0x03ccu, 2u, sat_pretune_22},
    {XIT_PRETUNE_REGW, 0x03ccu, 2u, sat_pretune_23},
    {XIT_PRETUNE_REGW, 0x03ccu, 2u, sat_pretune_24},
    {XIT_PRETUNE_REGW, 0x03ccu, 2u, sat_pretune_25},
    {XIT_PRETUNE_REGW, 0x03ccu, 2u, sat_pretune_26},
    {XIT_PRETUNE_REGW, 0x03ccu, 2u, sat_pretune_27},
    {XIT_PRETUNE_XDATA, 0xf424u, 1u, sat_pretune_28},
    {XIT_PRETUNE_REGW, 0x03c0u, 1u, sat_pretune_29},
    {XIT_PRETUNE_XDATA, 0xf424u, 1u, sat_pretune_30},
    {XIT_PRETUNE_REGR, 0x03c0u, 1u, NULL},
    {XIT_PRETUNE_REGW, 0x03c0u, 2u, sat_pretune_32},
    {XIT_PRETUNE_REGW, 0x03c0u, 2u, sat_pretune_33},
    {XIT_PRETUNE_REGW, 0x03c0u, 2u, sat_pretune_34},
    {XIT_PRETUNE_REGW, 0x03c0u, 4u, sat_pretune_35},
    {XIT_PRETUNE_REGW, 0x03c0u, 2u, sat_pretune_36},
    {XIT_PRETUNE_REGW, 0x03c0u, 4u, sat_pretune_37},
    {XIT_PRETUNE_REGW, 0x03c0u, 4u, sat_pretune_38},
    {XIT_PRETUNE_REGW, 0x03c0u, 21u, sat_pretune_39},
    {XIT_PRETUNE_REGW, 0x03c0u, 3u, sat_pretune_40},
    {XIT_PRETUNE_REGW, 0x03c0u, 2u, sat_pretune_41},
    {XIT_PRETUNE_XDATA, 0xf424u, 1u, sat_pretune_42},
    {XIT_PRETUNE_REGW, 0x03c0u, 1u, sat_pretune_43},
    {XIT_PRETUNE_XDATA, 0xf424u, 1u, sat_pretune_44},
    {XIT_PRETUNE_REGR, 0x03c0u, 1u, NULL},
    {XIT_PRETUNE_REGW, 0x03c0u, 3u, sat_pretune_46},
    {XIT_PRETUNE_XDATA, 0xf424u, 1u, sat_pretune_47},
    {XIT_PRETUNE_REGW, 0x03c0u, 1u, sat_pretune_48},
    {XIT_PRETUNE_XDATA, 0xf424u, 1u, sat_pretune_49},
    {XIT_PRETUNE_REGR, 0x03c0u, 1u, NULL},
    {XIT_PRETUNE_REGW, 0x03c0u, 2u, sat_pretune_51},
    {XIT_PRETUNE_REGW, 0x03c0u, 2u, sat_pretune_52},
    {XIT_PRETUNE_REGW, 0x03c0u, 2u, sat_pretune_53},
    {XIT_PRETUNE_REGW, 0x03c0u, 2u, sat_pretune_54},
    {XIT_PRETUNE_REGW, 0x03c0u, 2u, sat_pretune_55},
    {XIT_PRETUNE_REGW, 0x03c0u, 2u, sat_pretune_56},
    {XIT_PRETUNE_REGW, 0x03c0u, 3u, sat_pretune_57},
    {XIT_PRETUNE_REGW, 0x03c0u, 7u, sat_pretune_58},
    {XIT_PRETUNE_REGW, 0x03c0u, 3u, sat_pretune_59},
    {XIT_PRETUNE_REGW, 0x03c0u, 2u, sat_pretune_60},
    {XIT_PRETUNE_REGW, 0x03ccu, 2u, sat_pretune_61},
    {XIT_PRETUNE_REGW, 0x03c8u, 2u, sat_pretune_62},
    {XIT_PRETUNE_XDATA, 0xf424u, 1u, sat_pretune_63},
    {XIT_PRETUNE_REGW, 0x03c8u, 1u, sat_pretune_64},
    {XIT_PRETUNE_XDATA, 0xf424u, 1u, sat_pretune_65},
    {XIT_PRETUNE_REGR, 0x03c8u, 1u, NULL},
    {XIT_PRETUNE_REGW, 0x03c8u, 2u, sat_pretune_67},
    {XIT_PRETUNE_REGW, 0x03c8u, 2u, sat_pretune_68},
    {XIT_PRETUNE_XDATA, 0xf424u, 1u, sat_pretune_69},
    {XIT_PRETUNE_REGW, 0x03c8u, 1u, sat_pretune_70},
    {XIT_PRETUNE_XDATA, 0xf424u, 1u, sat_pretune_71},
    {XIT_PRETUNE_REGR, 0x03c8u, 1u, NULL},
    {XIT_PRETUNE_REGW, 0x03c8u, 2u, sat_pretune_73},
    {XIT_PRETUNE_REGW, 0x03c8u, 2u, sat_pretune_74},
    {XIT_PRETUNE_XDATA, 0xf424u, 1u, sat_pretune_75},
    {XIT_PRETUNE_REGW, 0x03c8u, 1u, sat_pretune_76},
    {XIT_PRETUNE_XDATA, 0xf424u, 1u, sat_pretune_77},
    {XIT_PRETUNE_REGR, 0x03c8u, 1u, NULL},
    {XIT_PRETUNE_REGW, 0x03c8u, 2u, sat_pretune_79},
    {XIT_PRETUNE_REGW, 0x03c8u, 2u, sat_pretune_80},
    {XIT_PRETUNE_REGW, 0x03c8u, 4u, sat_pretune_81},
    {XIT_PRETUNE_REGW, 0x03c8u, 2u, sat_pretune_82},
    {XIT_PRETUNE_XDATA, 0xf424u, 1u, sat_pretune_83},
    {XIT_PRETUNE_REGW, 0x03c8u, 1u, sat_pretune_84},
    {XIT_PRETUNE_XDATA, 0xf424u, 1u, sat_pretune_85},
    {XIT_PRETUNE_REGR, 0x03c8u, 1u, NULL},
    {XIT_PRETUNE_XDATA, 0xf424u, 1u, sat_pretune_87},
    {XIT_PRETUNE_REGW, 0x03c8u, 1u, sat_pretune_88},
    {XIT_PRETUNE_XDATA, 0xf424u, 1u, sat_pretune_89},
    {XIT_PRETUNE_REGR, 0x03c8u, 1u, NULL},
    {XIT_PRETUNE_REGW, 0x03c8u, 2u, sat_pretune_91},
    {XIT_PRETUNE_XDATA, 0xf424u, 1u, sat_pretune_92},
    {XIT_PRETUNE_REGW, 0x03c8u, 1u, sat_pretune_93},
    {XIT_PRETUNE_XDATA, 0xf424u, 1u, sat_pretune_94},
    {XIT_PRETUNE_REGR, 0x03c8u, 1u, NULL},
    {XIT_PRETUNE_REGW, 0x03c8u, 2u, sat_pretune_96},
    {XIT_PRETUNE_XDATA, 0xf424u, 1u, sat_pretune_97},
    {XIT_PRETUNE_REGW, 0x03c8u, 1u, sat_pretune_98},
    {XIT_PRETUNE_XDATA, 0xf424u, 1u, sat_pretune_99},
    {XIT_PRETUNE_REGR, 0x03c8u, 1u, NULL},
    {XIT_PRETUNE_REGW, 0x03c8u, 2u, sat_pretune_101},
    {XIT_PRETUNE_XDATA, 0xf424u, 1u, sat_pretune_102},
    {XIT_PRETUNE_REGW, 0x03c8u, 1u, sat_pretune_103},
    {XIT_PRETUNE_XDATA, 0xf424u, 1u, sat_pretune_104},
    {XIT_PRETUNE_REGR, 0x03c8u, 1u, NULL},
    {XIT_PRETUNE_REGW, 0x03c8u, 2u, sat_pretune_106},
    {XIT_PRETUNE_XDATA, 0xf424u, 1u, sat_pretune_107},
    {XIT_PRETUNE_REGW, 0x03c8u, 1u, sat_pretune_108},
    {XIT_PRETUNE_XDATA, 0xf424u, 1u, sat_pretune_109},
    {XIT_PRETUNE_REGR, 0x03c8u, 1u, NULL},
    {XIT_PRETUNE_REGW, 0x03c8u, 2u, sat_pretune_111},
    {XIT_PRETUNE_REGW, 0x03c8u, 2u, sat_pretune_112},
    {XIT_PRETUNE_REGW, 0x03c8u, 2u, sat_pretune_113},
    {XIT_PRETUNE_REGW, 0x03c8u, 2u, sat_pretune_114},
    {XIT_PRETUNE_REGW, 0x03c8u, 2u, sat_pretune_115},
    {XIT_PRETUNE_REGW, 0x03c8u, 2u, sat_pretune_116},
    {XIT_PRETUNE_XDATA, 0xf424u, 1u, sat_pretune_117},
    {XIT_PRETUNE_REGW, 0x03c8u, 1u, sat_pretune_118},
    {XIT_PRETUNE_XDATA, 0xf424u, 1u, sat_pretune_119},
    {XIT_PRETUNE_REGR, 0x03c8u, 1u, NULL},
    {XIT_PRETUNE_REGW, 0x03c8u, 2u, sat_pretune_121},
    {XIT_PRETUNE_REGW, 0x03c8u, 2u, sat_pretune_122},
    {XIT_PRETUNE_XDATA, 0xf424u, 1u, sat_pretune_123},
    {XIT_PRETUNE_REGW, 0x03c8u, 1u, sat_pretune_124},
    {XIT_PRETUNE_XDATA, 0xf424u, 1u, sat_pretune_125},
    {XIT_PRETUNE_REGR, 0x03c8u, 1u, NULL},
    {XIT_PRETUNE_REGW, 0x03c8u, 2u, sat_pretune_127},
    {XIT_PRETUNE_REGW, 0x03c8u, 2u, sat_pretune_128},
    {XIT_PRETUNE_XDATA, 0xf424u, 1u, sat_pretune_129},
    {XIT_PRETUNE_REGW, 0x03c8u, 1u, sat_pretune_130},
    {XIT_PRETUNE_XDATA, 0xf424u, 1u, sat_pretune_131},
    {XIT_PRETUNE_REGR, 0x03c8u, 1u, NULL},
    {XIT_PRETUNE_REGW, 0x03c8u, 2u, sat_pretune_133},
    {XIT_PRETUNE_REGW, 0x03ccu, 2u, sat_pretune_134},
    {XIT_PRETUNE_REGW, 0x03ccu, 2u, sat_pretune_135},
    {XIT_PRETUNE_REGW, 0x03c8u, 2u, sat_pretune_136},
    {XIT_PRETUNE_REGW, 0x03c8u, 2u, sat_pretune_137},
    {XIT_PRETUNE_REGW, 0x03c8u, 2u, sat_pretune_138},
    {XIT_PRETUNE_REGW, 0x03c8u, 2u, sat_pretune_139},
    {XIT_PRETUNE_REGW, 0x03ccu, 2u, sat_pretune_140},
    {XIT_PRETUNE_REGW, 0x03c8u, 2u, sat_pretune_141},
    {XIT_PRETUNE_REGW, 0x03c8u, 2u, sat_pretune_142},
    {XIT_PRETUNE_REGW, 0x03ccu, 2u, sat_pretune_143},
    {XIT_PRETUNE_REGW, 0x03c8u, 2u, sat_pretune_144},
    {XIT_PRETUNE_REGW, 0x03c8u, 2u, sat_pretune_145},
    {XIT_PRETUNE_REGW, 0x03c8u, 3u, sat_pretune_146},
    {XIT_PRETUNE_REGW, 0x03c8u, 2u, sat_pretune_147},
    {XIT_PRETUNE_REGW, 0x03c8u, 4u, sat_pretune_148},
    {XIT_PRETUNE_REGW, 0x03c8u, 2u, sat_pretune_149},
    {XIT_PRETUNE_REGW, 0x03c8u, 2u, sat_pretune_150},
    {XIT_PRETUNE_XDATA, 0xf424u, 1u, sat_pretune_151},
    {XIT_PRETUNE_REGW, 0x03c8u, 1u, sat_pretune_152},
    {XIT_PRETUNE_XDATA, 0xf424u, 1u, sat_pretune_153},
    {XIT_PRETUNE_REGR, 0x03c8u, 1u, NULL},
    {XIT_PRETUNE_REGW, 0x03c8u, 2u, sat_pretune_155},
    {XIT_PRETUNE_REGW, 0x03c8u, 2u, sat_pretune_156},
};
