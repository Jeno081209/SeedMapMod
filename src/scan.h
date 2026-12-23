#pragma once
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Structure kinds displayed by the mod. Keep in sync with kKinds in main.cpp. */
enum SMKind {
    SM_VILLAGE = 0,
    SM_DESERT_TEMPLE,
    SM_JUNGLE_TEMPLE,
    SM_SWAMP_HUT,
    SM_IGLOO,
    SM_MONUMENT,
    SM_MANSION,
    SM_OUTPOST,
    SM_RUINED_PORTAL,
    SM_ANCIENT_CITY,
    SM_TREASURE,
    SM_MINESHAFT,
    SM_STRONGHOLD,
    SM_SHIPWRECK,
    SM_OCEAN_RUIN,
    SM_TRAIL_RUINS,
    SM_TRIAL_CHAMBERS,
    SM_CAMP,
    SM_FORTRESS,
    SM_BASTION,
    SM_END_CITY,
    SM_KIND_COUNT
};

typedef struct SMResult {
    int32_t kind;
    int32_t x;
    int32_t y;   /* INT32_MIN = no precise Y */
    int32_t z;
    int32_t abandoned;
} SMResult;

/* Scan a square radius around (cx,cz) for the enabled kinds.
 * mask bit i enables SMKind i.
 * Returns the number of results written (<= cap), or -1 on bad arguments. */
int sm_scan(uint64_t seed, int dim, int64_t cx, int64_t cz, int32_t radius,
            uint32_t mask, SMResult* out, int cap);

#ifdef __cplusplus
}
#endif
