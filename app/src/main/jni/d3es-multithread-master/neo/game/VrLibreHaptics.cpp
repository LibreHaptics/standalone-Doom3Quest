/**
 * LibreHaptics (Loom Engine) Spatial Telemetry & Synthesis Bridge for Doom3Quest
 * File: VrLibreHaptics.cpp (ABI v1.1 + LHFX v1.1)
 *
 * Conforms strictly to LibreHaptics ABI v1.1 spatial & modality contract:
 *   - Transport: Non-blocking POSIX UDP 127.0.0.1:19800 (64B single or N*64B batch, max 8)
 *   - Pure normalized unit torso cylinder (ux, y, uz) without Z flattening or flank duplication
 *   - Calibrated TCS anchors: Head Y=+1.35, Feet Y=-1.25, Arms (+/-1.40, 0.35, 0.25),
 *     Hands (+/-1.80, 0.20, 0.50), Heart (-0.30, 0.65, 0.95)
 *   - Explicit EMS modality bits (LH_FLAG_PREFER_EMS vs LH_FLAG_SUPPRESS_EMS) on every packet
 *   - Deterministic FNV-1a 32-bit effect_hash at byte offset 0x3C (shared across batch packets)
 *   - Zero background threads, zero heap allocations on hot path
 */

#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#define LH_UDP_IMPLEMENTATION
#include "VrLibreHaptics.h"

#include <math.h>
#include <string.h>
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

#ifndef LH_STANDALONE_TEST
#include "../sys/platform.h"
#include "../framework/Common.h"
#include "../framework/CVarSystem.h"
#include "../framework/DeclEntityDef.h"
#include "../framework/Game.h"
#include "GameBase.h"
#include "Game_local.h"
#include "Player.h"
#include "Weapon.h"
#include "WorldSpawn.h"
#include "Vr.h"
#include "gamesys/SysCvar.h"
#endif

/* ============================================================================
 * Calibrated TCS Anchor Points (LibreHaptics ABI v1.1)
 * ============================================================================ */

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

static const float LH_TCS_ARM_X            =  1.40f;
static const float LH_TCS_ARM_Y            =  0.35f;
static const float LH_TCS_ARM_Z            =  0.25f;
static const float LH_TCS_HAND_X           =  1.80f;
static const float LH_TCS_HAND_Y           =  0.20f;
static const float LH_TCS_HAND_Z           =  0.50f;
static const float LH_TCS_SHOULDER_X       =  0.68f;
static const float LH_TCS_SHOULDER_Y       =  0.60f;
static const float LH_TCS_SHOULDER_FRONT_Z =  0.92f;
static const float LH_TCS_SHOULDER_BACK_Z  = -0.92f;
static const float LH_TCS_HEAD_Y           =  1.35f;
static const float LH_TCS_FEET_Y           = -1.25f;
static const float LH_TCS_HEART_X          = -0.30f;
static const float LH_TCS_HEART_Y          =  0.65f;
static const float LH_TCS_HEART_Z          =  0.95f;

/* ============================================================================
 * Runtime State (main thread only, zero background threads, rate-limited)
 * ============================================================================ */

typedef struct {
    bool     initialized;
    bool     debug_logging;

    int      last_health;
    int      last_armor;
    int      last_air_pct;
    bool     last_airless;
    bool     was_stabilised;
    bool     was_dead;

    uint64_t last_damage_ms;
    uint64_t last_fall_damage_ms;
    uint64_t last_explosion_ms;
    uint64_t last_shake_ms;
    uint64_t last_landing_ms;
    uint64_t last_teleport_ms;
    uint64_t last_step_ms;
    uint64_t last_chainsaw_fire_ms;
    uint64_t last_chainsaw_ems_ms;
    uint64_t last_chainsaw_idle_ms;
    uint64_t last_chaingun_spin_ms;
    uint64_t last_bfg_charge_ms;
    uint64_t last_bfg_fire_ms;
    uint64_t last_grabber_hold_ms;
    uint64_t last_artifact_ms;
    uint64_t last_reload_ms;
    uint64_t last_switch_ms;
    uint64_t last_flashlight_ms;
    uint64_t last_heal_ms;
    uint64_t last_armor_pickup_ms;
    uint64_t last_pickup_ammo_ms;
    uint64_t last_pickup_weapon_ms;
    uint64_t last_pda_touch_ms;
    uint64_t last_pda_alarm_ms;

    uint32_t active_sustained_mask;

    uint64_t last_heartbeat_ms;
    uint64_t next_heartbeat_dub_ms;
    float    pending_dub_energy;
    uint64_t last_oxygen_ms;
} LH_D3Q_RuntimeState;

static LH_D3Q_RuntimeState g_lh = {};

#ifdef LH_STANDALONE_TEST
static uint64_t g_lh_test_now_ms = 0ULL;

void LH_D3Q_SetTestNowMs(uint64_t now_ms) {
    g_lh_test_now_ms = now_ms;
}
#endif

#ifndef LH_STANDALONE_TEST
static char g_lh_synced_host[64] = "";
static int  g_lh_synced_port     = 0;
#endif

static uint64_t lh_now_ms(void);

static const struct {
    uint32_t    bit;
    const char *tag;
} kD3QSustainedDefs[] = {
    { (uint32_t)LH_D3Q_SUST_BFG_CHARGE,    "BFGCharge"    },
    { (uint32_t)LH_D3Q_SUST_CHAINGUN_SPIN, "ChaingunSpin" },
    { (uint32_t)LH_D3Q_SUST_GRABBER_HOLD,  "GrabberHold"  },
    { (uint32_t)LH_D3Q_SUST_CHAINSAW_IDLE, "ChainsawIdle" },
    { (uint32_t)LH_D3Q_SUST_CHAINSAW_HIT,  "ChainsawHit"  },
    { (uint32_t)LH_D3Q_SUST_CHAINSAW_FIRE, "ChainsawFire" }
};

void LH_D3Q_StopSustained(uint32_t bit_mask) {
    uint32_t to_stop = g_lh.active_sustained_mask & bit_mask;
    if (to_stop == 0u) {
        return;
    }
    g_lh.active_sustained_mask &= ~to_stop;
    LH_EventPacket stops[sizeof(kD3QSustainedDefs) / sizeof(kD3QSustainedDefs[0])];
    size_t stop_count = 0;
    for (size_t i = 0; i < sizeof(kD3QSustainedDefs) / sizeof(kD3QSustainedDefs[0]); ++i) {
        if ((to_stop & kD3QSustainedDefs[i].bit) != 0u) {
            uint32_t h = lh_fnv1a_hash(kD3QSustainedDefs[i].tag);
            if (h != 0u) {
                stops[stop_count++] = lh_make_stop_by_hash(h, true);
            }
        }
    }
    if (stop_count > 0) {
        (void)lh_udp_send_batch(stops, stop_count);
    }
}

void LH_D3Q_StopAllSustained(void) {
    LH_D3Q_StopSustained(0xFFFFFFFFu);
}

uint32_t LH_D3Q_GetActiveSustainedMask(void) {
    return g_lh.active_sustained_mask;
}

/* ============================================================================
 * Utility Helpers
 * ============================================================================ */

static inline float lh_clampf(float v, float lo, float hi) {
    if (!isfinite(v)) return lo;
    return (v < lo) ? lo : ((v > hi) ? hi : v);
}

static inline bool lh_vec3_finite(const float v[3]) {
    return (v != NULL) && isfinite(v[0]) && isfinite(v[1]) && isfinite(v[2]);
}

static uint64_t lh_now_ms(void) {
#ifdef LH_STANDALONE_TEST
    if (g_lh_test_now_ms > 0ULL) {
        return g_lh_test_now_ms;
    }
#endif
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)(ts.tv_nsec / 1000000ULL);
}

static int lh_strcasecmp(const char *a, const char *b) {
    if (!a || !b) return (a == b) ? 0 : (a ? 1 : -1);
    while (*a && *b) {
        int ca = tolower((unsigned char)*a++);
        int cb = tolower((unsigned char)*b++);
        if (ca != cb) return ca - cb;
    }
    return tolower((unsigned char)*a) - tolower((unsigned char)*b);
}

static int lh_strncasecmp(const char *a, const char *b, size_t n) {
    if (!a || !b) return (a == b) ? 0 : (a ? 1 : -1);
    for (size_t i = 0; i < n; i++) {
        int ca = tolower((unsigned char)a[i]);
        int cb = tolower((unsigned char)b[i]);
        if (ca != cb || ca == 0) return ca - cb;
    }
    return 0;
}

static bool lh_str_contains_ci(const char *haystack, const char *needle) {
    if (!haystack || !needle || !needle[0]) return false;
    size_t nlen = strlen(needle);
    for (const char *p = haystack; *p; p++) {
        if (lh_strncasecmp(p, needle, nlen) == 0) {
            return true;
        }
    }
    return false;
}

static LH_EventPacket lh_make_packet(
    uint8_t bus_id,
    uint8_t zone_hint,
    uint16_t flags,
    float x, float y, float z,
    float spread,
    float energy,
    float sharpness,
    float base_freq_hz,
    float freq_glide_hz,
    float decay_ms,
    uint8_t wave_shape
) {
    LH_EventPacket pkt;
    memset(&pkt, 0, sizeof(pkt));
    pkt.target_display_time_ns = 0;
    pkt.sequence_id            = 0;
    pkt.bus_id                 = bus_id;
    pkt.payload_type           = (uint8_t)LH_PAYLOAD_PARAMETRIC;
    pkt.zone_hint              = zone_hint;
    pkt.flags                  = flags;
    pkt.entry_pos[0]           = lh_clampf(x, -2.0f, 2.0f);
    pkt.entry_pos[1]           = lh_clampf(y, -2.0f, 2.0f);
    pkt.entry_pos[2]           = lh_clampf(z, -2.0f, 2.0f);
    pkt.spread_radius          = lh_clampf(spread, 0.01f, 2.50f);

    pkt.payload.synth.energy           = lh_clampf(energy, 0.0f, 2.0f);
    pkt.payload.synth.attack_sharpness = lh_clampf(sharpness, 0.0f, 1.0f);
    pkt.payload.synth.base_freq_hz     = lh_clampf(base_freq_hz, 5.0f, 500.0f);
    pkt.payload.synth.freq_glide_hz    = lh_clampf(freq_glide_hz, -450.0f, 450.0f);
    pkt.payload.synth.decay_ms         = lh_clampf(decay_ms, 10.0f, 2000.0f);
    pkt.payload.synth.wave_shape       = wave_shape;
    pkt.payload.synth.effect_hash      = 0u;
    return pkt;
}

static void lh_log_debug(const char *tag, const LH_EventPacket *pkt) {
    if (!g_lh.debug_logging || !pkt) return;
#ifndef LH_STANDALONE_TEST
    if (common) {
        common->Printf(
            "[LH] %s hash=0x%08X bus=%u zone=%u flags=0x%04X pos=(%.2f,%.2f,%.2f) spread=%.2f E=%.2f sharp=%.2f f=%.0fHz d=%.0fms\n",
            tag ? tag : "(null)",
            (unsigned)pkt->payload.synth.effect_hash,
            (unsigned)pkt->bus_id,
            (unsigned)pkt->zone_hint,
            (unsigned)pkt->flags,
            pkt->entry_pos[0], pkt->entry_pos[1], pkt->entry_pos[2],
            pkt->spread_radius,
            pkt->payload.synth.energy,
            pkt->payload.synth.attack_sharpness,
            pkt->payload.synth.base_freq_hz,
            pkt->payload.synth.decay_ms
        );
    }
#else
    (void)tag;
#endif
}

static bool lh_emit_one(const char *tag, const LH_EventPacket *pkt) {
    if (!pkt) return false;
    LH_EventPacket stamped = *pkt;
    if (stamped.payload_type == (uint8_t)LH_PAYLOAD_PARAMETRIC &&
        (stamped.flags & (uint16_t)LH_FLAG_PENETRATION) == 0u &&
        stamped.payload.synth.effect_hash == 0u &&
        tag && tag[0]) {
        stamped.payload.synth.effect_hash = lh_fnv1a_hash(tag);
    }
    lh_log_debug(tag, &stamped);
    return lh_udp_send(&stamped);
}

static bool lh_emit_batch(const char *tag, const LH_EventPacket *pkts, size_t count) {
    if (!pkts || count == 0) return false;
    uint32_t tag_hash = (tag && tag[0]) ? lh_fnv1a_hash(tag) : 0u;
    if (tag_hash == 0u) {
        lh_log_debug(tag, &pkts[0]);
        return lh_udp_send_batch(pkts, count);
    }

    bool all_ok = true;
    size_t offset = 0;
    while (offset < count) {
        size_t chunk = count - offset;
        if (chunk > LH_UDP_MAX_BATCH_PACKETS) {
            chunk = LH_UDP_MAX_BATCH_PACKETS;
        }
        LH_EventPacket stamped[LH_UDP_MAX_BATCH_PACKETS];
        for (size_t i = 0; i < chunk; ++i) {
            stamped[i] = pkts[offset + i];
            if (stamped[i].payload_type == (uint8_t)LH_PAYLOAD_PARAMETRIC &&
                (stamped[i].flags & (uint16_t)LH_FLAG_PENETRATION) == 0u &&
                stamped[i].payload.synth.effect_hash == 0u) {
                stamped[i].payload.synth.effect_hash = tag_hash;
            }
        }
        if (offset == 0) {
            lh_log_debug(tag, &stamped[0]);
        }
        if (!lh_udp_send_batch(stamped, chunk)) {
            all_ok = false;
        }
        offset += chunk;
    }
    return all_ok;
}

/* ============================================================================
 * Spatial Projection: idTech 4 3D (+Z Up, +X Fwd, +Y Left) -> LibreHaptics TCS
 * ============================================================================ */

LH_D3Q_TcsHitPoint LH_D3Q_ProjectWorldDelta(
    float dx,
    float dy,
    float dz,
    float torso_yaw_deg,
    bool has_exact_height
) {
    LH_D3Q_TcsHitPoint out;
    memset(&out, 0, sizeof(out));

    if (!isfinite(dx) || !isfinite(dy) || !isfinite(dz) || !isfinite(torso_yaw_deg)) {
        out.x = 0.0f;
        out.y = 0.15f;
        out.z = 1.0f;
        out.zone_hint = (uint8_t)LH_ZONE_TORSO;
        out.is_headshot = false;
        return out;
    }

    float yaw_rad = torso_yaw_deg * (float)(M_PI / 180.0);
    float cos_y = cosf(yaw_rad);
    float sin_y = sinf(yaw_rad);

    /* idTech 4 right-handed basis (+Z up, yaw=0 -> forward=+X, left=+Y):
     *   forward = ( cosYaw,  sinYaw, 0)
     *   left    = (-sinYaw,  cosYaw, 0)
     *   right   = ( sinYaw, -cosYaw, 0)
     */
    float local_forward = dx * cos_y + dy * sin_y;
    float local_right   = dx * sin_y - dy * cos_y;
    float horiz_len     = sqrtf(local_right * local_right + local_forward * local_forward);

    float ux = 0.0f;
    float uz = 1.0f;
    if (horiz_len > 0.01f) {
        ux = local_right / horiz_len;
        uz = local_forward / horiz_len;
    }

    float tcs_y = 0.15f;
    uint8_t zone = (uint8_t)LH_ZONE_TORSO;
    bool headshot = false;

    /* Doom 3 units = inches (standing eye ~68u, chest center ~46..50u above feet) */
    if (has_exact_height && horiz_len < 180.0f) {
        if (dz > 18.0f) {
            tcs_y = LH_TCS_HEAD_Y;
            zone = (uint8_t)LH_ZONE_HEAD;
            headshot = true;
        } else if (dz < -26.0f) {
            tcs_y = LH_TCS_FEET_Y;
            zone = (uint8_t)LH_ZONE_FEET;
        } else {
            tcs_y = lh_clampf(dz / 22.0f, -0.82f, 0.82f);
        }
    } else {
        float total_dist = sqrtf(horiz_len * horiz_len + dz * dz);
        if (total_dist > 0.01f) {
            float sin_elev = dz / total_dist;
            if (sin_elev > 0.72f) {
                tcs_y = LH_TCS_HEAD_Y;
                zone = (uint8_t)LH_ZONE_HEAD;
                headshot = true;
            } else if (sin_elev < -0.72f) {
                tcs_y = LH_TCS_FEET_Y;
                zone = (uint8_t)LH_ZONE_FEET;
            } else {
                tcs_y = lh_clampf(sin_elev * 1.15f, -0.80f, 0.80f);
            }
        }
    }

    /* Pure normalized unit torso cylinder (ux, y, uz) — flank & vest-plane mapping belong to LoomLiteEngine */
    float tcs_x = lh_clampf(ux, -1.0f, 1.0f);
    float tcs_z = lh_clampf(uz, -1.0f, 1.0f);

    if (zone == (uint8_t)LH_ZONE_HEAD) {
        tcs_x = lh_clampf(ux * 0.35f, -0.40f, 0.40f);
        tcs_z = lh_clampf(uz * 0.80f, -0.80f, 0.80f);
    } else if (zone == (uint8_t)LH_ZONE_FEET) {
        tcs_x = lh_clampf(ux * 0.30f, -0.35f, 0.35f);
        tcs_z = lh_clampf(uz * 0.40f, -0.45f, 0.45f);
    }

    out.x = tcs_x;
    out.y = tcs_y;
    out.z = tcs_z;
    out.zone_hint = zone;
    out.is_headshot = headshot;
    return out;
}

