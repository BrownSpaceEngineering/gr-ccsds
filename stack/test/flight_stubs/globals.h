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
