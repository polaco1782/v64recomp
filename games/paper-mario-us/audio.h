#pragma once
#include "recomp_audio.h"

static const RecompAudioTaskProfile audio_profile = {
    .rsp = &game_audio_rsp_program,
    .descriptor = {0x800d9780, 0x100, 0x800731a0, 0, 0x80097a80, 0x800},
    .fingerprint_bytes = {0x100, 0xc60, 0x2b0},
    .sha256 = {"41a5f4f68d34a88f8f849be2ccc0cb7ea616ced19de16c2c1460b66995d99e0f",
               "7e5932658e7f965a47b9dac8ec05b405e9ac18c26d39daddb852418f66613ba4",
               "514cfa7012475c8cd8c6acf1a91b8dd85861c517fdf9c7fa90e90cb3b2736f48"}};