/* ============================================================================
 * Damage Classification & Synthesis (idPlayer::Damage)
 * ============================================================================ */

LH_D3Q_DamageKind LH_D3Q_ClassifyDamageDef(
    const char *damage_def_name,
    bool dict_burn,
    bool dict_no_air,
    bool dict_has_radius,
    bool attacker_is_world
) {
    const char *n = damage_def_name ? damage_def_name : "";

    /* 1. Falling damage */
    if (lh_str_contains_ci(n, "fall")) {
        return LH_D3Q_DMG_FALL;
    }

    /* 2. Mars surface suffocation / vacuum */
    if (dict_no_air ||
        lh_str_contains_ci(n, "noair") ||
        lh_str_contains_ci(n, "no_air") ||
        lh_str_contains_ci(n, "suffoc") ||
        lh_str_contains_ci(n, "drown")) {
        return LH_D3Q_DMG_SUFFOCATE;
    }

    /* 3. Crushing / movers / telefrag */
    if (lh_str_contains_ci(n, "crush") ||
        lh_str_contains_ci(n, "mover") ||
        lh_str_contains_ci(n, "telefrag") ||
        lh_str_contains_ci(n, "squeeze")) {
        return LH_D3Q_DMG_CRUSH;
    }

    /* 4. Explosive splash / rockets / barrels / grenades / BFG overcharge */
    if (lh_str_contains_ci(n, "splash") ||
        lh_str_contains_ci(n, "explos") ||
        lh_str_contains_ci(n, "rocket") ||
        lh_str_contains_ci(n, "grenade") ||
        lh_str_contains_ci(n, "barrel") ||
        lh_str_contains_ci(n, "overcharge") ||
        lh_str_contains_ci(n, "blast") ||
        lh_str_contains_ci(n, "mortar") ||
        (dict_has_radius && !lh_str_contains_ci(n, "fire") && !lh_str_contains_ci(n, "plasma") && !lh_str_contains_ci(n, "bfg"))) {
        return LH_D3Q_DMG_EXPLOSION;
    }

    /* 5. Electrical shock / lightning / electrical arcs (explicitly exclude "archvile" so Arch-Vile reaches DMG_FIRE) */
    if (!lh_str_contains_ci(n, "archvile") &&
        (lh_str_contains_ci(n, "shock") ||
         lh_str_contains_ci(n, "lightning") ||
         lh_str_contains_ci(n, "electric") ||
         lh_str_contains_ci(n, "tesla") ||
         lh_str_contains_ci(n, "emp") ||
         lh_str_contains_ci(n, "electric_arc") ||
         lh_str_contains_ci(n, "arc_"))) {
        return LH_D3Q_DMG_SHOCK;
    }

    /* 6. Environmental burn / lava / acid / toxic / steam / pain triggers */
    if (lh_str_contains_ci(n, "acid") ||
        lh_str_contains_ci(n, "slime") ||
        lh_str_contains_ci(n, "toxic") ||
        lh_str_contains_ci(n, "lava") ||
        lh_str_contains_ci(n, "steam") ||
        lh_str_contains_ci(n, "paintrigger") ||
        lh_str_contains_ci(n, "trigger") ||
        lh_str_contains_ci(n, "burn") ||
        (dict_burn && attacker_is_world)) {
        return LH_D3Q_DMG_BURN;
    }

    /* 7. Plasma / energy projectiles (Plasma Gun, BFG, Cacodemon, Wraith, Lost Soul energy) */
    if (lh_str_contains_ci(n, "plasma") ||
        lh_str_contains_ci(n, "bfg") ||
        lh_str_contains_ci(n, "cacodemon") ||
        lh_str_contains_ci(n, "energy") ||
        lh_str_contains_ci(n, "beam") ||
        lh_str_contains_ci(n, "laser") ||
        lh_str_contains_ci(n, "rail")) {
        return LH_D3Q_DMG_PLASMA;
    }

    /* 8. Demon fireballs & directed flame attacks (Imp, Arch-Vile, Mancubus, Vulgar, Hell Knight, Lost Soul) */
    if (lh_str_contains_ci(n, "fireball") ||
        lh_str_contains_ci(n, "flame") ||
        lh_str_contains_ci(n, "mancubus") ||
        lh_str_contains_ci(n, "archvile") ||
        lh_str_contains_ci(n, "vile") ||
        lh_str_contains_ci(n, "vulgar") ||
        lh_str_contains_ci(n, "lostsoul") ||
        lh_str_contains_ci(n, "fire") ||
        dict_burn) {
        return LH_D3Q_DMG_FIRE;
    }

    /* 9. Demon claws / bites / punches / melee attacks */
    if (lh_str_contains_ci(n, "melee") ||
        lh_str_contains_ci(n, "claw") ||
        lh_str_contains_ci(n, "bite") ||
        lh_str_contains_ci(n, "swipe") ||
        lh_str_contains_ci(n, "punch") ||
        lh_str_contains_ci(n, "fists") ||
        lh_str_contains_ci(n, "chainsaw") ||
        lh_str_contains_ci(n, "zombie") ||
        lh_str_contains_ci(n, "imp") ||
        lh_str_contains_ci(n, "pinky") ||
        lh_str_contains_ci(n, "hellknight") ||
        lh_str_contains_ci(n, "demon") ||
        lh_str_contains_ci(n, "trite") ||
        lh_str_contains_ci(n, "tick") ||
        lh_str_contains_ci(n, "maggot") ||
        lh_str_contains_ci(n, "cherub") ||
        lh_str_contains_ci(n, "wraith") ||
        lh_str_contains_ci(n, "tentacle") ||
        lh_str_contains_ci(n, "berserk")) {
        return LH_D3Q_DMG_MELEE;
    }

    /* 10. Ballistic / Hitscan default (Z-Sec, Commando, Turret, Shotgun, Pistol, Machinegun, Chaingun) */
    return LH_D3Q_DMG_BULLET;
}

bool LH_D3Q_ProcessDamage(
    int health_dmg,
    int armor_save,
    int armor_remaining,
    LH_D3Q_DamageKind kind,
    bool is_headshot_location,
    const float source_pos[3],
    const float fallback_dir_to_player[3],
    const float player_chest_pos[3],
    float torso_yaw_deg,
    bool has_exact_source_height
) {
    if (health_dmg < 0) health_dmg = 0;
    if (armor_save < 0) armor_save = 0;
    int total_dmg = health_dmg + armor_save;
    if (total_dmg <= 0) {
        return false;
    }

    uint64_t now = lh_now_ms();
    g_lh.last_damage_ms = now;

    /* Project 3D hit location into pure TCS coordinates */
    LH_D3Q_TcsHitPoint hit;
    hit.x = 0.0f;
    hit.y = 0.18f;
    hit.z = 1.0f;
    hit.zone_hint = (uint8_t)LH_ZONE_TORSO;
    hit.is_headshot = false;

    if (lh_vec3_finite(source_pos) && lh_vec3_finite(player_chest_pos)) {
        float dx = source_pos[0] - player_chest_pos[0];
        float dy = source_pos[1] - player_chest_pos[1];
        float dz = source_pos[2] - player_chest_pos[2];
        if (dx * dx + dy * dy + dz * dz > 0.01f) {
            hit = LH_D3Q_ProjectWorldDelta(dx, dy, dz, torso_yaw_deg, has_exact_source_height);
        }
    } else if (lh_vec3_finite(fallback_dir_to_player)) {
        /* idTech 4 'dir' travels FROM source TOWARD player -> negate to point toward source */
        float dx = -fallback_dir_to_player[0];
        float dy = -fallback_dir_to_player[1];
        float dz = -fallback_dir_to_player[2];
        if (dx * dx + dy * dy + dz * dz > 0.0001f) {
            hit = LH_D3Q_ProjectWorldDelta(dx * 100.0f, dy * 100.0f, dz * 100.0f, torso_yaw_deg, false);
        }
    }

    /* Skeletal hit-group headshot override from idTech 4 damageGroups */
    if (is_headshot_location &&
        kind != LH_D3Q_DMG_FALL &&
        kind != LH_D3Q_DMG_SUFFOCATE &&
        kind != LH_D3Q_DMG_EXPLOSION) {
        hit.is_headshot = true;
        hit.zone_hint = (uint8_t)LH_ZONE_HEAD;
        hit.y = LH_TCS_HEAD_Y;
        hit.x = lh_clampf(hit.x * 0.35f, -0.40f, 0.40f);
        hit.z = lh_clampf(hit.z * 0.80f, -0.80f, 0.80f);
    }

    const char *tag = "DamageBullet";
    float energy    = lh_clampf(0.32f + (float)total_dmg * 0.015f, 0.36f, 1.35f);
    float sharpness = 0.90f;
    float base_freq = 185.0f;
    float glide     = -105.0f;
    float decay_ms  = 98.0f;
    float spread    = 0.30f;
    uint8_t wave    = (uint8_t)LH_WAVE_IMPULSE;
    uint16_t flags  = (uint16_t)LH_FLAG_ACTIVE_BRAKING;
    bool prefer_ems = false;
    bool emit_fall_waist = false;
    bool emit_dual_shock_arms = false;
    bool armor_modulatable = false;
    bool is_bullet_hit = false;

    if (hit.is_headshot) {
        flags |= (uint16_t)LH_FLAG_HEADSHOT;
    }

    switch (kind) {
        case LH_D3Q_DMG_FALL:
            g_lh.last_fall_damage_ms = now;
            tag = "DamageFall";
            hit.x = 0.0f;
            hit.y = LH_TCS_FEET_Y;
            hit.z = 0.0f;
            hit.zone_hint = (uint8_t)LH_ZONE_FEET;
            hit.is_headshot = false;
            flags &= (uint16_t)(~LH_FLAG_HEADSHOT);
            energy    = lh_clampf(0.38f + (float)total_dmg / 32.0f, 0.38f, 1.30f);
            sharpness = 0.55f;
            base_freq = 44.0f;
            glide     = -14.0f;
            decay_ms  = 180.0f;
            spread    = 0.65f;
            wave      = (uint8_t)LH_WAVE_SINE;
            prefer_ems = false;
            emit_fall_waist = true;
            break;

        case LH_D3Q_DMG_SUFFOCATE:
            tag = "DamageSuffocate";
            hit.x = 0.0f;
            hit.y = 0.30f;
            hit.z = 0.88f;
            hit.zone_hint = (uint8_t)LH_ZONE_TORSO;
            hit.is_headshot = false;
            flags = (uint16_t)LH_FLAG_NONE;
            energy    = lh_clampf(0.35f + (float)total_dmg * 0.015f, 0.35f, 0.88f);
            sharpness = 0.18f;
            base_freq = 36.0f;
            glide     = -10.0f;
            decay_ms  = 250.0f;
            spread    = 0.85f;
            wave      = (uint8_t)LH_WAVE_SINE;
            prefer_ems = false;
            break;

        case LH_D3Q_DMG_EXPLOSION:
            tag = "DamageExplosion";
            energy    = lh_clampf(0.75f + (float)total_dmg / 60.0f, 0.75f, 1.35f);
            sharpness = 0.38f;
            base_freq = 28.0f;
            glide     = -10.0f;
            decay_ms  = 390.0f;
            spread    = 1.15f;
            wave      = (uint8_t)LH_WAVE_NOISE;
            flags    |= (uint16_t)LH_FLAG_BYPASS_LIMITER;
            prefer_ems = false;
            break;

        case LH_D3Q_DMG_SHOCK:
            tag = "DamageShock";
            energy    = lh_clampf(0.45f + (float)total_dmg * 0.016f, 0.45f, 1.35f);
            if (total_dmg >= 45) {
                flags |= (uint16_t)LH_FLAG_BYPASS_LIMITER;
            }
            sharpness = 0.98f;
            base_freq = 265.0f;
            glide     = 35.0f;
            decay_ms  = 125.0f;
            spread    = 0.58f;
            wave      = (uint8_t)LH_WAVE_SQUARE;
            prefer_ems = false;
            emit_dual_shock_arms = true;
            armor_modulatable = true;
            break;

        case LH_D3Q_DMG_PLASMA:
            tag = "DamagePlasma";
            energy    = lh_clampf(0.38f + (float)total_dmg * 0.016f, 0.38f, 1.35f);
            if (total_dmg >= 45) {
                flags |= (uint16_t)LH_FLAG_BYPASS_LIMITER;
            }
            sharpness = 0.95f;
            base_freq = 225.0f;
            glide     = -85.0f;
            decay_ms  = 105.0f;
            spread    = 0.34f;
            wave      = (uint8_t)LH_WAVE_SQUARE;
            prefer_ems = false;
            armor_modulatable = true;
            break;

        case LH_D3Q_DMG_FIRE:
            tag = "DamageFire";
            energy    = lh_clampf(0.38f + (float)total_dmg * 0.015f, 0.38f, 1.30f);
            sharpness = 0.65f;
            base_freq = 145.0f;
            glide     = -45.0f;
            decay_ms  = 140.0f;
            spread    = 0.48f;
            wave      = (uint8_t)LH_WAVE_NOISE;
            prefer_ems = false;
            armor_modulatable = true;
            break;

        case LH_D3Q_DMG_BURN:
            tag = "DamageBurn";
            energy    = lh_clampf(0.28f + (float)total_dmg * 0.014f, 0.28f, 0.95f);
            sharpness = 0.24f;
            base_freq = 112.0f;
            glide     = 22.0f;
            decay_ms  = 190.0f;
            spread    = 0.72f;
            wave      = (uint8_t)LH_WAVE_NOISE;
            prefer_ems = false;
            break;

        case LH_D3Q_DMG_CRUSH:
            tag = "DamageCrush";
            energy    = lh_clampf(0.45f + (float)total_dmg * 0.018f, 0.45f, 1.35f);
            if (total_dmg >= 45) {
                flags |= (uint16_t)LH_FLAG_BYPASS_LIMITER;
            }
            sharpness = 0.60f;
            base_freq = 48.0f;
            glide     = -14.0f;
            decay_ms  = 210.0f;
            spread    = 0.80f;
            wave      = (uint8_t)LH_WAVE_SINE;
            prefer_ems = false;
            break;

        case LH_D3Q_DMG_MELEE:
            tag = "DamageMelee";
            energy    = lh_clampf(0.36f + (float)total_dmg * 0.016f, 0.36f, 1.32f);
            if (total_dmg >= 45) {
                flags |= (uint16_t)LH_FLAG_BYPASS_LIMITER;
            }
            sharpness = 0.92f;
            base_freq = 140.0f;
            glide     = -68.0f;
            decay_ms  = 105.0f;
            spread    = 0.38f;
            wave      = (uint8_t)LH_WAVE_NOISE;
            prefer_ems = false;
            armor_modulatable = true;
            break;

        case LH_D3Q_DMG_BULLET:
        default:
            is_bullet_hit = true;
            tag = "DamageBullet";
            energy    = lh_clampf(0.32f + (float)total_dmg * 0.015f, 0.36f, 1.35f);
            if (total_dmg >= 45) {
                flags |= (uint16_t)LH_FLAG_BYPASS_LIMITER;
            }
            sharpness = 0.96f;
            base_freq = 190.0f;
            glide     = -112.0f;
            decay_ms  = 98.0f;
            spread    = 0.30f;
            wave      = (uint8_t)LH_WAVE_IMPULSE;
            prefer_ems = false;
            armor_modulatable = true;
            break;
    }

    /* Armor absorption modulation: harder/higher metallic profile when armor takes the majority */
    bool armor_majority = (armor_save > 0 && armor_save >= health_dmg);
    bool armor_full     = (armor_save > 0 && health_dmg == 0);
    bool armor_shatter  = (armor_save > 0 && armor_remaining == 0);

    if (armor_modulatable && armor_majority) {
        tag       = "DamageArmor";
        base_freq = lh_clampf(base_freq * 1.26f, 95.0f, 340.0f);
        spread    = lh_clampf(spread * 1.45f, 0.34f, 0.78f);
        if (armor_full) {
            sharpness  = lh_clampf(sharpness * 0.78f, 0.35f, 0.80f);
        }
        prefer_ems = false;
    }

    flags |= (uint16_t)(prefer_ems ? LH_FLAG_PREFER_EMS : LH_FLAG_SUPPRESS_EMS);

    LH_EventPacket batch[5];
    size_t count = 0;

    bool has_dir_info = lh_vec3_finite(source_pos) || lh_vec3_finite(fallback_dir_to_player);
    bool emit_c2_penetration = (is_bullet_hit && has_dir_info && !armor_majority &&
                                !hit.is_headshot && hit.zone_hint == (uint8_t)LH_ZONE_TORSO &&
                                total_dmg >= 40);
    if (emit_c2_penetration) {
        float depth = lh_clampf(0.55f + ((float)total_dmg - 40.0f) / 60.0f * 0.45f, 0.55f, 1.0f);
        float exit_energy = lh_clampf(energy * 0.85f, 0.45f, 1.35f);
        batch[count++] = lh_make_penetration_packet(
            hit.x, hit.y, hit.z,
            -hit.x, 0.0f, -hit.z,
            depth,
            exit_energy,
            0.22f,
            LH_BUS_CRITICAL_IMPACT,
            LH_ZONE_TORSO,
            flags
        );
    } else {
        /* 1 clean directional packet on pure TCS unit cylinder */
        batch[count++] = lh_make_packet(
            (uint8_t)LH_BUS_CRITICAL_IMPACT,
            hit.zone_hint,
            flags,
            hit.x, hit.y, hit.z,
            spread,
            energy,
            sharpness,
            base_freq,
            glide,
            decay_ms,
            wave
        );
    }

    if (hit.is_headshot && count < 5) {
        /* Upper-chest / collarbone shockwave so vest-only players feel crisp headshots */
        batch[count++] = lh_make_packet(
            (uint8_t)LH_BUS_CRITICAL_IMPACT,
            (uint8_t)LH_ZONE_TORSO,
            (uint16_t)(LH_FLAG_ACTIVE_BRAKING | LH_FLAG_SUPPRESS_EMS | (flags & LH_FLAG_BYPASS_LIMITER)),
            hit.x, 0.72f, (hit.z < -0.15f) ? -0.92f : 0.92f,
            0.45f,
            lh_clampf(energy * 0.84f, 0.45f, 1.25f),
            0.90f,
            175.0f,
            -75.0f,
            115.0f,
            (uint8_t)LH_WAVE_TRIANGLE
        );
    }

    if (emit_fall_waist && count < 5) {
        batch[count++] = lh_make_packet(
            (uint8_t)LH_BUS_CRITICAL_IMPACT,
            (uint8_t)LH_ZONE_TORSO,
            (uint16_t)LH_FLAG_SUPPRESS_EMS,
            0.0f, -0.75f, 0.0f,
            0.70f,
            energy * 0.72f,
            0.45f,
            52.0f,
            -15.0f,
            145.0f,
            (uint8_t)LH_WAVE_SINE
        );
    }

    if (emit_dual_shock_arms && count + 2 <= 5) {
        batch[count++] = lh_make_packet(
            (uint8_t)LH_BUS_CRITICAL_IMPACT,
            (uint8_t)LH_ZONE_ARM_LEFT,
            (uint16_t)(LH_FLAG_ACTIVE_BRAKING | LH_FLAG_PREFER_EMS),
            -LH_TCS_ARM_X, LH_TCS_ARM_Y, LH_TCS_ARM_Z,
            0.25f,
            energy * 0.72f,
            0.96f,
            250.0f,
            30.0f,
            92.0f,
            (uint8_t)LH_WAVE_SQUARE
        );
        batch[count++] = lh_make_packet(
            (uint8_t)LH_BUS_CRITICAL_IMPACT,
            (uint8_t)LH_ZONE_ARM_RIGHT,
            (uint16_t)(LH_FLAG_ACTIVE_BRAKING | LH_FLAG_PREFER_EMS),
            LH_TCS_ARM_X, LH_TCS_ARM_Y, LH_TCS_ARM_Z,
            0.25f,
            energy * 0.72f,
            0.96f,
            250.0f,
            30.0f,
            92.0f,
            (uint8_t)LH_WAVE_SQUARE
        );
    }

    if (armor_shatter && count < 5) {
        LH_EventPacket shatter = lh_make_packet(
            (uint8_t)LH_BUS_CRITICAL_IMPACT,
            (uint8_t)LH_ZONE_TORSO,
            (uint16_t)(LH_FLAG_ACTIVE_BRAKING | LH_FLAG_SUPPRESS_EMS),
            0.0f, 0.25f, 1.0f,
            0.78f,
            0.80f,
            0.88f,
            285.0f,
            -165.0f,
            135.0f,
            (uint8_t)LH_WAVE_TRIANGLE
        );
        shatter.payload.synth.effect_hash = lh_fnv1a_hash("ArmorBreak");
        batch[count++] = shatter;
    }

    return lh_emit_batch(tag, batch, count);
}

