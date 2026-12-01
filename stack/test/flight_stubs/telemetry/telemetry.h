// Host stub for fsw/PVDXosV2/src/telemetry/telemetry.h (uplink_parse.c needs the ADCS modes)
#pragma once
typedef enum {
    TEL_ADCS_OPMODE_POINT = 0,
    TEL_ADCS_OPMODE_DETUMBLE_ONLY = 1,
    TEL_ADCS_OPMODE_COUNT, // telemetry.h:111
} tel_adcs_opmode_t;
