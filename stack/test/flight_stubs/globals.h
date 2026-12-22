// Host stub for fsw/PVDXosV2/src/globals.h (uplink_parse.c needs NUM_DEVICES)
#pragma once
#define NUM_DEVICES 12 // globals.h:158
// states.h power_override_t (added in flight commit c0a356e), used by uplink_parse.c
typedef enum {
    AUTO = 0,
    FORCE_LOW = 1,
    FORCE_HIGH = 2,
    NUM_POWER_OVERRIDES,
} power_override_t;
// globals.h's callsigns (moved there in flight commit 5186dc8), used by uplink_parse.c. They must match it and
// pvdx_profile.h's STATION_CALLSIGN: the ground puts this callsign in every uplink and the satellite checks it
#define SAT_CALLSIGN "AC1VL "
#define GROUND_CALLSIGN "AC1VL "
#define CALLSIGN_LENGTH 6