/* ============================================================================
 * Weapon Recoil Helper (Dominant Arm + Shoulder Stock + Optional 2H Off-Hand)
 * ============================================================================ */

static bool lh_emit_weapon_recoil(
    const char *tag,
    bool is_left_hand,
    bool is_stabilised,
    float energy,
    float sharpness,
    float freq_hz,
    float glide_hz,
    float decay_ms,
    uint8_t wave_shape,
    float shoulder_ratio,
    float offhand_ratio,
    bool prefer_ems,
    float torso_spread_override,
    uint16_t extra_shared_flags
) {
    bool right_hand = !is_left_hand;
    float dom_arm_x = right_hand ? LH_TCS_ARM_X : -LH_TCS_ARM_X;
    float off_arm_x = right_hand ? -LH_TCS_ARM_X : LH_TCS_ARM_X;
    float shoulder_x = right_hand ? LH_TCS_SHOULDER_X : -LH_TCS_SHOULDER_X;

    uint8_t dom_zone = right_hand ? (uint8_t)LH_ZONE_ARM_RIGHT : (uint8_t)LH_ZONE_ARM_LEFT;
    uint8_t off_zone = right_hand ? (uint8_t)LH_ZONE_ARM_LEFT  : (uint8_t)LH_ZONE_ARM_RIGHT;
    uint16_t arm_flags = (uint16_t)(
        LH_FLAG_ACTIVE_BRAKING |
        (prefer_ems ? LH_FLAG_PREFER_EMS : LH_FLAG_SUPPRESS_EMS) |
        extra_shared_flags
    );
    uint16_t shoulder_flags = (uint16_t)(
        LH_FLAG_ACTIVE_BRAKING |
        LH_FLAG_SUPPRESS_EMS |
        extra_shared_flags
    );

    LH_EventPacket batch[3];
    size_t count = 0;

    /* 1. Firing arm kick */
    batch[count++] = lh_make_packet(
        (uint8_t)LH_BUS_WEAPON_RECOIL,
        dom_zone,
        arm_flags,
        dom_arm_x, LH_TCS_ARM_Y, LH_TCS_ARM_Z,
        0.18f,
        energy,
        sharpness,
        freq_hz,
        glide_hz,
        decay_ms,
        wave_shape
    );

    /* 2. Shoulder stock kick on upper chest (vibro vest, suppresses EMS duplication) */
    float eff_shoulder = shoulder_ratio;
    if (is_stabilised && shoulder_ratio > 0.05f) {
        eff_shoulder = lh_clampf(eff_shoulder + 0.14f, 0.58f, 1.18f);
    }
    if (eff_shoulder > 0.05f) {
        float torso_decay_ms = decay_ms * 1.45f;
        if (torso_decay_ms < 85.0f) {
            torso_decay_ms = 85.0f;
        }
        float torso_spread = (torso_spread_override > 0.01f)
            ? torso_spread_override
            : ((eff_shoulder >= 0.98f) ? 1.05f : 0.42f);
        batch[count++] = lh_make_packet(
            (uint8_t)LH_BUS_WEAPON_RECOIL,
            (uint8_t)LH_ZONE_TORSO,
            shoulder_flags,
            shoulder_x, LH_TCS_SHOULDER_Y, LH_TCS_SHOULDER_FRONT_Z,
            torso_spread,
            energy * eff_shoulder,
            lh_clampf(sharpness * 0.85f, 0.30f, 0.90f),
            lh_clampf(freq_hz * 0.82f, 25.0f, 220.0f),
            glide_hz * 0.60f,
            torso_decay_ms,
            wave_shape
        );
    }

    /* 3. Off-hand grip kick when two-handed weapon stabilisation is engaged */
    if (is_stabilised && offhand_ratio > 0.05f) {
        batch[count++] = lh_make_packet(
            (uint8_t)LH_BUS_WEAPON_RECOIL,
            off_zone,
            arm_flags,
            off_arm_x, LH_TCS_ARM_Y, LH_TCS_ARM_Z,
            0.18f,
            energy * offhand_ratio,
            lh_clampf(sharpness * 0.90f, 0.40f, 0.92f),
            freq_hz * 1.05f,
            glide_hz * 0.80f,
            decay_ms * 0.85f,
            wave_shape
        );
    }

    return lh_emit_batch(tag, batch, count);
}

/* ============================================================================
 * Doom 3 + RoE Arsenal Processing
 * ============================================================================ */

bool LH_D3Q_ProcessWeaponFire(
    LH_D3Q_WeaponId weapon,
    bool is_left_hand,
    bool is_stabilised,
    float power_scale
) {
    float pscale = isfinite(power_scale) ? lh_clampf(power_scale, 0.25f, 2.0f) : 1.0f;
    bool right_hand = !is_left_hand;
    float dom_arm_x = right_hand ? LH_TCS_ARM_X : -LH_TCS_ARM_X;
    float off_arm_x = right_hand ? -LH_TCS_ARM_X : LH_TCS_ARM_X;
    float sh_x      = right_hand ? LH_TCS_SHOULDER_X : -LH_TCS_SHOULDER_X;
    uint8_t dom_zone = right_hand ? (uint8_t)LH_ZONE_ARM_RIGHT : (uint8_t)LH_ZONE_ARM_LEFT;
    uint8_t off_zone = right_hand ? (uint8_t)LH_ZONE_ARM_LEFT  : (uint8_t)LH_ZONE_ARM_RIGHT;

    switch (weapon) {
        case LH_D3Q_WEAP_PISTOL:
            return lh_emit_weapon_recoil(
                "Pistol", is_left_hand, is_stabilised,
                0.54f, 0.90f, 155.0f, -55.0f, 48.0f,
                (uint8_t)LH_WAVE_IMPULSE, 0.52f, 0.45f, true, 0.34f, 0u
            );

        case LH_D3Q_WEAP_SHOTGUN:
            return lh_emit_weapon_recoil(
                "Shotgun", is_left_hand, is_stabilised,
                0.96f, 0.94f, 64.0f, -30.0f, 88.0f,
                (uint8_t)LH_WAVE_NOISE, 0.92f, 0.72f, true, 0.85f, 0u
            );

        case LH_D3Q_WEAP_DOUBLE_BARREL:
            /* RoE Super Shotgun: massive double blast + wide shoulder wrap, canonical tag "Shotgun2x" */
            return lh_emit_weapon_recoil(
                "Shotgun2x", is_left_hand, is_stabilised,
                1.26f, 0.96f, 44.0f, -20.0f, 128.0f,
                (uint8_t)LH_WAVE_NOISE, 1.08f, 0.85f, true, 1.05f, 0u
            );

        case LH_D3Q_WEAP_MACHINEGUN:
            return lh_emit_weapon_recoil(
                "MachineGun", is_left_hand, is_stabilised,
                0.62f, 0.88f, 130.0f, -45.0f, 52.0f,
                (uint8_t)LH_WAVE_IMPULSE, 0.72f, 0.55f, true, 0.48f, 0u
            );

        case LH_D3Q_WEAP_CHAINGUN:
            return lh_emit_weapon_recoil(
                "Chaingun", is_left_hand, is_stabilised,
                0.80f, 0.90f, 88.0f, -35.0f, 60.0f,
                (uint8_t)LH_WAVE_NOISE, 0.84f, 0.72f, true, 0.58f, 0u
            );

        case LH_D3Q_WEAP_HANDGRENADE:
            return lh_emit_weapon_recoil(
                "HandGrenadeThrow", is_left_hand, false,
                0.48f, 0.62f, 105.0f, -25.0f, 52.0f,
                (uint8_t)LH_WAVE_SINE, 0.16f, 0.0f, false, 0.34f, 0u
            );

        case LH_D3Q_WEAP_PLASMAGUN:
            return lh_emit_weapon_recoil(
                "PlasmaGun", is_left_hand, is_stabilised,
                0.68f, 0.94f, 235.0f, -55.0f, 56.0f,
                (uint8_t)LH_WAVE_SQUARE, 0.58f, 0.52f, true, 0.55f, 0u
            );

        case LH_D3Q_WEAP_ROCKETLAUNCHER: {
            LH_EventPacket batch[4];
            size_t count = 0;
            batch[count++] = lh_make_packet(
                (uint8_t)LH_BUS_WEAPON_RECOIL, dom_zone,
                (uint16_t)(LH_FLAG_ACTIVE_BRAKING | LH_FLAG_PREFER_EMS),
                dom_arm_x, LH_TCS_ARM_Y, LH_TCS_ARM_Z, 0.25f,
                1.08f, 0.84f, 42.0f, -15.0f, 150.0f, (uint8_t)LH_WAVE_NOISE
            );
            batch[count++] = lh_make_packet(
                (uint8_t)LH_BUS_WEAPON_RECOIL, (uint8_t)LH_ZONE_TORSO,
                (uint16_t)LH_FLAG_SUPPRESS_EMS,
                sh_x, LH_TCS_SHOULDER_Y, LH_TCS_SHOULDER_FRONT_Z, 1.15f,
                1.14f, 0.52f, 32.0f, -12.0f, 215.0f, (uint8_t)LH_WAVE_NOISE
            );
            batch[count++] = lh_make_packet(
                (uint8_t)LH_BUS_ENVIRONMENT, (uint8_t)LH_ZONE_TORSO,
                (uint16_t)LH_FLAG_SUPPRESS_EMS,
                sh_x * 0.85f, 0.45f, LH_TCS_SHOULDER_BACK_Z, 0.85f,
                0.72f, 0.35f, 28.0f, -10.0f, 240.0f, (uint8_t)LH_WAVE_NOISE
            );
            if (is_stabilised) {
                batch[count++] = lh_make_packet(
                    (uint8_t)LH_BUS_WEAPON_RECOIL, off_zone,
                    (uint16_t)(LH_FLAG_ACTIVE_BRAKING | LH_FLAG_PREFER_EMS),
                    off_arm_x, LH_TCS_ARM_Y, LH_TCS_ARM_Z, 0.22f,
                    0.82f, 0.80f, 46.0f, -12.0f, 130.0f, (uint8_t)LH_WAVE_NOISE
                );
            }
            return lh_emit_batch("RocketLauncher", batch, count);
        }

        case LH_D3Q_WEAP_BFG: {
            /* BFG-9000 massive energy discharge scaled by charge power (0.25 .. 1.0) */
            LH_D3Q_StopSustained((uint32_t)LH_D3Q_SUST_BFG_CHARGE);
            g_lh.last_bfg_fire_ms = lh_now_ms();
            float norm = lh_clampf(pscale, 0.35f, 1.25f);
            LH_EventPacket batch[3];
            size_t count = 0;
            batch[count++] = lh_make_packet(
                (uint8_t)LH_BUS_WEAPON_RECOIL, dom_zone,
                (uint16_t)(LH_FLAG_ACTIVE_BRAKING | LH_FLAG_BYPASS_LIMITER | LH_FLAG_PREFER_EMS),
                dom_arm_x, LH_TCS_ARM_Y, LH_TCS_ARM_Z, 0.28f,
                lh_clampf(1.00f + 0.32f * norm, 1.00f, 1.38f),
                0.96f, 110.0f, -55.0f, 195.0f, (uint8_t)LH_WAVE_SQUARE
            );
            batch[count++] = lh_make_packet(
                (uint8_t)LH_BUS_WEAPON_RECOIL, (uint8_t)LH_ZONE_TORSO,
                (uint16_t)(LH_FLAG_BYPASS_LIMITER | LH_FLAG_SUPPRESS_EMS),
                sh_x * 0.45f, 0.25f, LH_TCS_SHOULDER_FRONT_Z, 1.25f,
                lh_clampf(1.02f + 0.32f * norm, 1.02f, 1.38f),
                0.48f, 30.0f, -12.0f, 280.0f, (uint8_t)LH_WAVE_NOISE
            );
            if (is_stabilised) {
                batch[count++] = lh_make_packet(
                    (uint8_t)LH_BUS_WEAPON_RECOIL, off_zone,
                    (uint16_t)(LH_FLAG_ACTIVE_BRAKING | LH_FLAG_PREFER_EMS),
                    off_arm_x, LH_TCS_ARM_Y, LH_TCS_ARM_Z, 0.26f,
                    lh_clampf(0.85f + 0.28f * norm, 0.85f, 1.22f),
                    0.94f, 120.0f, -50.0f, 175.0f, (uint8_t)LH_WAVE_SQUARE
                );
            }
            return lh_emit_batch("BFGFire", batch, count);
        }

        case LH_D3Q_WEAP_SOULCUBE: {
            LH_EventPacket batch[2];
            batch[0] = lh_make_packet(
                (uint8_t)LH_BUS_WEAPON_RECOIL, dom_zone,
                (uint16_t)(LH_FLAG_ACTIVE_BRAKING | LH_FLAG_PREFER_EMS),
                dom_arm_x, LH_TCS_ARM_Y, LH_TCS_ARM_Z, 0.22f,
                0.80f, 0.86f, 135.0f, 80.0f, 135.0f, (uint8_t)LH_WAVE_TRIANGLE
            );
            batch[1] = lh_make_packet(
                (uint8_t)LH_BUS_WEAPON_RECOIL, (uint8_t)LH_ZONE_TORSO,
                (uint16_t)LH_FLAG_SUPPRESS_EMS,
                0.0f, 0.35f, 0.92f, 0.65f,
                0.56f, 0.45f, 75.0f, 55.0f, 185.0f, (uint8_t)LH_WAVE_SINE
            );
            return lh_emit_batch("SoulCubeFire", batch, 2);
        }

        default:
            return false;
    }
}

