/* Bedrock structure scan on top of the vendored cubiomes_bedrock port.
 * All cubiomes symbols are prefixed by -include src/bedrock_symbols.h. */
#include "scan.h"

#include "finders.h"
#include "biomes.h"
#include "util.h"

#include <limits.h>
#include <math.h>
#include <string.h>

#define SM_NO_Y INT32_MIN

static int native_kind(int k) {
    switch (k) {
        case SM_VILLAGE:        return Village;
        case SM_DESERT_TEMPLE:  return Desert_Pyramid;
        case SM_JUNGLE_TEMPLE:  return Jungle_Temple;
        case SM_SWAMP_HUT:      return Swamp_Hut;
        case SM_IGLOO:          return Igloo;
        case SM_MONUMENT:       return Monument;
        case SM_MANSION:        return Mansion;
        case SM_OUTPOST:        return Outpost;
        case SM_RUINED_PORTAL:  return Ruined_Portal;
        case SM_ANCIENT_CITY:   return Ancient_City;
        case SM_TREASURE:       return Treasure;
        case SM_MINESHAFT:      return Mineshaft;
        case SM_STRONGHOLD:     return Stronghold;
        case SM_SHIPWRECK:      return Shipwreck;
        case SM_OCEAN_RUIN:     return Ocean_Ruin;
        case SM_TRAIL_RUINS:    return Trail_Ruins;
        case SM_TRIAL_CHAMBERS: return Trial_Chambers;
        case SM_CAMP:           return Abandoned_Camp;
        case SM_FORTRESS:       return Fortress;
        case SM_BASTION:        return Bastion;
        case SM_END_CITY:       return End_City;
        default:                return -1;
    }
}

static int inside(int x, int z, int64_t x0, int64_t z0, int64_t x1, int64_t z1) {
    return (int64_t)x >= x0 && (int64_t)x <= x1 && (int64_t)z >= z0 && (int64_t)z <= z1;
}

/* One generator is kept between calls (the worker is single-threaded). */
static Generator g_gen;
static int g_gen_ready = 0;
static int g_gen_mc = -1;

static Generator* get_generator(int mc) {
    if (!g_gen_ready || g_gen_mc != mc) {
        memset(&g_gen, 0, sizeof(g_gen));
        setupGenerator(&g_gen, mc, 0);
        g_gen_ready = 1;
        g_gen_mc = mc;
    }
    return &g_gen;
}

int sm_scan(uint64_t seed, int dim, int64_t cx, int64_t cz, int32_t radius,
            uint32_t mask, SMResult* out, int cap) {
    if (!out || cap <= 0 || radius <= 0) return -1;
    if (dim < 0 || dim > 2) return -1;
    if (radius > 16384) radius = 16384;

    /* public API: 0 overworld, 1 nether, 2 end; cubiomes: 0, -1, +1 */
    const int cdim = dim == 0 ? DIM_OVERWORLD : dim == 1 ? DIM_NETHER : DIM_END;
    const int mc = MC_26_60;
    Generator* g = get_generator(mc);
    applySeed(g, cdim, seed);

    const int64_t x0 = cx - radius, x1 = cx + radius;
    const int64_t z0 = cz - radius, z1 = cz + radius;
    int n = 0;

    for (int kind = 0; kind < SM_KIND_COUNT && n < cap; ++kind) {
        if (!(mask & (1u << kind))) continue;
        const int type = native_kind(kind);
        if (type < 0) continue;

        if (kind == SM_STRONGHOLD) {
            if (cdim != DIM_OVERWORLD) continue;
            StrongholdIter sh;
            memset(&sh, 0, sizeof(sh));
            for (int i = 0; i < 3 && n < cap; ++i) {
                if (!nextVillageStronghold(&sh, g)) break;
                if (!inside(sh.pos.x, sh.pos.z, x0, z0, x1, z1)) continue;
                out[n].kind = kind;
                out[n].x = sh.pos.x;
                out[n].y = SM_NO_Y;   /* strongholds have no predictable Y */
                out[n].z = sh.pos.z;
                out[n].abandoned = 0;
                ++n;
            }
            continue;
        }

        StructureConfig sc;
        if (!getStructureConfig(type, mc, &sc)) continue;
        if (sc.dim != cdim) continue;

        const int span = sc.regionSize * 16;
        const int rx0 = (int)floor((double)x0 / span);
        const int rz0 = (int)floor((double)z0 / span);
        const int rx1 = (int)floor((double)x1 / span);
        const int rz1 = (int)floor((double)z1 / span);

        for (int rz = rz0; rz <= rz1 && n < cap; ++rz) {
            for (int rx = rx0; rx <= rx1 && n < cap; ++rx) {
                Pos p;
                if (!getStructurePos(type, mc, seed, rx, rz, &p)) continue;
                if (!inside(p.x, p.z, x0, z0, x1, z1)) continue;
                if (!isViableStructurePos(type, g, p.x, p.z, 0)) continue;
                if ((kind == SM_DESERT_TEMPLE || kind == SM_JUNGLE_TEMPLE ||
                     kind == SM_MANSION) &&
                    !isViableStructureTerrain(type, g, p.x, p.z))
                    continue;
                if (kind == SM_END_CITY && cdim == DIM_END) {
                    /* terrain check needs End surface noise; skip rather than
                     * emit floating candidates. */
                }

                int y = SM_NO_Y;
                int abandoned = 0;
                StructureVariant sv;
                memset(&sv, 0, sizeof(sv));
                const int biome = getBiomeAt(g, 1, p.x,
                                             kind == SM_ANCIENT_CITY ? -51 : 320, p.z);
                if (getVariant(&sv, type, mc, seed, p.x, p.z, biome)) {
                    if (sv.abandoned) abandoned = 1;
                    if (kind == SM_TRIAL_CHAMBERS) y = sv.y;
                }
                if (kind == SM_ANCIENT_CITY) y = -51;

                out[n].kind = kind;
                out[n].x = p.x;
                out[n].y = y;
                out[n].z = p.z;
                out[n].abandoned = abandoned;
                ++n;
            }
        }
    }
    return n;
}