bool LH_D3Q_ProcessWeaponMelee(
    LH_D3Q_WeaponId weapon,
    bool is_left_hand,
    bool did_hit,
    bool hit_flesh
) {
    uint64_t now = lh_now_ms();

    switch (weapon) {
        case LH_D3Q_WEAP_FISTS:
            if (did_hit) {
                return lh_emit_weapon_recoil(
                    "FistsHit", is_left_hand, false,
                    hit_flesh ? 0.88f : 0.78f,
                    0.92f,
                    hit_flesh ? 96.0f : 170.0f,
                    -40.0f,
                    hit_flesh ? 76.0f : 62.0f,
                    (uint8_t)(hit_flesh ? LH_WAVE_NOISE : LH_WAVE_TRIANGLE),
                    0.56f, 0.0f, true, 0.42f, 0u
                );
            } else {
                /* Empty air swing: subtle kinetic whoosh without EMS */
                return lh_emit_weapon_recoil(
                    "FistsSwing", is_left_hand, false,
                    0.26f, 0.32f, 70.0f, -18.0f, 42.0f,
                    (uint8_t)LH_WAVE_SINE, 0.0f, 0.0f, false, 0.0f, 0u
                );
            }

        case LH_D3Q_WEAP_FLASHLIGHT:
            if (did_hit) {
                return lh_emit_weapon_recoil(
                    "FlashlightMelee", is_left_hand, false,
                    hit_flesh ? 0.84f : 0.76f,
                    0.94f,
                    hit_flesh ? 145.0f : 220.0f,
                    -65.0f,
                    66.0f,
                    (uint8_t)LH_WAVE_TRIANGLE,
                    0.50f, 0.0f, true, 0.42f, 0u
                );
            } else {
                return lh_emit_weapon_recoil(
                    "FlashlightSwing", is_left_hand, false,
                    0.24f, 0.35f, 82.0f, -20.0f, 38.0f,
                    (uint8_t)LH_WAVE_SINE, 0.0f, 0.0f, false, 0.0f, 0u
                );
            }

        case LH_D3Q_WEAP_CHAINSAW: {
            if (now - g_lh.last_chainsaw_fire_ms < 75ULL) {
                return false;
            }
            g_lh.last_chainsaw_fire_ms = now;
            const uint16_t sust_flags = (uint16_t)(LH_FLAG_REPLACE_BY_HASH | LH_FLAG_SUSTAINED);
            if (did_hit) {
                /* Continuous vibro + Anti-Tetanus pulsed arm EMS (>= 280 ms cadence, 55 ms decay -> >= 225 ms gap) */
                bool pulse_ems = (g_lh.last_chainsaw_ems_ms == 0ULL ||
                                  now < g_lh.last_chainsaw_ems_ms ||
                                  (now - g_lh.last_chainsaw_ems_ms) >= 280ULL);
                if (pulse_ems) {
                    g_lh.last_chainsaw_ems_ms = now;
                }
                bool sent = lh_emit_weapon_recoil(
                    "ChainsawHit", is_left_hand, false,
                    0.94f, 0.94f, 118.0f, 20.0f, pulse_ems ? 55.0f : 82.0f,
                    (uint8_t)LH_WAVE_SQUARE, 0.68f, 0.0f, pulse_ems, 0.62f, sust_flags
                );
                g_lh.active_sustained_mask |= (uint32_t)LH_D3Q_SUST_CHAINSAW_HIT;
                return sent;
            } else {
                /* Empty air chainsaw revving: zero EMS, continuous square/triangle vibro */
                bool sent = lh_emit_weapon_recoil(
                    "ChainsawFire", is_left_hand, false,
                    0.56f, 0.78f, 86.0f, 12.0f, 74.0f,
                    (uint8_t)LH_WAVE_TRIANGLE, 0.34f, 0.0f, false, 0.48f, sust_flags
                );
                g_lh.active_sustained_mask |= (uint32_t)LH_D3Q_SUST_CHAINSAW_FIRE;
                return sent;
            }
        }

        default:
            return false;
    }
}

bool LH_D3Q_ProcessWeaponCharge(
    LH_D3Q_WeaponId weapon,
    bool is_left_hand,
    bool is_stabilised,
    float charge_norm
) {
    uint64_t now = lh_now_ms();
    float c = lh_clampf(charge_norm, 0.0f, 1.0f);
    bool right_hand = !is_left_hand;
    float dom_arm_x = right_hand ? LH_TCS_ARM_X : -LH_TCS_ARM_X;
    uint8_t dom_zone = right_hand ? (uint8_t)LH_ZONE_ARM_RIGHT : (uint8_t)LH_ZONE_ARM_LEFT;
    const uint16_t sust_flags = (uint16_t)(LH_FLAG_SUPPRESS_EMS | LH_FLAG_REPLACE_BY_HASH | LH_FLAG_SUSTAINED);

    if (weapon == LH_D3Q_WEAP_BFG) {
        /* Suppress trailing BFGCharge pulses during the 0.5 s SHADERPARM_RED fade-out after BFGFire */
        if (g_lh.last_bfg_fire_ms != 0 && now - g_lh.last_bfg_fire_ms < 600ULL) {
            return false;
        }
        if (now - g_lh.last_bfg_charge_ms < 75ULL) {
            return false;
        }
        g_lh.last_bfg_charge_ms = now;

        LH_EventPacket batch[2];
        size_t count = 0;
        batch[count++] = lh_make_packet(
            (uint8_t)LH_BUS_WEAPON_RECOIL, dom_zone,
            sust_flags,
            dom_arm_x, LH_TCS_ARM_Y, LH_TCS_ARM_Z, 0.24f,
            0.24f + 0.68f * c,
            0.35f + 0.40f * c,
            55.0f + 185.0f * c,
            28.0f,
            72.0f,
            (uint8_t)LH_WAVE_TRIANGLE
        );
        if (c >= 0.45f || is_stabilised) {
            batch[count++] = lh_make_packet(
                (uint8_t)LH_BUS_WEAPON_RECOIL, (uint8_t)LH_ZONE_TORSO,
                sust_flags,
                0.0f, 0.35f, 0.90f, 0.72f,
                0.18f + 0.52f * c,
                0.28f + 0.25f * c,
                38.0f + 60.0f * c,
                16.0f,
                85.0f,
                (uint8_t)LH_WAVE_SINE
            );
        }
        g_lh.active_sustained_mask |= (uint32_t)LH_D3Q_SUST_BFG_CHARGE;
        return lh_emit_batch("BFGCharge", batch, count);
    }

    if (weapon == LH_D3Q_WEAP_CHAINGUN) {
        if (now - g_lh.last_chaingun_spin_ms < 70ULL) {
            return false;
        }
        g_lh.last_chaingun_spin_ms = now;

        LH_EventPacket pkt = lh_make_packet(
            (uint8_t)LH_BUS_WEAPON_RECOIL, dom_zone,
            sust_flags,
            dom_arm_x, LH_TCS_ARM_Y, LH_TCS_ARM_Z, 0.22f,
            0.22f + 0.34f * c,
            0.38f + 0.22f * c,
            55.0f + 95.0f * c,
            18.0f,
            66.0f,
            (uint8_t)LH_WAVE_TRIANGLE
        );
        g_lh.active_sustained_mask |= (uint32_t)LH_D3Q_SUST_CHAINGUN_SPIN;
        return lh_emit_one("ChaingunSpin", &pkt);
    }

    return false;
}

bool LH_D3Q_ProcessWeaponAction(
    LH_D3Q_WeaponAction action,
    bool is_left_hand,
    bool is_stabilised
) {
    uint64_t now = lh_now_ms();
    bool right_hand = !is_left_hand;
    float dom_arm_x = right_hand ? LH_TCS_ARM_X : -LH_TCS_ARM_X;
    float off_arm_x = right_hand ? -LH_TCS_ARM_X : LH_TCS_ARM_X;
    uint8_t dom_zone = right_hand ? (uint8_t)LH_ZONE_ARM_RIGHT : (uint8_t)LH_ZONE_ARM_LEFT;
    uint8_t off_zone = right_hand ? (uint8_t)LH_ZONE_ARM_LEFT  : (uint8_t)LH_ZONE_ARM_RIGHT;

    switch (action) {
        case LH_D3Q_WACT_RELOAD: {
            if (now - g_lh.last_reload_ms < 100ULL) return false;
            g_lh.last_reload_ms = now;
            LH_EventPacket batch[2];
            size_t count = 0;
            batch[count++] = lh_make_packet(
                (uint8_t)LH_BUS_UI_FEEDBACK, dom_zone,
                (uint16_t)(LH_FLAG_ACTIVE_BRAKING | LH_FLAG_SUPPRESS_EMS),
                dom_arm_x, LH_TCS_ARM_Y, LH_TCS_ARM_Z, 0.16f,
                0.28f, 0.80f, 155.0f, -30.0f, 40.0f, (uint8_t)LH_WAVE_IMPULSE
            );
            if (is_stabilised) {
                batch[count++] = lh_make_packet(
                    (uint8_t)LH_BUS_UI_FEEDBACK, off_zone,
                    (uint16_t)(LH_FLAG_ACTIVE_BRAKING | LH_FLAG_SUPPRESS_EMS),
                    off_arm_x, LH_TCS_ARM_Y, LH_TCS_ARM_Z, 0.16f,
                    0.18f, 0.72f, 165.0f, -25.0f, 36.0f, (uint8_t)LH_WAVE_IMPULSE
                );
            }
            return lh_emit_batch("WeaponReload", batch, count);
        }

        case LH_D3Q_WACT_RELOAD_FINISH: {
            if (now - g_lh.last_reload_ms < 80ULL) return false;
            g_lh.last_reload_ms = now;
            LH_EventPacket pkt = lh_make_packet(
                (uint8_t)LH_BUS_UI_FEEDBACK, dom_zone,
                (uint16_t)(LH_FLAG_ACTIVE_BRAKING | LH_FLAG_SUPPRESS_EMS),
                dom_arm_x, LH_TCS_ARM_Y, LH_TCS_ARM_Z, 0.18f,
                0.34f, 0.84f, 185.0f, -35.0f, 42.0f, (uint8_t)LH_WAVE_IMPULSE
            );
            return lh_emit_one("WeaponReloadFinish", &pkt);
        }

        case LH_D3Q_WACT_SWITCH: {
            if (now - g_lh.last_switch_ms < 100ULL) return false;
            g_lh.last_switch_ms = now;
            LH_EventPacket pkt = lh_make_packet(
                (uint8_t)LH_BUS_UI_FEEDBACK, (uint8_t)LH_ZONE_TORSO,
                (uint16_t)(LH_FLAG_ACTIVE_BRAKING | LH_FLAG_SUPPRESS_EMS),
                right_hand ? 0.55f : -0.55f, -0.45f, 0.85f, 0.18f,
                0.24f, 0.68f, 140.0f, -22.0f, 40.0f, (uint8_t)LH_WAVE_IMPULSE
            );
            return lh_emit_one("WeaponSwitch", &pkt);
        }

        case LH_D3Q_WACT_FLASHLIGHT_TOGGLE: {
            if (now - g_lh.last_flashlight_ms < 100ULL) return false;
            g_lh.last_flashlight_ms = now;
            /* Subtle tactile click on off-hand shoulder/upper torso (canonical "Flashlight" hash 0xE7060113) */
            bool off_right = is_left_hand;
            LH_EventPacket pkt = lh_make_packet(
                (uint8_t)LH_BUS_UI_FEEDBACK, (uint8_t)LH_ZONE_TORSO,
                (uint16_t)(LH_FLAG_ACTIVE_BRAKING | LH_FLAG_SUPPRESS_EMS),
                off_right ? 0.72f : -0.72f, 0.78f, 0.96f, 0.20f,
                0.19f, 0.82f, 175.0f, -40.0f, 40.0f, (uint8_t)LH_WAVE_IMPULSE
            );
            return lh_emit_one("Flashlight", &pkt);
        }

        case LH_D3Q_WACT_GRENADE_PIN: {
            LH_EventPacket pkt = lh_make_packet(
                (uint8_t)LH_BUS_WEAPON_RECOIL, dom_zone,
                (uint16_t)(LH_FLAG_ACTIVE_BRAKING | LH_FLAG_SUPPRESS_EMS),
                dom_arm_x, LH_TCS_ARM_Y, LH_TCS_ARM_Z, 0.16f,
                0.36f, 0.85f, 195.0f, 22.0f, 38.0f, (uint8_t)LH_WAVE_IMPULSE
            );
            return lh_emit_one("HandGrenadePin", &pkt);
        }

        case LH_D3Q_WACT_SOULCUBE_READY: {
            LH_EventPacket pkt = lh_make_packet(
                (uint8_t)LH_BUS_PLAYER_VITALS, (uint8_t)LH_ZONE_TORSO,
                (uint16_t)LH_FLAG_SUPPRESS_EMS,
                0.0f, 0.35f, 0.95f, 0.75f,
                0.58f, 0.42f, 82.0f, 68.0f, 240.0f, (uint8_t)LH_WAVE_SINE
            );
            return lh_emit_one("SoulCubeReady", &pkt);
        }

        case LH_D3Q_WACT_SOULCUBE_RETURN: {
            LH_EventPacket batch[2];
            batch[0] = lh_make_packet(
                (uint8_t)LH_BUS_PLAYER_VITALS, dom_zone,
                (uint16_t)LH_FLAG_SUPPRESS_EMS,
                dom_arm_x, LH_TCS_ARM_Y, LH_TCS_ARM_Z, 0.22f,
                0.48f, 0.50f, 115.0f, -35.0f, 110.0f, (uint8_t)LH_WAVE_SINE
            );
            batch[1] = lh_make_packet(
                (uint8_t)LH_BUS_PLAYER_VITALS, (uint8_t)LH_ZONE_TORSO,
                (uint16_t)LH_FLAG_SUPPRESS_EMS,
                0.0f, 0.30f, 0.95f, 0.72f,
                0.52f, 0.28f, 72.0f, 32.0f, 185.0f, (uint8_t)LH_WAVE_SINE
            );
            return lh_emit_batch("SoulCubeReturn", batch, 2);
        }

        case LH_D3Q_WACT_CHAINSAW_IDLE: {
            if (now - g_lh.last_chainsaw_idle_ms < 180ULL) return false;
            g_lh.last_chainsaw_idle_ms = now;
            LH_EventPacket pkt = lh_make_packet(
                (uint8_t)LH_BUS_WEAPON_RECOIL, dom_zone,
                (uint16_t)(LH_FLAG_SUPPRESS_EMS | LH_FLAG_REPLACE_BY_HASH),
                dom_arm_x, LH_TCS_ARM_Y, LH_TCS_ARM_Z, 0.20f,
                0.16f, 0.24f, 48.0f, 4.0f, 140.0f, (uint8_t)LH_WAVE_TRIANGLE
            );
            g_lh.active_sustained_mask |= (uint32_t)LH_D3Q_SUST_CHAINSAW_IDLE;
            return lh_emit_one("ChainsawIdle", &pkt);
        }

        default:
            return false;
    }
}

bool LH_D3Q_ProcessGrabber(
    LH_D3Q_GrabberAction action,
    bool is_left_hand,
    bool is_stabilised,
    float intensity_norm
) {
    uint64_t now = lh_now_ms();
    float k = lh_clampf(intensity_norm, 0.0f, 1.0f);
    bool right_hand = !is_left_hand;
    float dom_arm_x = right_hand ? LH_TCS_ARM_X : -LH_TCS_ARM_X;
    uint8_t dom_zone = right_hand ? (uint8_t)LH_ZONE_ARM_RIGHT : (uint8_t)LH_ZONE_ARM_LEFT;

    switch (action) {
        case LH_D3Q_GRAB_HOLD: {
            if (now - g_lh.last_grabber_hold_ms < 75ULL) return false;
            g_lh.last_grabber_hold_ms = now;
            LH_EventPacket pkt = lh_make_packet(
                (uint8_t)LH_BUS_WEAPON_RECOIL, dom_zone,
                (uint16_t)(LH_FLAG_SUPPRESS_EMS | LH_FLAG_REPLACE_BY_HASH | LH_FLAG_SUSTAINED),
                dom_arm_x, LH_TCS_ARM_Y, LH_TCS_ARM_Z, 0.22f,
                0.38f + 0.30f * k,
                0.42f + 0.20f * k,
                135.0f + 45.0f * k,
                15.0f,
                95.0f,
                (uint8_t)LH_WAVE_TRIANGLE
            );
            g_lh.active_sustained_mask |= (uint32_t)LH_D3Q_SUST_GRABBER_HOLD;
            return lh_emit_one("GrabberHold", &pkt);
        }

        case LH_D3Q_GRAB_CATCH_PROJECTILE:
            /* Parrying an enemy fireball/projectile mid-air -> sharp EMS catch kick */
            return lh_emit_weapon_recoil(
                "GrabberCatch", is_left_hand, is_stabilised,
                0.86f, 0.94f, 210.0f, -75.0f, 75.0f,
                (uint8_t)LH_WAVE_SQUARE, 0.52f, 0.45f, true, 0.50f, 0u
            );

        case LH_D3Q_GRAB_LAUNCH:
            /* High-impulse plasma launch */
            return lh_emit_weapon_recoil(
                "GrabberLaunch", is_left_hand, is_stabilised,
                0.98f, 0.92f, 92.0f, -40.0f, 112.0f,
                (uint8_t)LH_WAVE_SQUARE, 0.72f, 0.58f, true, 0.65f, 0u
            );

        default:
            return false;
    }
}

bool LH_D3Q_ProcessArtifact(const char *powerup_name) {
    uint64_t now = lh_now_ms();
    if (now - g_lh.last_artifact_ms < 250ULL) {
        return false;
    }
    g_lh.last_artifact_ms = now;

    /* Subtle tonal shift per RoE Artifact powerup (Helltime / Berserk / Invulnerability) */
    float base_hz  = 42.0f;
    float glide_hz = 115.0f;
    if (powerup_name && lh_str_contains_ci(powerup_name, "berserk")) {
        base_hz  = 34.0f;
        glide_hz = 75.0f;
    } else if (powerup_name && lh_str_contains_ci(powerup_name, "invul")) {
        base_hz  = 64.0f;
        glide_hz = 135.0f;
    }

    /* Single central torso packet (|z| < 0.25 -> Loom wraps symmetrically to front & back) */
    LH_EventPacket pkt = lh_make_packet(
        (uint8_t)LH_BUS_PLAYER_VITALS, (uint8_t)LH_ZONE_TORSO,
        (uint16_t)(LH_FLAG_BYPASS_LIMITER | LH_FLAG_SUPPRESS_EMS),
        0.0f, 0.22f, 0.0f, 1.15f,
        1.15f, 0.56f, base_hz, glide_hz, 360.0f, (uint8_t)LH_WAVE_TRIANGLE
    );
    return lh_emit_one("ArtifactActivate", &pkt);
}

/* ============================================================================
 * Environment & World Physics (LH_BUS_ENVIRONMENT, SUPPRESS_EMS)
 * ============================================================================ */

bool LH_D3Q_ProcessExplosion(
    const float explosion_pos[3],
    float radius,
    float dmg_power,
    const float player_chest_pos[3],
    float torso_yaw_deg
) {
    if (!lh_vec3_finite(explosion_pos) || !lh_vec3_finite(player_chest_pos) || !isfinite(torso_yaw_deg)) {
        return false;
    }

    uint64_t now = lh_now_ms();
    if (now - g_lh.last_explosion_ms < 85ULL) {
        return false;
    }

    float dx = explosion_pos[0] - player_chest_pos[0];
    float dy = explosion_pos[1] - player_chest_pos[1];
    float dz = explosion_pos[2] - player_chest_pos[2];
    float dist = sqrtf(dx * dx + dy * dy + dz * dz);

    const float max_radius = 600.0f;
    if (dist > max_radius) {
        return false;
    }

    g_lh.last_explosion_ms = now;

    /* Quadratic distance attenuation scaled by explosion radius & power */
    float norm_dist = dist / max_radius;
    float falloff = (1.0f - norm_dist) * (1.0f - norm_dist);
    float rad_scale = isfinite(radius) && radius > 10.0f ? lh_clampf(radius / 180.0f, 0.70f, 1.35f) : 1.0f;
    float pwr_scale = isfinite(dmg_power) && dmg_power > 0.05f ? lh_clampf(dmg_power, 0.50f, 1.40f) : 1.0f;
    float energy = lh_clampf(falloff * rad_scale * pwr_scale * 1.12f, 0.16f, 1.22f);

    float yaw_rad = torso_yaw_deg * (float)(M_PI / 180.0);
    float cos_y = cosf(yaw_rad);
    float sin_y = sinf(yaw_rad);
    float local_forward = dx * cos_y + dy * sin_y;
    float local_right   = dx * sin_y - dy * cos_y;

    float cx = 0.0f, cy = 0.0f, cz = 0.35f;
    if (dist > 1.0f) {
        cx = lh_clampf((local_right / dist) * 0.58f, -0.68f, 0.68f);
        cy = lh_clampf((dz / dist) * 0.45f, -0.55f, 0.55f);
        cz = lh_clampf((local_forward / dist) * 0.72f, -0.78f, 0.78f);
    }

    /* Sub-bass blast wave (26..38 Hz) */
    float base_hz = lh_clampf(36.0f - 10.0f * falloff, 26.0f, 38.0f);

    LH_EventPacket pkt = lh_make_packet(
        (uint8_t)LH_BUS_ENVIRONMENT,
        (uint8_t)LH_ZONE_TORSO,
        (uint16_t)LH_FLAG_SUPPRESS_EMS,
        cx, cy, cz,
        1.18f,
        energy,
        0.34f,
        base_hz,
        -10.0f,
        345.0f,
        (uint8_t)LH_WAVE_NOISE
    );
    return lh_emit_one("Explosion3D", &pkt);
}

bool LH_D3Q_ProcessScreenShake(float shake_volume, float duration_ms) {
    if (!isfinite(shake_volume) || shake_volume <= 0.10f) {
        return false;
    }

    uint64_t now = lh_now_ms();
    if (now - g_lh.last_shake_ms < 110ULL) {
        return false;
    }
    g_lh.last_shake_ms = now;

    float energy = lh_clampf(shake_volume * 0.65f, 0.18f, 0.96f);
    float decay  = isfinite(duration_ms) ? lh_clampf(duration_ms, 150.0f, 520.0f) : 260.0f;
    float hz     = lh_clampf(26.0f + shake_volume * 14.0f, 26.0f, 44.0f);

    /* Central torso (|z| < 0.25) -> LoomLiteEngine maps symmetrically to front + back vest planes */
    LH_EventPacket pkt = lh_make_packet(
        (uint8_t)LH_BUS_ENVIRONMENT,
        (uint8_t)LH_ZONE_TORSO,
        (uint16_t)LH_FLAG_SUPPRESS_EMS,
        0.0f, -0.10f, 0.0f,
        1.25f,
        energy,
        0.28f,
        hz,
        -8.0f,
        decay,
        (uint8_t)LH_WAVE_NOISE
    );
    return lh_emit_one("ScreenShake", &pkt);
}

bool LH_D3Q_ProcessLanding(float impact_delta) {
    if (!isfinite(impact_delta) || impact_delta <= 6.0f) {
        return false;
    }

    uint64_t now = lh_now_ms();
    if (now - g_lh.last_landing_ms < 150ULL || now - g_lh.last_fall_damage_ms < 140ULL) {
        return false;
    }
    g_lh.last_landing_ms = now;

    float energy = lh_clampf(impact_delta / 32.0f, 0.26f, 0.72f);
    LH_EventPacket pkt = lh_make_packet(
        (uint8_t)LH_BUS_ENVIRONMENT,
        (uint8_t)LH_ZONE_FEET,
        (uint16_t)LH_FLAG_SUPPRESS_EMS,
        0.0f, LH_TCS_FEET_Y, 0.0f,
        0.48f,
        energy,
        0.42f,
        50.0f,
        -14.0f,
        85.0f,
        (uint8_t)LH_WAVE_SINE
    );
    return lh_emit_one("Landing", &pkt);
}

bool LH_D3Q_ProcessTeleport(void) {
    uint64_t now = lh_now_ms();
    if (now - g_lh.last_teleport_ms < 300ULL) {
        return false;
    }
    g_lh.last_teleport_ms = now;

    LH_EventPacket pkt = lh_make_packet(
        (uint8_t)LH_BUS_ENVIRONMENT,
        (uint8_t)LH_ZONE_TORSO,
        (uint16_t)LH_FLAG_SUPPRESS_EMS,
        0.0f, 0.15f, 0.0f,
        1.25f,
        0.82f,
        0.58f,
        75.0f,
        135.0f,
        285.0f,
        (uint8_t)LH_WAVE_TRIANGLE
    );
    return lh_emit_one("Teleport", &pkt);
}

bool LH_D3Q_ProcessFootstep(bool footsteps_enabled, float speed_norm) {
    if (!footsteps_enabled) {
        return false;
    }
    uint64_t now = lh_now_ms();
    if (now - g_lh.last_step_ms < 260ULL) {
        return false;
    }
    g_lh.last_step_ms = now;

    float sp = isfinite(speed_norm) ? lh_clampf(speed_norm, 0.35f, 1.25f) : 0.75f;
    LH_EventPacket pkt = lh_make_packet(
        (uint8_t)LH_BUS_ENVIRONMENT,
        (uint8_t)LH_ZONE_FEET,
        (uint16_t)LH_FLAG_SUPPRESS_EMS,
        0.0f, LH_TCS_FEET_Y, 0.0f,
        0.30f,
        lh_clampf(0.12f + 0.10f * sp, 0.12f, 0.25f),
        0.35f,
        64.0f,
        -14.0f,
        60.0f,
        (uint8_t)LH_WAVE_SINE
    );
    return lh_emit_one("Footstep", &pkt);
}

/* ============================================================================
 * Vitals, Pickups, UAC Healstation & PDA (SUPPRESS_EMS)
 * ============================================================================ */

bool LH_D3Q_ProcessPickup(LH_D3Q_PickupKind kind, int amount, bool is_left_hand) {
    uint64_t now = lh_now_ms();
    bool right_hand = !is_left_hand;

    switch (kind) {
        case LH_D3Q_PICKUP_HEALTH: {
            if (amount <= 0) return false;
            if (now - g_lh.last_heal_ms < 160ULL) return false;
            g_lh.last_heal_ms = now;
            float e = lh_clampf(0.28f + (float)amount * 0.018f, 0.28f, 0.66f);
            LH_EventPacket pkt = lh_make_packet(
                (uint8_t)LH_BUS_PLAYER_VITALS, (uint8_t)LH_ZONE_TORSO,
                (uint16_t)LH_FLAG_SUPPRESS_EMS,
                0.0f, 0.25f, 0.95f, 0.70f,
                e, 0.22f, 76.0f, 35.0f, 160.0f, (uint8_t)LH_WAVE_SINE
            );
            return lh_emit_one("PickupHealth", &pkt);
        }

        case LH_D3Q_PICKUP_ARMOR: {
            if (amount <= 0) return false;
            if (now - g_lh.last_armor_pickup_ms < 140ULL) return false;
            g_lh.last_armor_pickup_ms = now;
            float e = lh_clampf(0.32f + (float)amount * 0.015f, 0.32f, 0.72f);
            LH_EventPacket pkt = lh_make_packet(
                (uint8_t)LH_BUS_PLAYER_VITALS, (uint8_t)LH_ZONE_TORSO,
                (uint16_t)LH_FLAG_SUPPRESS_EMS,
                0.0f, 0.25f, 0.90f, 0.85f,
                e, 0.38f, 128.0f, 55.0f, 155.0f, (uint8_t)LH_WAVE_SINE
            );
            return lh_emit_one("PickupArmor", &pkt);
        }

        case LH_D3Q_PICKUP_AMMO: {
            if (now - g_lh.last_pickup_ammo_ms < 120ULL) return false;
            g_lh.last_pickup_ammo_ms = now;
            LH_EventPacket pkt = lh_make_packet(
                (uint8_t)LH_BUS_UI_FEEDBACK, (uint8_t)LH_ZONE_TORSO,
                (uint16_t)LH_FLAG_SUPPRESS_EMS,
                right_hand ? 0.50f : -0.50f, -0.40f, 0.90f, 0.32f,
                0.30f, 0.62f, 138.0f, 20.0f, 65.0f, (uint8_t)LH_WAVE_SINE
            );
            return lh_emit_one("PickupAmmo", &pkt);
        }

        case LH_D3Q_PICKUP_WEAPON: {
            if (now - g_lh.last_pickup_weapon_ms < 120ULL) return false;
            g_lh.last_pickup_weapon_ms = now;
            LH_EventPacket batch[2];
            batch[0] = lh_make_packet(
                (uint8_t)LH_BUS_UI_FEEDBACK,
                right_hand ? (uint8_t)LH_ZONE_ARM_RIGHT : (uint8_t)LH_ZONE_ARM_LEFT,
                (uint16_t)LH_FLAG_SUPPRESS_EMS,
                right_hand ? LH_TCS_ARM_X : -LH_TCS_ARM_X, LH_TCS_ARM_Y, LH_TCS_ARM_Z, 0.20f,
                0.42f, 0.72f, 150.0f, 25.0f, 55.0f, (uint8_t)LH_WAVE_TRIANGLE
            );
            batch[1] = lh_make_packet(
                (uint8_t)LH_BUS_UI_FEEDBACK, (uint8_t)LH_ZONE_TORSO,
                (uint16_t)LH_FLAG_SUPPRESS_EMS,
                right_hand ? 0.52f : -0.52f, -0.35f, 0.88f, 0.34f,
                0.34f, 0.58f, 120.0f, 20.0f, 75.0f, (uint8_t)LH_WAVE_SINE
            );
            return lh_emit_batch("PickupWeapon", batch, 2);
        }

        default:
            return false;
    }
}

bool LH_D3Q_ProcessHealStation(int new_health, int max_health) {
    uint64_t now = lh_now_ms();
    if (now - g_lh.last_heal_ms < 140ULL) {
        return false;
    }
    g_lh.last_heal_ms = now;

    float frac = (max_health > 0) ? lh_clampf((float)new_health / (float)max_health, 0.0f, 1.0f) : 0.5f;
    float y_pos = lh_clampf(-0.45f + frac * 1.00f, -0.45f, 0.55f);

    LH_EventPacket pkt = lh_make_packet(
        (uint8_t)LH_BUS_PLAYER_VITALS,
        (uint8_t)LH_ZONE_TORSO,
        (uint16_t)LH_FLAG_SUPPRESS_EMS,
        0.0f, y_pos, 0.95f,
        0.68f,
        0.44f,
        0.24f,
        74.0f + 32.0f * frac,
        35.0f,
        175.0f,
        (uint8_t)LH_WAVE_SINE
    );
    return lh_emit_one("HealStation", &pkt);
}

bool LH_D3Q_ProcessPdaEvent(LH_D3Q_PdaEvent event_type, bool weapon_is_left_hand) {
    uint64_t now = lh_now_ms();
    /* PDA is normally held in the off-hand; finger touch happens with the weapon hand */
    bool pda_right    = weapon_is_left_hand;
    bool finger_right = !weapon_is_left_hand;

    uint8_t pda_zone    = pda_right    ? (uint8_t)LH_ZONE_ARM_RIGHT  : (uint8_t)LH_ZONE_ARM_LEFT;
    float   pda_arm_x   = pda_right    ? LH_TCS_ARM_X                : -LH_TCS_ARM_X;
    uint8_t finger_zone = finger_right ? (uint8_t)LH_ZONE_HAND_RIGHT : (uint8_t)LH_ZONE_HAND_LEFT;
    float   finger_x    = finger_right ? LH_TCS_HAND_X               : -LH_TCS_HAND_X;

    switch (event_type) {
        case LH_D3Q_PDA_OPEN: {
            LH_EventPacket pkt = lh_make_packet(
                (uint8_t)LH_BUS_UI_FEEDBACK, pda_zone,
                (uint16_t)LH_FLAG_SUPPRESS_EMS,
                pda_arm_x, LH_TCS_ARM_Y, LH_TCS_ARM_Z, 0.18f,
                0.28f, 0.65f, 125.0f, 52.0f, 46.0f, (uint8_t)LH_WAVE_SINE
            );
            return lh_emit_one("PdaOpen", &pkt);
        }

        case LH_D3Q_PDA_CLOSE: {
            LH_EventPacket pkt = lh_make_packet(
                (uint8_t)LH_BUS_UI_FEEDBACK, pda_zone,
                (uint16_t)LH_FLAG_SUPPRESS_EMS,
                pda_arm_x, LH_TCS_ARM_Y, LH_TCS_ARM_Z, 0.18f,
                0.22f, 0.62f, 148.0f, -45.0f, 38.0f, (uint8_t)LH_WAVE_SINE
            );
            return lh_emit_one("PdaClose", &pkt);
        }

        case LH_D3Q_PDA_TOUCH: {
            if (now - g_lh.last_pda_touch_ms < 60ULL) return false;
            g_lh.last_pda_touch_ms = now;
            LH_EventPacket pkt = lh_make_packet(
                (uint8_t)LH_BUS_UI_FEEDBACK, finger_zone,
                (uint16_t)(LH_FLAG_ACTIVE_BRAKING | LH_FLAG_SUPPRESS_EMS),
                finger_x, LH_TCS_HAND_Y, LH_TCS_HAND_Z, 0.14f,
                0.18f, 0.80f, 195.0f, -30.0f, 36.0f, (uint8_t)LH_WAVE_IMPULSE
            );
            return lh_emit_one("PdaTouch", &pkt);
        }

        case LH_D3Q_PDA_ALARM: {
            if (now - g_lh.last_pda_alarm_ms < 200ULL) return false;
            g_lh.last_pda_alarm_ms = now;
            LH_EventPacket pkt = lh_make_packet(
                (uint8_t)LH_BUS_UI_FEEDBACK, pda_zone,
                (uint16_t)LH_FLAG_SUPPRESS_EMS,
                pda_arm_x, LH_TCS_ARM_Y, LH_TCS_ARM_Z, 0.22f,
                0.34f, 0.72f, 215.0f, 40.0f, 68.0f, (uint8_t)LH_WAVE_TRIANGLE
            );
            return lh_emit_one("PdaAlarm", &pkt);
        }

        default:
            return false;
    }
}

bool LH_D3Q_ProcessDeath(void) {
    g_lh.was_dead = true;
    g_lh.next_heartbeat_dub_ms = 0;

    LH_EventPacket pkt = lh_make_packet(
        (uint8_t)LH_BUS_CRITICAL_IMPACT,
        (uint8_t)LH_ZONE_TORSO,
        (uint16_t)(LH_FLAG_BYPASS_LIMITER | LH_FLAG_SUPPRESS_EMS),
        0.0f, 0.0f, 0.0f,
        1.35f,
        1.25f,
        0.45f,
        30.0f,
        -12.0f,
        540.0f,
        (uint8_t)LH_WAVE_SINE
    );
    bool sent = lh_emit_one("PlayerDeath", &pkt);
    LH_D3Q_StopAllSustained();
    return sent;
}

/* ============================================================================
 * Frame-Ticked Continuous Systems (Heartbeat, Mars Low Oxygen, 2H Lock)
 * ============================================================================ */

void LH_D3Q_ProcessFrameState(
    uint64_t now_ms,
    bool in_game,
    bool is_dead,
    bool in_cinematic,
    int health,
    int armor,
    bool airless,
    int air_pct,
    bool is_left_handed,
    bool is_stabilised,
    bool heartbeat_enabled,
    bool oxygen_enabled
) {
    g_lh.last_health  = health;
    g_lh.last_armor   = armor;
    g_lh.last_airless = airless;
    g_lh.last_air_pct = air_pct;

    if (!in_game || is_dead || in_cinematic) {
        LH_D3Q_StopAllSustained();
        g_lh.next_heartbeat_dub_ms = 0;
        g_lh.was_stabilised = is_stabilised;
        g_lh.was_dead = is_dead;
        return;
    }
    g_lh.was_dead = false;

    /* 1. Two-handed weapon stabilisation lock-in click (off-hand arm) */
    if (is_stabilised && !g_lh.was_stabilised) {
        bool off_right = is_left_handed;
        LH_EventPacket pkt = lh_make_packet(
            (uint8_t)LH_BUS_UI_FEEDBACK,
            off_right ? (uint8_t)LH_ZONE_ARM_RIGHT : (uint8_t)LH_ZONE_ARM_LEFT,
            (uint16_t)(LH_FLAG_ACTIVE_BRAKING | LH_FLAG_SUPPRESS_EMS),
            off_right ? LH_TCS_ARM_X : -LH_TCS_ARM_X, LH_TCS_ARM_Y, LH_TCS_ARM_Z,
            0.16f,
            0.24f, 0.70f, 165.0f, -30.0f, 38.0f, (uint8_t)LH_WAVE_IMPULSE
        );
        (void)lh_emit_one("StabiliseLock", &pkt);
    }
    g_lh.was_stabilised = is_stabilised;

    /* 2. Dynamic Low-HP Heartbeat (lub-dub at (-0.30, 0.65, 0.95), HP 1..30, 72..126 BPM) */
    if (heartbeat_enabled && health > 0 && health <= 30) {
        if (g_lh.next_heartbeat_dub_ms != 0 && now_ms >= g_lh.next_heartbeat_dub_ms) {
            LH_EventPacket dub = lh_make_packet(
                (uint8_t)LH_BUS_PLAYER_VITALS, (uint8_t)LH_ZONE_TORSO,
                (uint16_t)LH_FLAG_SUPPRESS_EMS,
                LH_TCS_HEART_X, LH_TCS_HEART_Y, LH_TCS_HEART_Z,
                0.24f,
                g_lh.pending_dub_energy,
                0.26f, 44.0f, -8.0f, 110.0f, (uint8_t)LH_WAVE_SINE
            );
            (void)lh_emit_one("HeartbeatDub", &dub);
            g_lh.next_heartbeat_dub_ms = 0;
        } else {
            /* 5 HP -> 476 ms (~126 BPM), 30 HP -> 830 ms (~72 BPM) */
            int clamped_hp = (health < 5) ? 5 : health;
            uint64_t interval_ms = (uint64_t)(476 + ((clamped_hp - 5) * 354) / 25);
            if (g_lh.last_heartbeat_ms == 0 || now_ms - g_lh.last_heartbeat_ms >= interval_ms) {
                g_lh.last_heartbeat_ms = now_ms;
                float urgency = lh_clampf((31.0f - (float)health) / 26.0f, 0.25f, 1.0f);
                float lub_e = 0.28f + 0.42f * urgency;
                g_lh.pending_dub_energy = lub_e * 0.72f;
                g_lh.next_heartbeat_dub_ms = now_ms + (uint64_t)(135 - (int)(35.0f * urgency));

                LH_EventPacket lub = lh_make_packet(
                    (uint8_t)LH_BUS_PLAYER_VITALS, (uint8_t)LH_ZONE_TORSO,
                    (uint16_t)LH_FLAG_SUPPRESS_EMS,
                    LH_TCS_HEART_X, LH_TCS_HEART_Y, LH_TCS_HEART_Z,
                    0.26f,
                    lub_e,
                    0.30f, 54.0f, -10.0f, 130.0f, (uint8_t)LH_WAVE_SINE
                );
                (void)lh_emit_one("HeartbeatLub", &lub);
            }
        }
    } else {
        g_lh.next_heartbeat_dub_ms = 0;
    }

    /* 3. Low Oxygen Warning on Mars Surface (<35% air while in vacuum) */
    if (oxygen_enabled && airless && air_pct >= 0 && air_pct < 35 && health > 0) {
        float urgency = lh_clampf((35.0f - (float)air_pct) / 35.0f, 0.15f, 1.0f);
        uint64_t interval_ms = (uint64_t)(1500.0f - 600.0f * urgency); /* 1500ms -> 900ms */
        if (g_lh.last_oxygen_ms == 0 || now_ms - g_lh.last_oxygen_ms >= interval_ms) {
            g_lh.last_oxygen_ms = now_ms;
            LH_EventPacket pkt = lh_make_packet(
                (uint8_t)LH_BUS_PLAYER_VITALS, (uint8_t)LH_ZONE_TORSO,
                (uint16_t)LH_FLAG_SUPPRESS_EMS,
                0.0f, 0.32f, 0.90f,
                0.78f,
                0.30f + 0.34f * urgency,
                0.20f,
                38.0f,
                -10.0f,
                240.0f,
                (uint8_t)LH_WAVE_SINE
            );
            (void)lh_emit_one("LowOxygen", &pkt);
        }
    }
}

/* ============================================================================
 * Interactive Test Effects (lh_test <effect>)
 * ============================================================================ */

bool LH_D3Q_TriggerTestEffect(const char *effect_name, bool is_left_handed, bool is_stabilised) {
    if (!effect_name || effect_name[0] == '\0') return false;

    const float chest[3] = { 0.0f, 0.0f, 46.0f };

    if (lh_strcasecmp(effect_name, "front") == 0) {
        const float src[3] = { 100.0f, 0.0f, 46.0f };
        return LH_D3Q_ProcessDamage(22, 0, 0, LH_D3Q_DMG_BULLET, false, src, NULL, chest, 0.0f, true);
    }
    if (lh_strcasecmp(effect_name, "back") == 0) {
        const float src[3] = { -100.0f, 0.0f, 46.0f };
        return LH_D3Q_ProcessDamage(22, 0, 0, LH_D3Q_DMG_BULLET, false, src, NULL, chest, 0.0f, true);
    }
    if (lh_strcasecmp(effect_name, "left") == 0) {
        const float src[3] = { 0.0f, 100.0f, 46.0f };
        return LH_D3Q_ProcessDamage(22, 0, 0, LH_D3Q_DMG_BULLET, false, src, NULL, chest, 0.0f, true);
    }
    if (lh_strcasecmp(effect_name, "right") == 0) {
        const float src[3] = { 0.0f, -100.0f, 46.0f };
        return LH_D3Q_ProcessDamage(22, 0, 0, LH_D3Q_DMG_BULLET, false, src, NULL, chest, 0.0f, true);
    }
    if (lh_strcasecmp(effect_name, "headshot") == 0) {
        const float src[3] = { 60.0f, 0.0f, 68.0f };
        return LH_D3Q_ProcessDamage(35, 0, 0, LH_D3Q_DMG_BULLET, true, src, NULL, chest, 0.0f, true);
    }
    if (lh_strcasecmp(effect_name, "melee") == 0) {
        const float src[3] = { 60.0f, -20.0f, 48.0f };
        return LH_D3Q_ProcessDamage(24, 0, 0, LH_D3Q_DMG_MELEE, false, src, NULL, chest, 0.0f, true);
    }
    if (lh_strcasecmp(effect_name, "plasma") == 0) {
        const float src[3] = { 90.0f, 15.0f, 50.0f };
        return LH_D3Q_ProcessDamage(26, 0, 0, LH_D3Q_DMG_PLASMA, false, src, NULL, chest, 0.0f, true);
    }
    if (lh_strcasecmp(effect_name, "fire") == 0) {
        const float src[3] = { 90.0f, 0.0f, 48.0f };
        return LH_D3Q_ProcessDamage(24, 0, 0, LH_D3Q_DMG_FIRE, false, src, NULL, chest, 0.0f, true);
    }
    if (lh_strcasecmp(effect_name, "shock") == 0) {
        const float src[3] = { 80.0f, 0.0f, 48.0f };
        return LH_D3Q_ProcessDamage(28, 0, 0, LH_D3Q_DMG_SHOCK, false, src, NULL, chest, 0.0f, true);
    }
    if (lh_strcasecmp(effect_name, "armor") == 0) {
        const float src[3] = { 90.0f, 0.0f, 48.0f };
        return LH_D3Q_ProcessDamage(6, 18, 32, LH_D3Q_DMG_BULLET, false, src, NULL, chest, 0.0f, true);
    }
    if (lh_strcasecmp(effect_name, "fall") == 0) {
        return LH_D3Q_ProcessDamage(28, 0, 0, LH_D3Q_DMG_FALL, false, NULL, NULL, chest, 0.0f, false);
    }
    if (lh_strcasecmp(effect_name, "explosion") == 0) {
        const float exp_pos[3] = { 140.0f, 45.0f, 46.0f };
        g_lh.last_explosion_ms = 0;
        return LH_D3Q_ProcessExplosion(exp_pos, 180.0f, 1.0f, chest, 0.0f);
    }
    if (lh_strcasecmp(effect_name, "shake") == 0) {
        g_lh.last_shake_ms = 0;
        return LH_D3Q_ProcessScreenShake(0.85f, 300.0f);
    }
    if (lh_strcasecmp(effect_name, "landing") == 0) {
        g_lh.last_landing_ms = 0;
        g_lh.last_fall_damage_ms = 0;
        return LH_D3Q_ProcessLanding(18.0f);
    }
    if (lh_strcasecmp(effect_name, "footstep") == 0) {
        g_lh.last_step_ms = 0;
        return LH_D3Q_ProcessFootstep(true, 1.0f);
    }
    if (lh_strcasecmp(effect_name, "fists") == 0) {
        return LH_D3Q_ProcessWeaponMelee(LH_D3Q_WEAP_FISTS, is_left_handed, true, true);
    }
    if (lh_strcasecmp(effect_name, "pistol") == 0) {
        return LH_D3Q_ProcessWeaponFire(LH_D3Q_WEAP_PISTOL, is_left_handed, is_stabilised, 1.0f);
    }
    if (lh_strcasecmp(effect_name, "shotgun") == 0) {
        return LH_D3Q_ProcessWeaponFire(LH_D3Q_WEAP_SHOTGUN, is_left_handed, is_stabilised, 1.0f);
    }
    if (lh_strcasecmp(effect_name, "doublebarrel") == 0 || lh_strcasecmp(effect_name, "shotgun2x") == 0) {
        return LH_D3Q_ProcessWeaponFire(LH_D3Q_WEAP_DOUBLE_BARREL, is_left_handed, is_stabilised, 1.0f);
    }
    if (lh_strcasecmp(effect_name, "machinegun") == 0) {
        return LH_D3Q_ProcessWeaponFire(LH_D3Q_WEAP_MACHINEGUN, is_left_handed, is_stabilised, 1.0f);
    }
    if (lh_strcasecmp(effect_name, "chaingun") == 0) {
        return LH_D3Q_ProcessWeaponFire(LH_D3Q_WEAP_CHAINGUN, is_left_handed, is_stabilised, 1.0f);
    }
    if (lh_strcasecmp(effect_name, "grenade") == 0) {
        return LH_D3Q_ProcessWeaponFire(LH_D3Q_WEAP_HANDGRENADE, is_left_handed, false, 1.0f);
    }
    if (lh_strcasecmp(effect_name, "plasmagun") == 0) {
        return LH_D3Q_ProcessWeaponFire(LH_D3Q_WEAP_PLASMAGUN, is_left_handed, is_stabilised, 1.0f);
    }
    if (lh_strcasecmp(effect_name, "rocket") == 0) {
        return LH_D3Q_ProcessWeaponFire(LH_D3Q_WEAP_ROCKETLAUNCHER, is_left_handed, is_stabilised, 1.0f);
    }
    if (lh_strcasecmp(effect_name, "bfg") == 0) {
        return LH_D3Q_ProcessWeaponFire(LH_D3Q_WEAP_BFG, is_left_handed, is_stabilised, 1.0f);
    }
    if (lh_strcasecmp(effect_name, "chainsaw") == 0) {
        g_lh.last_chainsaw_fire_ms = 0;
        return LH_D3Q_ProcessWeaponMelee(LH_D3Q_WEAP_CHAINSAW, is_left_handed, true, true);
    }
    if (lh_strcasecmp(effect_name, "soulcube") == 0) {
        return LH_D3Q_ProcessWeaponFire(LH_D3Q_WEAP_SOULCUBE, is_left_handed, false, 1.0f);
    }
    if (lh_strcasecmp(effect_name, "grabber") == 0) {
        return LH_D3Q_ProcessGrabber(LH_D3Q_GRAB_LAUNCH, is_left_handed, is_stabilised, 1.0f);
    }
    if (lh_strcasecmp(effect_name, "artifact") == 0) {
        g_lh.last_artifact_ms = 0;
        return LH_D3Q_ProcessArtifact("helltime");
    }
    if (lh_strcasecmp(effect_name, "flashlight") == 0) {
        g_lh.last_flashlight_ms = 0;
        return LH_D3Q_ProcessWeaponAction(LH_D3Q_WACT_FLASHLIGHT_TOGGLE, is_left_handed, false);
    }
    if (lh_strcasecmp(effect_name, "pda") == 0) {
        return LH_D3Q_ProcessPdaEvent(LH_D3Q_PDA_OPEN, is_left_handed);
    }
    if (lh_strcasecmp(effect_name, "heal") == 0) {
        g_lh.last_heal_ms = 0;
        return LH_D3Q_ProcessHealStation(75, 100);
    }
    if (lh_strcasecmp(effect_name, "oxygen") == 0) {
        LH_EventPacket pkt = lh_make_packet(
            (uint8_t)LH_BUS_PLAYER_VITALS, (uint8_t)LH_ZONE_TORSO,
            (uint16_t)LH_FLAG_SUPPRESS_EMS,
            0.0f, 0.32f, 0.90f, 0.78f,
            0.55f, 0.20f, 38.0f, -10.0f, 240.0f, (uint8_t)LH_WAVE_SINE
        );
        return lh_emit_one("LowOxygen", &pkt);
    }
    if (lh_strcasecmp(effect_name, "heartbeat") == 0) {
        LH_EventPacket lub = lh_make_packet(
            (uint8_t)LH_BUS_PLAYER_VITALS, (uint8_t)LH_ZONE_TORSO,
            (uint16_t)LH_FLAG_SUPPRESS_EMS,
            LH_TCS_HEART_X, LH_TCS_HEART_Y, LH_TCS_HEART_Z, 0.26f,
            0.65f, 0.30f, 54.0f, -10.0f, 130.0f, (uint8_t)LH_WAVE_SINE
        );
        return lh_emit_one("HeartbeatLub", &lub);
    }
    if (lh_strcasecmp(effect_name, "teleport") == 0) {
        g_lh.last_teleport_ms = 0;
        return LH_D3Q_ProcessTeleport();
    }
    if (lh_strcasecmp(effect_name, "death") == 0) {
        return LH_D3Q_ProcessDeath();
    }

    return false;
}

void LH_D3Q_ResetState(void) {
    bool was_init = g_lh.initialized;
    bool was_dbg  = g_lh.debug_logging;
    LH_D3Q_StopAllSustained();
    memset(&g_lh, 0, sizeof(g_lh));
    g_lh.initialized   = was_init;
    g_lh.debug_logging = was_dbg;
    g_lh.last_health   = 100;
    g_lh.last_armor    = 0;
    g_lh.last_air_pct  = 100;
    if (was_init) {
        (void)lh_udp_send_set_active_game("standalone-Doom3Quest");
    }
}

/* ============================================================================
 * idTech 4 / Doom3Quest Engine Integration (excluded when LH_STANDALONE_TEST)
 * ============================================================================ */

#ifndef LH_STANDALONE_TEST

static bool lh_is_local_player(const idPlayer *player) {
    if (!player) return false;
    idPlayer *local = gameLocal.GetLocalPlayer();
    return (local != NULL && player == local);
}

static bool lh_is_left_handed_default(void) {
    return (vr_weaponHand.GetInteger() == HAND_LEFT);
}

static bool lh_is_weapon_left_hand(idWeapon *weapon) {
    if (weapon) {
        int h = weapon->GetHand();
        if (h == HAND_LEFT) return true;
        if (h == HAND_RIGHT) return false;
    }
    return lh_is_left_handed_default();
}

static bool lh_is_stabilised_for_weapon(idWeapon *weapon) {
    if (!commonVr || !commonVr->GetWeaponStabilised()) {
        return false;
    }
    if (weapon) {
        int h = weapon->GetHand();
        if (h >= 0 && h != vr_weaponHand.GetInteger()) {
            /* Dual-wield off-hand weapon is never two-hand stabilised */
            return false;
        }
    }
    return true;
}

static LH_D3Q_WeaponId lh_map_weapon_id(idWeapon *weapon, bool is_flashlight_hint, bool is_double_ellipse) {
    if (is_double_ellipse) {
        return LH_D3Q_WEAP_DOUBLE_BARREL;
    }
    if (!weapon) {
        return LH_D3Q_WEAP_UNKNOWN;
    }

    const idDeclEntityDef *def = weapon->GetDeclEntityDef();
    const char *def_name = def ? def->GetName() : NULL;
    if (is_flashlight_hint || (def_name && lh_str_contains_ci(def_name, "flashlight"))) {
        return LH_D3Q_WEAP_FLASHLIGHT;
    }

    weapon_t w = weapon->IdentifyWeapon();
    switch (w) {
        case WEAPON_FISTS:            return LH_D3Q_WEAP_FISTS;
        case WEAPON_FLASHLIGHT:       return LH_D3Q_WEAP_FLASHLIGHT;
        case WEAPON_CHAINSAW:         return LH_D3Q_WEAP_CHAINSAW;
        case WEAPON_PISTOL:           return LH_D3Q_WEAP_PISTOL;
        case WEAPON_SHOTGUN:          return LH_D3Q_WEAP_SHOTGUN;
        case WEAPON_SHOTGUN_DOUBLE:
        case WEAPON_SHOTGUN_DOUBLE_MP:return LH_D3Q_WEAP_DOUBLE_BARREL;
        case WEAPON_MACHINEGUN:       return LH_D3Q_WEAP_MACHINEGUN;
        case WEAPON_CHAINGUN:         return LH_D3Q_WEAP_CHAINGUN;
        case WEAPON_HANDGRENADE:      return LH_D3Q_WEAP_HANDGRENADE;
        case WEAPON_PLASMAGUN:        return LH_D3Q_WEAP_PLASMAGUN;
        case WEAPON_ROCKETLAUNCHER:   return LH_D3Q_WEAP_ROCKETLAUNCHER;
        case WEAPON_BFG:              return LH_D3Q_WEAP_BFG;
        case WEAPON_SOULCUBE:         return LH_D3Q_WEAP_SOULCUBE;
        case WEAPON_GRABBER:          return LH_D3Q_WEAP_GRABBER;
        case WEAPON_ARTIFACT:         return LH_D3Q_WEAP_ARTIFACT;
        default: break;
    }

    /* Fallback by entityDef name for Classic Doom / Doom 2 / Phobos / custom mods */
    if (def_name) {
        if (lh_str_contains_ci(def_name, "double") || lh_str_contains_ci(def_name, "ssg")) return LH_D3Q_WEAP_DOUBLE_BARREL;
        if (lh_str_contains_ci(def_name, "shotgun"))    return LH_D3Q_WEAP_SHOTGUN;
        if (lh_str_contains_ci(def_name, "chaingun"))   return LH_D3Q_WEAP_CHAINGUN;
        if (lh_str_contains_ci(def_name, "machinegun")) return LH_D3Q_WEAP_MACHINEGUN;
        if (lh_str_contains_ci(def_name, "pistol"))     return LH_D3Q_WEAP_PISTOL;
        if (lh_str_contains_ci(def_name, "plasma"))     return LH_D3Q_WEAP_PLASMAGUN;
        if (lh_str_contains_ci(def_name, "rocket"))     return LH_D3Q_WEAP_ROCKETLAUNCHER;
        if (lh_str_contains_ci(def_name, "bfg"))        return LH_D3Q_WEAP_BFG;
        if (lh_str_contains_ci(def_name, "chainsaw"))   return LH_D3Q_WEAP_CHAINSAW;
        if (lh_str_contains_ci(def_name, "grenade"))    return LH_D3Q_WEAP_HANDGRENADE;
        if (lh_str_contains_ci(def_name, "soulcube"))   return LH_D3Q_WEAP_SOULCUBE;
        if (lh_str_contains_ci(def_name, "grabber"))    return LH_D3Q_WEAP_GRABBER;
        if (lh_str_contains_ci(def_name, "bloodstone") || lh_str_contains_ci(def_name, "artifact")) return LH_D3Q_WEAP_ARTIFACT;
        if (lh_str_contains_ci(def_name, "fist"))       return LH_D3Q_WEAP_FISTS;
    }

    return LH_D3Q_WEAP_UNKNOWN;
}

static void lh_get_player_chest_and_yaw(const idPlayer *player, float out_chest[3], float *out_yaw_deg) {
    idVec3 origin = player->GetPhysics() ? player->GetPhysics()->GetOrigin() : vec3_zero;
    idVec3 eye    = player->GetEyePosition();
    idVec3 viewOrg = eye;
    idMat3 viewAxis = mat3_identity;
    player->GetViewPos(viewOrg, viewAxis);

    /* Chest sits ~18 inches below VR eye height, clamped safely above feet */
    float chest_z = eye.z - 18.0f;
    if (chest_z < origin.z + 20.0f) {
        chest_z = origin.z + 20.0f;
    }
    out_chest[0] = origin.x;
    out_chest[1] = origin.y;
    out_chest[2] = chest_z;

    float yaw = viewAxis.ToAngles().yaw;
    if (game && game->isVR && commonVr && commonVr->hmdPositionTracked) {
        float hmd_yaw = commonVr->lastHMDViewAxis.ToAngles().yaw;
        if (isfinite(hmd_yaw)) {
            yaw = hmd_yaw;
        }
    }
    *out_yaw_deg = isfinite(yaw) ? yaw : 0.0f;
}

static void lh_sync_cvars_if_needed(void) {
    if (!g_lh.initialized) return;

    lh_udp_set_enabled(lh_enable.GetBool());
    lh_udp_set_intensity(lh_intensity.GetFloat());
    g_lh.debug_logging = lh_debug.GetBool();

    const char *want_host = lh_host.GetString();
    if (!want_host || want_host[0] == '\0') {
        want_host = LH_UDP_DEFAULT_HOST;
    }
    int want_port = lh_port.GetInteger();
    if (want_port <= 0 || want_port > 65535) {
        want_port = LH_UDP_DEFAULT_PORT;
    }

    if (want_port != g_lh_synced_port || strcmp(want_host, g_lh_synced_host) != 0) {
        if (lh_udp_configure(want_host, (uint16_t)want_port)) {
            idStr::snPrintf(g_lh_synced_host, sizeof(g_lh_synced_host), "%s", want_host);
            g_lh_synced_port = want_port;
            if (lh_enable.GetBool()) {
                (void)lh_udp_send_set_active_game("standalone-Doom3Quest");
            }
        }
    }
}

void LH_D3Q_Init(void) {
    if (g_lh.initialized) return;

    LH_D3Q_ResetState();
    g_lh_synced_host[0] = '\0';
    g_lh_synced_port    = 0;
    g_lh.initialized    = true;

    lh_sync_cvars_if_needed();
    if (lh_enable.GetBool()) {
        (void)lh_udp_send_set_active_game("standalone-Doom3Quest");
    }

    if (common) {
        common->Printf("[LibreHaptics] Initialized Doom3Quest UDP bridge -> %s:%d\n",
                       g_lh_synced_host, g_lh_synced_port);
    }
}

void LH_D3Q_Shutdown(void) {
    if (!g_lh.initialized) return;
    LH_D3Q_StopAllSustained();
    g_lh.initialized = false;
    lh_udp_shutdown();
}

void LH_D3Q_OnFrame(idPlayer *player, bool airless, int airPct) {
    if (!g_lh.initialized || !lh_is_local_player(player)) return;

    lh_sync_cvars_if_needed();

    bool in_game = (gameLocal.GameState() == GAMESTATE_ACTIVE) &&
                   !(commonVr && commonVr->VR_GAME_PAUSED) &&
                   !g_stopTime.GetBool() &&
                   !player->spectating;
    bool is_dead = (player->health <= 0);
    bool in_cine = gameLocal.inCinematic;
    bool left_hand = lh_is_left_handed_default();
    bool stabilised = (commonVr != NULL && commonVr->GetWeaponStabilised());

    LH_D3Q_ProcessFrameState(
        lh_now_ms(),
        in_game,
        is_dead,
        in_cine,
        player->health,
        player->inventory.armor,
        airless,
        airPct,
        left_hand,
        stabilised,
        lh_heartbeat.GetBool(),
        lh_oxygen.GetBool()
    );
}

void LH_D3Q_OnPlayerDamage(
    idPlayer *player,
    idEntity *inflictor,
    idEntity *attacker,
    const idVec3 &dir,
    const char *damageDefName,
    const idDict *damageDict,
    int healthDmg,
    int armorSave,
    int armorRemaining,
    bool isHeadshotLocation
) {
    if (!g_lh.initialized || !lh_is_local_player(player)) return;
    if (gameLocal.inCinematic) return;

    lh_sync_cvars_if_needed();

    bool dict_burn       = damageDict ? damageDict->GetBool("burn") : false;
    bool dict_no_air     = damageDict ? damageDict->GetBool("no_air") : false;
    bool dict_has_radius = damageDict ? (damageDict->GetFloat("radius", "0") > 0.0f) : false;
    bool attacker_world  = (!attacker || attacker == gameLocal.world);

    LH_D3Q_DamageKind kind = LH_D3Q_ClassifyDamageDef(
        damageDefName, dict_burn, dict_no_air, dict_has_radius, attacker_world
    );

    float chest[3];
    float yaw_deg = 0.0f;
    lh_get_player_chest_and_yaw(player, chest, &yaw_deg);

    float src_buf[3];
    const float *src_ptr = NULL;
    bool exact_height = false;

    idEntity *src_ent = NULL;
    if (inflictor && inflictor != player && inflictor != gameLocal.world && inflictor->GetPhysics()) {
        src_ent = inflictor;
    } else if (attacker && attacker != player && attacker != gameLocal.world && attacker->GetPhysics()) {
        src_ent = attacker;
    }

    if (src_ent) {
        idVec3 c = src_ent->GetPhysics()->GetAbsBounds().GetCenter();
        src_buf[0] = c.x;
        src_buf[1] = c.y;
        src_buf[2] = c.z;
        if (lh_vec3_finite(src_buf)) {
            src_ptr = src_buf;
            exact_height = true;
        }
    }

    float dir_buf[3] = { dir.x, dir.y, dir.z };
    const float *dir_ptr = (dir.LengthSqr() > 0.0001f && lh_vec3_finite(dir_buf)) ? dir_buf : NULL;

    (void)LH_D3Q_ProcessDamage(
        healthDmg,
        armorSave,
        armorRemaining,
        kind,
        isHeadshotLocation,
        src_ptr,
        dir_ptr,
        chest,
        yaw_deg,
        exact_height
    );
}

void LH_D3Q_OnPlayerDeath(idPlayer *player) {
    if (!g_lh.initialized || !lh_is_local_player(player)) return;
    if (g_lh.was_dead) return;
    lh_sync_cvars_if_needed();
    (void)LH_D3Q_ProcessDeath();
}

void LH_D3Q_OnPlayerTeleport(idPlayer *player) {
    if (!g_lh.initialized || !lh_is_local_player(player)) return;
    if (gameLocal.GameState() != GAMESTATE_ACTIVE) return;
    lh_sync_cvars_if_needed();
    (void)LH_D3Q_ProcessTeleport();
}

void LH_D3Q_OnPlayerCrashLand(idPlayer *player, float delta, bool dealtDamage) {
    if (!g_lh.initialized || !lh_is_local_player(player)) return;
    if (dealtDamage || gameLocal.inCinematic) return;
    lh_sync_cvars_if_needed();
    (void)LH_D3Q_ProcessLanding(delta);
}

void LH_D3Q_OnPlayerFootstep(idPlayer *player, float horizSpeed) {
    if (!g_lh.initialized || !lh_is_local_player(player)) return;
    if (gameLocal.inCinematic) return;
    if (!lh_footsteps.GetBool()) return;
    lh_sync_cvars_if_needed();
    (void)LH_D3Q_ProcessFootstep(true, horizSpeed / 180.0f);
}

void LH_D3Q_OnPlayerFlashlightToggle(idPlayer *player) {
    if (!g_lh.initialized || !lh_is_local_player(player)) return;
    if (gameLocal.inCinematic) return;
    lh_sync_cvars_if_needed();
    (void)LH_D3Q_ProcessWeaponAction(LH_D3Q_WACT_FLASHLIGHT_TOGGLE, lh_is_left_handed_default(), false);
}

void LH_D3Q_OnPlayerHealStation(idPlayer *player, int newHealth, int maxHealth) {
    if (!g_lh.initialized || !lh_is_local_player(player)) return;
    lh_sync_cvars_if_needed();
    (void)LH_D3Q_ProcessHealStation(newHealth, maxHealth);
}

void LH_D3Q_OnPlayerPickup(idPlayer *player, LH_D3Q_PickupKind kind, int amount) {
    if (!g_lh.initialized || !lh_is_local_player(player)) return;
    if (gameLocal.GameState() != GAMESTATE_ACTIVE) return;
    lh_sync_cvars_if_needed();
    (void)LH_D3Q_ProcessPickup(kind, amount, lh_is_left_handed_default());
}

void LH_D3Q_OnPlayerPdaEvent(idPlayer *player, LH_D3Q_PdaEvent eventType) {
    if (!g_lh.initialized || !lh_is_local_player(player)) return;
    lh_sync_cvars_if_needed();
    (void)LH_D3Q_ProcessPdaEvent(eventType, lh_is_left_handed_default());
}

void LH_D3Q_OnPlayerSoulCubeReady(idPlayer *player) {
    if (!g_lh.initialized || !lh_is_local_player(player)) return;
    lh_sync_cvars_if_needed();
    (void)LH_D3Q_ProcessWeaponAction(LH_D3Q_WACT_SOULCUBE_READY, lh_is_left_handed_default(), false);
}

void LH_D3Q_OnPlayerSoulCubeReturn(idPlayer *player) {
    if (!g_lh.initialized || !lh_is_local_player(player)) return;
    lh_sync_cvars_if_needed();
    (void)LH_D3Q_ProcessWeaponAction(LH_D3Q_WACT_SOULCUBE_RETURN, lh_is_left_handed_default(), false);
}

void LH_D3Q_OnPlayerArtifact(idPlayer *player, const char *powerupName) {
    if (!g_lh.initialized || !lh_is_local_player(player)) return;
    lh_sync_cvars_if_needed();
    (void)LH_D3Q_ProcessArtifact(powerupName);
}

void LH_D3Q_OnWeaponBeginAttack(idWeapon *weapon) {
    if (!g_lh.initialized || !weapon || !lh_is_local_player(weapon->GetOwner())) return;
    if (gameLocal.inCinematic) return;
    lh_sync_cvars_if_needed();

    LH_D3Q_WeaponId wid = lh_map_weapon_id(weapon, false, false);
    bool left = lh_is_weapon_left_hand(weapon);
    bool stab = lh_is_stabilised_for_weapon(weapon);

    if (wid == LH_D3Q_WEAP_HANDGRENADE) {
        (void)LH_D3Q_ProcessWeaponAction(LH_D3Q_WACT_GRENADE_PIN, left, false);
    } else if (wid == LH_D3Q_WEAP_CHAINGUN && weapon->AmmoInClip() > 0) {
        (void)LH_D3Q_ProcessWeaponCharge(LH_D3Q_WEAP_CHAINGUN, left, stab, 0.20f);
    } else if (wid == LH_D3Q_WEAP_BFG && weapon->AmmoInClip() > 0) {
        (void)LH_D3Q_ProcessWeaponCharge(LH_D3Q_WEAP_BFG, left, stab, 0.15f);
    }
}

void LH_D3Q_OnWeaponTick(idWeapon *weapon, bool isAttacking, int lastAttackTime) {
    if (!g_lh.initialized || !weapon || !lh_is_local_player(weapon->GetOwner())) return;
    if (gameLocal.inCinematic || gameLocal.GameState() != GAMESTATE_ACTIVE) {
        LH_D3Q_StopAllSustained();
        return;
    }
    if (weapon->IsHidden() || weapon->GetStatus() == WP_HOLSTERED) {
        LH_D3Q_StopAllSustained();
        return;
    }

    LH_D3Q_WeaponId wid = lh_map_weapon_id(weapon, false, false);
    bool left = lh_is_weapon_left_hand(weapon);
    bool stab = lh_is_stabilised_for_weapon(weapon);

    if (wid != LH_D3Q_WEAP_GRABBER) {
        LH_D3Q_StopSustained((uint32_t)LH_D3Q_SUST_GRABBER_HOLD);
    }
    if (wid != LH_D3Q_WEAP_BFG) {
        LH_D3Q_StopSustained((uint32_t)LH_D3Q_SUST_BFG_CHARGE);
    }
    if (wid != LH_D3Q_WEAP_CHAINGUN) {
        LH_D3Q_StopSustained((uint32_t)LH_D3Q_SUST_CHAINGUN_SPIN);
    }
    if (wid != LH_D3Q_WEAP_CHAINSAW) {
        LH_D3Q_StopSustained((uint32_t)(LH_D3Q_SUST_CHAINSAW_IDLE | LH_D3Q_SUST_CHAINSAW_HIT | LH_D3Q_SUST_CHAINSAW_FIRE));
    }

    if (wid == LH_D3Q_WEAP_BFG) {
        /* weapon_bfg.script sets renderEntity.shaderParms[SHADERPARM_RED] = powerLevel (0..1) */
        const renderEntity_t *re = weapon->GetRenderEntity();
        float power_level = re ? re->shaderParms[SHADERPARM_RED] : 0.0f;
        if (isAttacking && weapon->AmmoInClip() > 0 && power_level > 0.02f) {
            lh_sync_cvars_if_needed();
            (void)LH_D3Q_ProcessWeaponCharge(LH_D3Q_WEAP_BFG, left, stab, power_level);
        } else {
            LH_D3Q_StopSustained((uint32_t)LH_D3Q_SUST_BFG_CHARGE);
        }
    } else if (wid == LH_D3Q_WEAP_CHAINGUN) {
        /* weapon_chaingun.script spins up over 400 ms before first round fires */
        int elapsed_ms = gameLocal.time - lastAttackTime;
        if (isAttacking && weapon->AmmoInClip() > 0 && elapsed_ms >= 0 && elapsed_ms <= 420) {
            lh_sync_cvars_if_needed();
            float spin_norm = lh_clampf((float)elapsed_ms / 400.0f, 0.10f, 1.0f);
            (void)LH_D3Q_ProcessWeaponCharge(LH_D3Q_WEAP_CHAINGUN, left, stab, spin_norm);
        } else {
            LH_D3Q_StopSustained((uint32_t)LH_D3Q_SUST_CHAINGUN_SPIN);
        }
    } else if (wid == LH_D3Q_WEAP_CHAINSAW) {
        if (!isAttacking) {
            LH_D3Q_StopSustained((uint32_t)(LH_D3Q_SUST_CHAINSAW_HIT | LH_D3Q_SUST_CHAINSAW_FIRE));
            if (weapon->GetStatus() == WP_READY && lh_chainsaw_idle.GetBool()) {
                lh_sync_cvars_if_needed();
                (void)LH_D3Q_ProcessWeaponAction(LH_D3Q_WACT_CHAINSAW_IDLE, left, false);
            } else {
                LH_D3Q_StopSustained((uint32_t)LH_D3Q_SUST_CHAINSAW_IDLE);
            }
        } else {
            LH_D3Q_StopSustained((uint32_t)LH_D3Q_SUST_CHAINSAW_IDLE);
        }
    }
}

void LH_D3Q_OnWeaponFire(idWeapon *weapon, float powerScale, bool isDoubleBarrelEllipse) {
    if (!g_lh.initialized || !weapon || !lh_is_local_player(weapon->GetOwner())) return;
    if (gameLocal.inCinematic) return;
    lh_sync_cvars_if_needed();

    LH_D3Q_WeaponId wid = lh_map_weapon_id(weapon, false, isDoubleBarrelEllipse);
    bool left = lh_is_weapon_left_hand(weapon);
    bool stab = lh_is_stabilised_for_weapon(weapon);

    float norm_power = powerScale;
    if (wid == LH_D3Q_WEAP_BFG) {
        /* BFG dmgPower is 1..4 -> normalize to 0.25..1.0 */
        norm_power = lh_clampf(powerScale / 4.0f, 0.25f, 1.0f);
    }
    (void)LH_D3Q_ProcessWeaponFire(wid, left, stab, norm_power);
}

void LH_D3Q_OnWeaponMelee(idWeapon *weapon, bool isFlashlight, bool didHit, bool hitFlesh) {
    if (!g_lh.initialized || !weapon || !lh_is_local_player(weapon->GetOwner())) return;
    if (gameLocal.inCinematic) return;
    lh_sync_cvars_if_needed();

    LH_D3Q_WeaponId wid = lh_map_weapon_id(weapon, isFlashlight, false);
    bool left = lh_is_weapon_left_hand(weapon);
    (void)LH_D3Q_ProcessWeaponMelee(wid, left, didHit, hitFlesh);
}

void LH_D3Q_OnWeaponReload(idWeapon *weapon, bool finished) {
    if (!g_lh.initialized || !weapon || !lh_is_local_player(weapon->GetOwner())) return;
    if (gameLocal.inCinematic) return;
    lh_sync_cvars_if_needed();

    bool left = lh_is_weapon_left_hand(weapon);
    bool stab = lh_is_stabilised_for_weapon(weapon);
    (void)LH_D3Q_ProcessWeaponAction(
        finished ? LH_D3Q_WACT_RELOAD_FINISH : LH_D3Q_WACT_RELOAD,
        left,
        stab
    );
}

void LH_D3Q_OnWeaponSwitch(idPlayer *player, int hand) {
    if (!g_lh.initialized || !lh_is_local_player(player)) return;
    if (gameLocal.inCinematic || gameLocal.GameState() != GAMESTATE_ACTIVE) return;
    lh_sync_cvars_if_needed();
    LH_D3Q_StopAllSustained();

    bool left = (hand == HAND_LEFT) || (hand < 0 && lh_is_left_handed_default());
    (void)LH_D3Q_ProcessWeaponAction(LH_D3Q_WACT_SWITCH, left, false);
}

void LH_D3Q_OnGrabberHold(idPlayer *player, idWeapon *weapon, float progressNorm) {
    if (!g_lh.initialized || !lh_is_local_player(player)) return;
    if (gameLocal.inCinematic) return;
    lh_sync_cvars_if_needed();

    bool left = lh_is_weapon_left_hand(weapon);
    bool stab = lh_is_stabilised_for_weapon(weapon);
    (void)LH_D3Q_ProcessGrabber(LH_D3Q_GRAB_HOLD, left, stab, progressNorm);
}

void LH_D3Q_OnGrabberLaunch(idPlayer *player, idWeapon *weapon) {
    if (!g_lh.initialized || !lh_is_local_player(player)) return;
    if (gameLocal.inCinematic) return;
    lh_sync_cvars_if_needed();
    LH_D3Q_StopSustained((uint32_t)LH_D3Q_SUST_GRABBER_HOLD);

    bool left = lh_is_weapon_left_hand(weapon);
    bool stab = lh_is_stabilised_for_weapon(weapon);
    (void)LH_D3Q_ProcessGrabber(LH_D3Q_GRAB_LAUNCH, left, stab, 1.0f);
}

void LH_D3Q_OnGrabberCatchProjectile(idPlayer *player, idWeapon *weapon) {
    if (!g_lh.initialized || !lh_is_local_player(player)) return;
    if (gameLocal.inCinematic) return;
    lh_sync_cvars_if_needed();

    bool left = lh_is_weapon_left_hand(weapon);
    bool stab = lh_is_stabilised_for_weapon(weapon);
    (void)LH_D3Q_ProcessGrabber(LH_D3Q_GRAB_CATCH_PROJECTILE, left, stab, 1.0f);
}

void LH_D3Q_OnRadiusExplosion(
    const idVec3 &origin,
    float radius,
    float dmgPower,
    bool localPlayerWasDamaged
) {
    if (!g_lh.initialized || localPlayerWasDamaged) return;
    if (gameLocal.GameState() != GAMESTATE_ACTIVE || gameLocal.inCinematic) return;

    idPlayer *player = gameLocal.GetLocalPlayer();
    if (!player || player->health <= 0 || player->spectating) return;

    lh_sync_cvars_if_needed();

    float chest[3];
    float yaw_deg = 0.0f;
    lh_get_player_chest_and_yaw(player, chest, &yaw_deg);

    float exp_pos[3] = { origin.x, origin.y, origin.z };
    (void)LH_D3Q_ProcessExplosion(exp_pos, radius, dmgPower, chest, yaw_deg);
}

void LH_D3Q_OnScreenShake(idPlayer *player, float shakeVolume, float durationMs) {
    if (!g_lh.initialized || !lh_is_local_player(player)) return;
    if (gameLocal.GameState() != GAMESTATE_ACTIVE) return;
    lh_sync_cvars_if_needed();
    (void)LH_D3Q_ProcessScreenShake(shakeVolume, durationMs);
}

void Cmd_LH_Status_f(const idCmdArgs &args) {
    (void)args;
    lh_sync_cvars_if_needed();
    LH_UdpStats st;
    lh_udp_get_stats(&st);

    bool left = lh_is_left_handed_default();
    bool stab = (commonVr != NULL && commonVr->GetWeaponStabilised());

    gameLocal.Printf("LibreHaptics (Doom3Quest) Status:\n");
    gameLocal.Printf("  Enabled:   %s | Socket: %s\n", st.enabled ? "YES" : "NO", st.socket_ready ? "READY" : "CLOSED");
    gameLocal.Printf("  Endpoint:  %s:%u (UDP 64B LH_EventPacket ABI v1.1)\n", st.host, (unsigned)st.port);
    gameLocal.Printf("  Intensity: %.2f | Hand: %s | 2H Stabilised: %s\n",
                     st.intensity_scale, left ? "LEFT" : "RIGHT", stab ? "YES" : "NO");
    gameLocal.Printf("  Packets:   TX=%llu | Errors=%llu\n",
                     (unsigned long long)st.packets_sent, (unsigned long long)st.send_errors);
    gameLocal.Printf("  Vitals:    HP=%d | Armor=%d | Air=%d%%%s\n",
                     g_lh.last_health, g_lh.last_armor, g_lh.last_air_pct,
                     g_lh.last_airless ? " (VACUUM)" : "");
}

void Cmd_LH_Test_f(const idCmdArgs &args) {
    lh_sync_cvars_if_needed();
    if (args.Argc() < 2) {
        gameLocal.Printf(
            "Usage: lh_test <front|back|left|right|headshot|melee|plasma|fire|shock|armor|fall|"
            "explosion|shake|landing|footstep|fists|pistol|shotgun|doublebarrel|machinegun|"
            "chaingun|grenade|plasmagun|rocket|bfg|chainsaw|soulcube|grabber|artifact|"
            "flashlight|pda|heal|oxygen|heartbeat|teleport|death>\n"
        );
        return;
    }

    const char *eff = args.Argv(1);
    bool left = lh_is_left_handed_default();
    bool stab = (commonVr != NULL && commonVr->GetWeaponStabilised());
    if (LH_D3Q_TriggerTestEffect(eff, left, stab)) {
        gameLocal.Printf("[LibreHaptics] Triggered test effect: %s\n", eff);
    } else {
        gameLocal.Printf("[LibreHaptics] Unknown test effect: %s\n", eff);
    }
}

#else /* LH_STANDALONE_TEST */

void LH_D3Q_Init(void) {
    LH_D3Q_ResetState();
    g_lh.initialized = true;
    (void)lh_udp_send_set_active_game("standalone-Doom3Quest");
}

void LH_D3Q_Shutdown(void) {
    LH_D3Q_StopAllSustained();
    g_lh.initialized = false;
    lh_udp_shutdown();
}

#endif /* LH_STANDALONE_TEST */
