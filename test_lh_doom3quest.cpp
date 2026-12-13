/**
 * Native C++17 Unit & UDP Loopback Integration Test Suite for Doom3Quest LibreHaptics
 *
 * Verifies:
 *  1. Strict 64-byte LH_EventPacket ABI v1.1 layout, byte offsets (0x00..0x3C), and EMS flags
 *  2. FNV-1a (32-bit, lowercase ASCII) parity vectors ("Flashlight" == 0xE7060113, "Shotgun2x" == 0x850757E7)
 *  3. idTech 4 3D (+X front, +Y left, +Z up) -> pure TCS unit cylinder (ux, y, uz) projection & NaN guards
 *  4. Damage def classification & directional synthesis (1 packet on lateral flank, armor, fall, suffocate, shock, headshot)
 *  5. Full Doom 3 + RoE arsenal (L/R handedness, 2H stabilisation, shared batch effect_hash, EMS flags)
 *  6. Environment, vitals & UAC UI (Explosion3D 600u cull, ScreenShake, Landing, Teleport, Footstep, Heartbeat 72-126 BPM, Mars LowOxygen, HealStation, Pickups, PDA)
 *  7. All lh_test <effect> triggers over real non-blocking UDP loopback (127.0.0.1 ephemeral port)
 */

#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#include <cstdio>
#include <cstdlib>
#include <cstdint>
#include <cstddef>
#include <cstring>
#include <cmath>
#include <limits>
#include <unistd.h>
#include <errno.h>
#include <sys/types.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <netinet/in.h>
#include <arpa/inet.h>

#include "VrLibreHaptics.h"

static int g_tests_passed = 0;
static int g_tests_failed = 0;

#define EXPECT_TRUE(cond, msg) do { \
    if (!(cond)) { \
        fprintf(stderr, "  [FAIL] %s (line %d): %s\n", __func__, __LINE__, (msg)); \
        g_tests_failed++; \
        return; \
    } \
} while (0)

#define EXPECT_NEAR(val, exp, tol, msg) do { \
    float _v = static_cast<float>(val), _e = static_cast<float>(exp), _t = static_cast<float>(tol); \
    if (fabsf(_v - _e) > _t) { \
        fprintf(stderr, "  [FAIL] %s (line %d): %s (got %.3f, expected %.3f +/- %.3f)\n", \
                __func__, __LINE__, (msg), _v, _e, _t); \
        g_tests_failed++; \
        return; \
    } \
} while (0)

static int g_rx_fd = -1;
static uint16_t g_rx_port = 0;

static void drain_rx() {
    uint8_t tmp[1024];
    while (recv(g_rx_fd, tmp, sizeof(tmp), MSG_DONTWAIT) > 0) {}
}

static size_t recv_packets(LH_EventPacket *out, size_t max_pkts) {
    uint8_t buf[LH_PACKET_SIZE_BYTES * 16];
    ssize_t n = recv(g_rx_fd, buf, sizeof(buf), 0);
    if (n <= 0 || (n % LH_PACKET_SIZE_BYTES) != 0) {
        return 0;
    }
    size_t count = static_cast<size_t>(n) / LH_PACKET_SIZE_BYTES;
    if (count > max_pkts) count = max_pkts;
    memcpy(out, buf, count * LH_PACKET_SIZE_BYTES);
    return count;
}

static bool has_exclusive_ems_flag(uint16_t flags) {
    bool pref = (flags & LH_FLAG_PREFER_EMS) != 0;
    bool supp = (flags & LH_FLAG_SUPPRESS_EMS) != 0;
    return pref != supp; /* Exactly one explicit EMS bit set */
}

static void setup_loopback_rx() {
    g_rx_fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (g_rx_fd < 0) {
        perror("socket");
        exit(1);
    }
    struct timeval tv = { 0, 250000 }; /* 250ms timeout */
    setsockopt(g_rx_fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0; /* ephemeral port */

    if (bind(g_rx_fd, reinterpret_cast<struct sockaddr *>(&addr), sizeof(addr)) != 0) {
        perror("bind");
        exit(1);
    }

    socklen_t alen = sizeof(addr);
    if (getsockname(g_rx_fd, reinterpret_cast<struct sockaddr *>(&addr), &alen) != 0) {
        perror("getsockname");
        exit(1);
    }
    g_rx_port = ntohs(addr.sin_port);

    if (!lh_udp_init("127.0.0.1", g_rx_port)) {
        fprintf(stderr, "Failed to initialize lh_udp_init\n");
        exit(1);
    }
    lh_udp_set_enabled(true);
    lh_udp_set_intensity(1.0f);
    LH_D3Q_Init();
}

static void test_abi_layout_and_hashes() {
    EXPECT_TRUE(sizeof(LH_EventPacket) == 64, "LH_EventPacket must be exactly 64 bytes");
    EXPECT_TRUE(offsetof(LH_EventPacket, target_display_time_ns) == 0x00, "offset 0x00");
    EXPECT_TRUE(offsetof(LH_EventPacket, sequence_id) == 0x08, "offset 0x08");
    EXPECT_TRUE(offsetof(LH_EventPacket, bus_id) == 0x0C, "offset 0x0C");
    EXPECT_TRUE(offsetof(LH_EventPacket, payload_type) == 0x0D, "offset 0x0D");
    EXPECT_TRUE(offsetof(LH_EventPacket, zone_hint) == 0x0E, "offset 0x0E");
    EXPECT_TRUE(offsetof(LH_EventPacket, reserved_byte) == 0x0F, "offset 0x0F");
    EXPECT_TRUE(offsetof(LH_EventPacket, flags) == 0x10, "offset 0x10");
    EXPECT_TRUE(offsetof(LH_EventPacket, reserved_flags) == 0x12, "offset 0x12");
    EXPECT_TRUE(offsetof(LH_EventPacket, entry_pos) == 0x14, "offset 0x14");
    EXPECT_TRUE(offsetof(LH_EventPacket, spread_radius) == 0x20, "offset 0x20");
    EXPECT_TRUE(offsetof(LH_EventPacket, payload.synth.energy) == 0x24, "offset 0x24");
    EXPECT_TRUE(offsetof(LH_EventPacket, payload.synth.attack_sharpness) == 0x28, "offset 0x28");
    EXPECT_TRUE(offsetof(LH_EventPacket, payload.synth.base_freq_hz) == 0x2C, "offset 0x2C");
    EXPECT_TRUE(offsetof(LH_EventPacket, payload.synth.freq_glide_hz) == 0x30, "offset 0x30");
    EXPECT_TRUE(offsetof(LH_EventPacket, payload.synth.decay_ms) == 0x34, "offset 0x34");
    EXPECT_TRUE(offsetof(LH_EventPacket, payload.synth.wave_shape) == 0x38, "offset 0x38");
    EXPECT_TRUE(offsetof(LH_EventPacket, payload.synth.effect_hash) == 0x3C, "offset 0x3C (60)");

    EXPECT_TRUE(LH_FLAG_ACTIVE_BRAKING == 0x0001, "ACTIVE_BRAKING == 0x0001");
    EXPECT_TRUE(LH_FLAG_BYPASS_LIMITER == 0x0002, "BYPASS_LIMITER == 0x0002");
    EXPECT_TRUE(LH_FLAG_PENETRATION    == 0x0004, "PENETRATION == 0x0004");
    EXPECT_TRUE(LH_FLAG_HEADSHOT       == 0x0008, "HEADSHOT == 0x0008");
    EXPECT_TRUE(LH_FLAG_PREFER_EMS     == 0x0010, "PREFER_EMS == 0x0010");
    EXPECT_TRUE(LH_FLAG_SUPPRESS_EMS   == 0x0020, "SUPPRESS_EMS == 0x0020");

    /* Mandatory FNV-1a parity vectors from ABI v1.1 contract */
    EXPECT_TRUE(lh_fnv1a_hash(nullptr) == 0u, "NULL hashes to 0");
    EXPECT_TRUE(lh_fnv1a_hash("") == 0u, "Empty string hashes to 0");
    EXPECT_TRUE(lh_fnv1a_hash("Flashlight") == 0xE7060113u, "Flashlight parity vector 0xE7060113");
    EXPECT_TRUE(lh_fnv1a_hash("flashlight") == 0xE7060113u, "Flashlight lowercase parity");
    EXPECT_TRUE(lh_fnv1a_hash("Shotgun2x")  == 0x850757E7u, "Shotgun2x parity vector 0x850757E7");
    EXPECT_TRUE(lh_fnv1a_hash("SHOTGUN2X")  == 0x850757E7u, "Shotgun2x uppercase parity");

    g_tests_passed++;
}

static void test_tcs_projection() {
    /* idTech 4 facing +X (yaw = 0 deg): front = +X, left = +Y, right = -Y, back = -X */
    LH_D3Q_TcsHitPoint front = LH_D3Q_ProjectWorldDelta(100.0f, 0.0f, 0.0f, 0.0f, true);
    EXPECT_NEAR(front.x, 0.0f, 0.01f, "front X");
    EXPECT_NEAR(front.z, 1.0f, 0.01f, "front Z");
    EXPECT_TRUE(front.zone_hint == LH_ZONE_TORSO && !front.is_headshot, "front torso");

    LH_D3Q_TcsHitPoint back = LH_D3Q_ProjectWorldDelta(-100.0f, 0.0f, 0.0f, 0.0f, true);
    EXPECT_NEAR(back.x, 0.0f, 0.01f, "back X");
    EXPECT_NEAR(back.z, -1.0f, 0.01f, "back Z");

    /* Pure unit torso cylinder on flanks: NO Z flattening */
    LH_D3Q_TcsHitPoint right_side = LH_D3Q_ProjectWorldDelta(0.0f, -100.0f, 0.0f, 0.0f, true);
    EXPECT_NEAR(right_side.x, 1.0f, 0.01f, "right flank pure cylinder X=+1.0");
    EXPECT_NEAR(right_side.z, 0.0f, 0.01f, "right flank pure cylinder Z=0.0");

    LH_D3Q_TcsHitPoint left_side = LH_D3Q_ProjectWorldDelta(0.0f, 100.0f, 0.0f, 0.0f, true);
    EXPECT_NEAR(left_side.x, -1.0f, 0.01f, "left flank pure cylinder X=-1.0");
    EXPECT_NEAR(left_side.z, 0.0f, 0.01f, "left flank pure cylinder Z=0.0");

    /* 45-deg front-right diagonal on pure cylinder */
    LH_D3Q_TcsHitPoint diag = LH_D3Q_ProjectWorldDelta(100.0f, -100.0f, 0.0f, 0.0f, true);
    EXPECT_NEAR(diag.x, 0.7071f, 0.01f, "45-deg front-right X");
    EXPECT_NEAR(diag.z, 0.7071f, 0.01f, "45-deg front-right Z");

    /* Facing +Y (yaw = 90 deg): front = +Y, right = +X, left = -X */
    LH_D3Q_TcsHitPoint yaw90_front = LH_D3Q_ProjectWorldDelta(0.0f, 100.0f, 0.0f, 90.0f, true);
    EXPECT_NEAR(yaw90_front.x, 0.0f, 0.01f, "yaw90 front X");
    EXPECT_NEAR(yaw90_front.z, 1.0f, 0.01f, "yaw90 front Z");

    LH_D3Q_TcsHitPoint yaw90_right = LH_D3Q_ProjectWorldDelta(100.0f, 0.0f, 0.0f, 90.0f, true);
    EXPECT_NEAR(yaw90_right.x, 1.0f, 0.01f, "yaw90 right X=+1.0");
    EXPECT_NEAR(yaw90_right.z, 0.0f, 0.01f, "yaw90 right Z=0.0");

    /* Facing -X (yaw = 180 deg): front = -X, right = +Y */
    LH_D3Q_TcsHitPoint yaw180_right = LH_D3Q_ProjectWorldDelta(0.0f, 100.0f, 0.0f, 180.0f, true);
    EXPECT_NEAR(yaw180_right.x, 1.0f, 0.01f, "yaw180 right X=+1.0");
    EXPECT_NEAR(yaw180_right.z, 0.0f, 0.01f, "yaw180 right Z=0.0");

    /* Headshot & feet elevation */
    LH_D3Q_TcsHitPoint head = LH_D3Q_ProjectWorldDelta(60.0f, 0.0f, 22.0f, 0.0f, true);
    EXPECT_TRUE(head.zone_hint == LH_ZONE_HEAD && head.is_headshot, "head zone");
    EXPECT_NEAR(head.y, 1.35f, 0.01f, "head Y=+1.35");

    LH_D3Q_TcsHitPoint feet = LH_D3Q_ProjectWorldDelta(40.0f, 0.0f, -32.0f, 0.0f, true);
    EXPECT_TRUE(feet.zone_hint == LH_ZONE_FEET, "feet zone");
    EXPECT_NEAR(feet.y, -1.25f, 0.01f, "feet Y=-1.25");

    /* Defensive NaN/Inf guard */
    float qnan = std::numeric_limits<float>::quiet_NaN();
    LH_D3Q_TcsHitPoint safe = LH_D3Q_ProjectWorldDelta(qnan, 0.0f, 0.0f, 0.0f, true);
    EXPECT_TRUE(std::isfinite(safe.x) && std::isfinite(safe.y) && std::isfinite(safe.z), "NaN guarded");
    EXPECT_TRUE(safe.zone_hint == LH_ZONE_TORSO, "NaN fallback torso");

    g_tests_passed++;
}

static void test_damage_classification_and_synthesis() {
    LH_D3Q_ResetState();
    drain_rx();

    /* 1. Verify damageDef classification across Doom 3 + RoE entities */
    EXPECT_TRUE(LH_D3Q_ClassifyDamageDef("damage_bullet_zsec", false, false, false, false) == LH_D3Q_DMG_BULLET, "bullet");
    EXPECT_TRUE(LH_D3Q_ClassifyDamageDef("melee_imp_claw", false, false, false, false) == LH_D3Q_DMG_MELEE, "imp melee");
    EXPECT_TRUE(LH_D3Q_ClassifyDamageDef("damage_pinky_bite", false, false, false, false) == LH_D3Q_DMG_MELEE, "pinky melee");
    EXPECT_TRUE(LH_D3Q_ClassifyDamageDef("damage_plasma_cacodemon", false, false, false, false) == LH_D3Q_DMG_PLASMA, "plasma");
    EXPECT_TRUE(LH_D3Q_ClassifyDamageDef("damage_imp_fireball", true, false, false, false) == LH_D3Q_DMG_FIRE, "imp fireball");
    EXPECT_TRUE(LH_D3Q_ClassifyDamageDef("damage_archvile_fire", true, false, false, false) == LH_D3Q_DMG_FIRE, "archvile fire must not match shock");
    EXPECT_TRUE(LH_D3Q_ClassifyDamageDef("damage_archvile", false, false, false, false) == LH_D3Q_DMG_FIRE, "archvile must classify as fire");
    EXPECT_TRUE(LH_D3Q_ClassifyDamageDef("damage_lightning_arc", false, false, false, false) == LH_D3Q_DMG_SHOCK, "lightning arc shock");
    EXPECT_TRUE(LH_D3Q_ClassifyDamageDef("damage_electric_arc", false, false, false, false) == LH_D3Q_DMG_SHOCK, "electric arc shock");
    EXPECT_TRUE(LH_D3Q_ClassifyDamageDef("damage_rocket_splash", false, false, true, false) == LH_D3Q_DMG_EXPLOSION, "explosion splash");
    EXPECT_TRUE(LH_D3Q_ClassifyDamageDef("damage_hardfall", false, false, false, true) == LH_D3Q_DMG_FALL, "fall");
    EXPECT_TRUE(LH_D3Q_ClassifyDamageDef("damage_noair", false, true, false, true) == LH_D3Q_DMG_SUFFOCATE, "mars noair");
    EXPECT_TRUE(LH_D3Q_ClassifyDamageDef("damage_painTrigger", true, false, false, true) == LH_D3Q_DMG_BURN, "env burn");
    EXPECT_TRUE(LH_D3Q_ClassifyDamageDef("damage_moverCrush", false, false, false, true) == LH_D3Q_DMG_CRUSH, "crush");

    const float chest[3] = { 0.0f, 0.0f, 46.0f };
    const float src_right[3] = { 0.0f, -90.0f, 46.0f };
    const float src_front[3] = { 90.0f, 0.0f, 46.0f };
    LH_EventPacket rx[8];

    /* 2. Lateral flank bullet -> single clean 64B packet on unit cylinder, no C.1 PENETRATION, SUPPRESS_EMS on torso */
    EXPECT_TRUE(LH_D3Q_ProcessDamage(20, 4, 20, LH_D3Q_DMG_BULLET, false, src_right, nullptr, chest, 0.0f, true), "flank bullet");
    size_t n = recv_packets(rx, 8);
    EXPECT_TRUE(n == 1, "Lateral flank hit must emit exactly 1 packet (no duplication)");
    EXPECT_TRUE(rx[0].bus_id == LH_BUS_CRITICAL_IMPACT, "CriticalImpact bus");
    EXPECT_NEAR(rx[0].entry_pos[0], 1.0f, 0.02f, "Right flank X=+1.0");
    EXPECT_NEAR(rx[0].entry_pos[2], 0.0f, 0.02f, "Right flank Z=0.0");
    EXPECT_TRUE((rx[0].flags & LH_FLAG_SUPPRESS_EMS) != 0 && has_exclusive_ems_flag(rx[0].flags), "Torso bullet SUPPRESS_EMS");
    EXPECT_TRUE((rx[0].flags & LH_FLAG_PENETRATION) == 0, "C.1 DamageBullet must NOT set PENETRATION");
    EXPECT_TRUE(rx[0].payload.synth.decay_ms >= 95.0f, "DamageBullet decay >= 95 ms");
    EXPECT_TRUE(rx[0].payload.synth.effect_hash == lh_fnv1a_hash("DamageBullet"), "DamageBullet hash");

    /* 3. Majority armor absorption -> DamageArmor with higher frequency */
    float bullet_freq = rx[0].payload.synth.base_freq_hz;
    EXPECT_TRUE(LH_D3Q_ProcessDamage(5, 18, 25, LH_D3Q_DMG_BULLET, false, src_front, nullptr, chest, 0.0f, true), "armor majority");
    n = recv_packets(rx, 8);
    EXPECT_TRUE(n == 1, "Armor majority 1 packet");
    EXPECT_TRUE(rx[0].payload.synth.effect_hash == lh_fnv1a_hash("DamageArmor"), "DamageArmor hash");
    EXPECT_TRUE(rx[0].payload.synth.base_freq_hz > bullet_freq, "DamageArmor harder/higher freq");
    EXPECT_TRUE((rx[0].flags & LH_FLAG_SUPPRESS_EMS) != 0 && (rx[0].flags & LH_FLAG_PENETRATION) == 0, "DamageArmor torso SUPPRESS_EMS & no C.1 PENETRATION");

    /* 4. Fallback dir vector negation (dir = attacker -> player; hit from behind => dir = (+1, 0, 0) => TCS Z = -1) */
    const float dir_from_behind[3] = { 1.0f, 0.0f, 0.0f };
    EXPECT_TRUE(LH_D3Q_ProcessDamage(18, 0, 0, LH_D3Q_DMG_MELEE, false, nullptr, dir_from_behind, chest, 0.0f, false), "dir fallback");
    n = recv_packets(rx, 8);
    EXPECT_TRUE(n == 1 && rx[0].entry_pos[2] < -0.95f, "Negated dir points behind player (Z=-1)");
    EXPECT_TRUE((rx[0].flags & LH_FLAG_SUPPRESS_EMS) != 0, "Melee torso SUPPRESS_EMS");
    EXPECT_TRUE(rx[0].payload.synth.effect_hash == lh_fnv1a_hash("DamageMelee"), "DamageMelee hash");

    /* 5. Headshot skeletal hit-group override -> Head + Collarbone Torso 2-packet batch */
    EXPECT_TRUE(LH_D3Q_ProcessDamage(28, 0, 0, LH_D3Q_DMG_PLASMA, true, src_front, nullptr, chest, 0.0f, true), "headshot plasma");
    n = recv_packets(rx, 8);
    EXPECT_TRUE(n == 2 && rx[0].zone_hint == LH_ZONE_HEAD && (rx[0].flags & LH_FLAG_HEADSHOT) != 0, "Headshot zone + flag");
    EXPECT_TRUE(rx[1].zone_hint == LH_ZONE_TORSO && rx[1].entry_pos[1] >= 0.5f, "Headshot collarbone Torso packet");
    EXPECT_NEAR(rx[0].entry_pos[1], 1.35f, 0.01f, "Headshot Y=+1.35");
    EXPECT_TRUE((rx[0].flags & LH_FLAG_SUPPRESS_EMS) != 0 && (rx[1].flags & LH_FLAG_SUPPRESS_EMS) != 0, "Headshot batch SUPPRESS_EMS");
    EXPECT_TRUE(rx[0].payload.synth.effect_hash == lh_fnv1a_hash("DamagePlasma") &&
                rx[1].payload.synth.effect_hash == lh_fnv1a_hash("DamagePlasma"), "Headshot batch shares DamagePlasma hash");

    /* 6. Explosion, Fall, Suffocate, Burn, Fire, Crush -> all SUPPRESS_EMS on torso */
    EXPECT_TRUE(LH_D3Q_ProcessDamage(42, 0, 0, LH_D3Q_DMG_EXPLOSION, false, src_front, nullptr, chest, 0.0f, true), "explosion dmg");
    n = recv_packets(rx, 8);
    EXPECT_TRUE(n == 1 && (rx[0].flags & LH_FLAG_SUPPRESS_EMS) != 0 && (rx[0].flags & LH_FLAG_BYPASS_LIMITER) != 0, "Explosion SUPPRESS_EMS + BYPASS");
    EXPECT_TRUE(rx[0].spread_radius >= 1.0f && rx[0].payload.synth.base_freq_hz < 35.0f, "Explosion sub-bass + wide spread");

    EXPECT_TRUE(LH_D3Q_ProcessDamage(30, 0, 0, LH_D3Q_DMG_FALL, false, nullptr, nullptr, chest, 0.0f, false), "fall dmg");
    n = recv_packets(rx, 8);
    EXPECT_TRUE(n == 2 && rx[0].zone_hint == LH_ZONE_FEET && rx[1].zone_hint == LH_ZONE_TORSO, "Fall feet + waist");
    EXPECT_NEAR(rx[0].entry_pos[1], -1.25f, 0.01f, "Fall feet Y=-1.25");
    EXPECT_TRUE((rx[0].flags & LH_FLAG_SUPPRESS_EMS) != 0 && (rx[1].flags & LH_FLAG_SUPPRESS_EMS) != 0, "Fall SUPPRESS_EMS");
    EXPECT_TRUE(rx[0].payload.synth.effect_hash == rx[1].payload.synth.effect_hash, "Fall batch shared hash");

    EXPECT_TRUE(LH_D3Q_ProcessDamage(12, 0, 0, LH_D3Q_DMG_SUFFOCATE, false, nullptr, nullptr, chest, 0.0f, false), "suffocate");
    n = recv_packets(rx, 8);
    EXPECT_TRUE(n == 1 && (rx[0].flags & LH_FLAG_SUPPRESS_EMS) != 0 && rx[0].payload.synth.effect_hash == lh_fnv1a_hash("DamageSuffocate"), "Suffocate SUPPRESS_EMS");

    EXPECT_TRUE(LH_D3Q_ProcessDamage(10, 0, 0, LH_D3Q_DMG_BURN, false, src_front, nullptr, chest, 0.0f, true), "env burn");
    n = recv_packets(rx, 8);
    EXPECT_TRUE(n == 1 && (rx[0].flags & LH_FLAG_SUPPRESS_EMS) != 0 && rx[0].payload.synth.effect_hash == lh_fnv1a_hash("DamageBurn"), "Burn SUPPRESS_EMS");

    EXPECT_TRUE(LH_D3Q_ProcessDamage(24, 0, 0, LH_D3Q_DMG_FIRE, false, src_front, nullptr, chest, 0.0f, true), "fire");
    n = recv_packets(rx, 8);
    EXPECT_TRUE(n == 1 && (rx[0].flags & LH_FLAG_SUPPRESS_EMS) != 0 && rx[0].payload.synth.effect_hash == lh_fnv1a_hash("DamageFire"), "DamageFire SUPPRESS_EMS");

    EXPECT_TRUE(LH_D3Q_ProcessDamage(25, 0, 0, LH_D3Q_DMG_CRUSH, false, src_front, nullptr, chest, 0.0f, true), "crush");
    n = recv_packets(rx, 8);
    EXPECT_TRUE(n == 1 && (rx[0].flags & LH_FLAG_SUPPRESS_EMS) != 0 && rx[0].payload.synth.effect_hash == lh_fnv1a_hash("DamageCrush"), "Crush SUPPRESS_EMS");

    /* 7. Shock -> torso SUPPRESS_EMS + dual EMS arms + shared hash */
    EXPECT_TRUE(LH_D3Q_ProcessDamage(22, 0, 0, LH_D3Q_DMG_SHOCK, false, src_front, nullptr, chest, 0.0f, true), "shock");
    n = recv_packets(rx, 8);
    EXPECT_TRUE(n == 3 && rx[1].zone_hint == LH_ZONE_ARM_LEFT && rx[2].zone_hint == LH_ZONE_ARM_RIGHT, "Shock torso + dual arms");
    EXPECT_TRUE((rx[0].flags & LH_FLAG_SUPPRESS_EMS) != 0 && (rx[1].flags & LH_FLAG_PREFER_EMS) != 0 && (rx[2].flags & LH_FLAG_PREFER_EMS) != 0,
                "Shock torso SUPPRESS_EMS + arms PREFER_EMS");
    EXPECT_TRUE(rx[0].payload.synth.effect_hash == rx[1].payload.synth.effect_hash &&
                rx[1].payload.synth.effect_hash == rx[2].payload.synth.effect_hash, "Shock shared hash");

    /* 8. Lethal impact ordering: directional Damage precedes PlayerDeath (mirrors Player.cpp idPlayer::Damage) */
    EXPECT_TRUE(LH_D3Q_ProcessDamage(85, 0, 0, LH_D3Q_DMG_FIRE, false, src_front, nullptr, chest, 0.0f, true), "lethal fire impact");
    n = recv_packets(rx, 8);
    EXPECT_TRUE(n == 1 && rx[0].payload.synth.effect_hash == lh_fnv1a_hash("DamageFire"), "DamageFire emitted before death");
    uint32_t lethal_dmg_seq = rx[0].sequence_id;

    EXPECT_TRUE(LH_D3Q_ProcessDeath(), "death");
    n = recv_packets(rx, 8);
    EXPECT_TRUE(n == 1 && (rx[0].flags & LH_FLAG_BYPASS_LIMITER) != 0 && (rx[0].flags & LH_FLAG_SUPPRESS_EMS) != 0, "Death flags");
    EXPECT_TRUE(rx[0].payload.synth.effect_hash == lh_fnv1a_hash("PlayerDeath"), "PlayerDeath hash");
    EXPECT_TRUE(rx[0].sequence_id > lethal_dmg_seq, "PlayerDeath follows lethal Damage in sequence order");

    g_tests_passed++;
}

static void test_arsenal_handedness_and_batches() {
    LH_D3Q_ResetState();
    drain_rx();
    LH_EventPacket rx[8];

    /* 1. Right-handed Pistol 1H -> arm (+1.40, 0.35, 0.25) PREFER_EMS + shoulder SUPPRESS_EMS, shared hash */
    EXPECT_TRUE(LH_D3Q_ProcessWeaponFire(LH_D3Q_WEAP_PISTOL, false, false, 1.0f), "Pistol R 1H");
    size_t n = recv_packets(rx, 8);
    EXPECT_TRUE(n == 2, "Pistol emits arm + shoulder");
    EXPECT_TRUE(rx[0].zone_hint == LH_ZONE_ARM_RIGHT, "Right arm zone");
    EXPECT_NEAR(rx[0].entry_pos[0], 1.40f, 0.01f, "Right arm X=+1.40");
    EXPECT_NEAR(rx[0].entry_pos[1], 0.35f, 0.01f, "Right arm Y=+0.35");
    EXPECT_NEAR(rx[0].entry_pos[2], 0.25f, 0.01f, "Right arm Z=+0.25");
    EXPECT_TRUE((rx[0].flags & LH_FLAG_PREFER_EMS) != 0, "Pistol arm PREFER_EMS");
    EXPECT_TRUE((rx[1].flags & LH_FLAG_SUPPRESS_EMS) != 0, "Pistol shoulder SUPPRESS_EMS");
    EXPECT_TRUE(rx[0].payload.synth.effect_hash == lh_fnv1a_hash("Pistol") &&
                rx[1].payload.synth.effect_hash == lh_fnv1a_hash("Pistol"), "Pistol shared hash");

    /* 2. Left-handed Double-Barrel Shotgun (RoE) 2H stabilised -> 3 packets, ALL hash == 0x850757E7 */
    EXPECT_TRUE(LH_D3Q_ProcessWeaponFire(LH_D3Q_WEAP_DOUBLE_BARREL, true, true, 1.0f), "DoubleBarrel L 2H");
    n = recv_packets(rx, 8);
    EXPECT_TRUE(n == 3, "DoubleBarrel 2H emits L arm + L shoulder + R support arm");
    EXPECT_TRUE(rx[0].zone_hint == LH_ZONE_ARM_LEFT && rx[0].entry_pos[0] < -1.39f, "Left arm (-1.40)");
    EXPECT_TRUE(rx[1].zone_hint == LH_ZONE_TORSO && rx[1].entry_pos[0] < 0.0f && rx[1].spread_radius >= 1.0f, "Left shoulder wide wrap");
    EXPECT_TRUE(rx[2].zone_hint == LH_ZONE_ARM_RIGHT && rx[2].entry_pos[0] > 1.39f, "Right off-hand (+1.40)");
    for (size_t i = 0; i < n; ++i) {
        EXPECT_TRUE(rx[i].payload.synth.effect_hash == 0x850757E7u, "Shotgun2x shared parity hash 0x850757E7");
        EXPECT_TRUE(has_exclusive_ems_flag(rx[i].flags), "Exclusive EMS flag on every batch packet");
    }

    /* 3. Rocket Launcher 2H -> 4 packets including rear backblast, shared hash */
    EXPECT_TRUE(LH_D3Q_ProcessWeaponFire(LH_D3Q_WEAP_ROCKETLAUNCHER, false, true, 1.0f), "Rocket 2H");
    n = recv_packets(rx, 8);
    EXPECT_TRUE(n == 4 && rx[2].entry_pos[2] < -0.5f, "RocketLauncher rear backblast");
    EXPECT_TRUE((rx[0].flags & LH_FLAG_PREFER_EMS) != 0 && (rx[1].flags & LH_FLAG_SUPPRESS_EMS) != 0 &&
                (rx[2].flags & LH_FLAG_SUPPRESS_EMS) != 0 && (rx[3].flags & LH_FLAG_PREFER_EMS) != 0, "Rocket EMS flags");
    for (size_t i = 0; i < n; ++i) {
        EXPECT_TRUE(rx[i].payload.synth.effect_hash == lh_fnv1a_hash("RocketLauncher"), "RocketLauncher shared hash");
    }

    /* 4. BFG Charge scaling + BFG Fire discharge + 600ms post-fire cooldown suppressing SHADERPARM_RED fade-out */
    EXPECT_TRUE(LH_D3Q_ProcessWeaponCharge(LH_D3Q_WEAP_BFG, false, false, 0.85f), "BFGCharge");
    n = recv_packets(rx, 8);
    EXPECT_TRUE(n == 2 && (rx[0].flags & LH_FLAG_SUPPRESS_EMS) != 0, "BFGCharge high-level arm+chest SUPPRESS_EMS");
    EXPECT_TRUE(rx[0].payload.synth.effect_hash == lh_fnv1a_hash("BFGCharge") &&
                rx[1].payload.synth.effect_hash == lh_fnv1a_hash("BFGCharge"), "BFGCharge shared hash");

    EXPECT_TRUE(LH_D3Q_ProcessWeaponFire(LH_D3Q_WEAP_BFG, false, true, 1.0f), "BFGFire");
    n = recv_packets(rx, 8);
    EXPECT_TRUE(n == 1 && rx[0].payload_type == LH_PAYLOAD_CONTROL &&
                rx[0].payload.control.control_op == LH_CONTROL_STOP_BY_HASH &&
                rx[0].payload.control.data.stop.effect_hash == lh_fnv1a_hash("BFGCharge"),
                "BFGFire stops active BFGCharge first");
    n = recv_packets(rx, 8);
    EXPECT_TRUE(n == 3 && (rx[0].flags & LH_FLAG_PREFER_EMS) != 0 && (rx[0].flags & LH_FLAG_BYPASS_LIMITER) != 0, "BFGFire PREFER_EMS + BYPASS");
    EXPECT_TRUE(rx[0].payload.synth.effect_hash == lh_fnv1a_hash("BFGFire"), "BFGFire hash");

    /* Within 600ms of BFGFire, BFGCharge must be suppressed even if charge throttle was cleared */
    EXPECT_TRUE(!LH_D3Q_ProcessWeaponCharge(LH_D3Q_WEAP_BFG, false, false, 0.50f), "BFGCharge suppressed within 600ms post-BFGFire cooldown");
    uint8_t bfg_probe[LH_PACKET_SIZE_BYTES];
    EXPECT_TRUE(recv(g_rx_fd, bfg_probe, sizeof(bfg_probe), MSG_DONTWAIT) < 0, "No BFGCharge UDP datagram emitted during post-fire cooldown");

    /* 5. PlasmaGun -> square wave PREFER_EMS */
    EXPECT_TRUE(LH_D3Q_ProcessWeaponFire(LH_D3Q_WEAP_PLASMAGUN, false, false, 1.0f), "PlasmaGun");
    n = recv_packets(rx, 8);
    EXPECT_TRUE(n == 2 && rx[0].payload.synth.wave_shape == LH_WAVE_SQUARE && (rx[0].flags & LH_FLAG_PREFER_EMS) != 0, "PlasmaGun square PREFER_EMS");

    /* 6. Split melee/swing effect_hash tags: FistsHit/FistsSwing, FlashlightMelee/FlashlightSwing, ChainsawHit/ChainsawFire, ChainsawIdle */
    EXPECT_TRUE(LH_D3Q_ProcessWeaponMelee(LH_D3Q_WEAP_FISTS, true, true, true), "FistsHit");
    n = recv_packets(rx, 8);
    EXPECT_TRUE(n == 2 && rx[0].zone_hint == LH_ZONE_ARM_LEFT && (rx[0].flags & LH_FLAG_PREFER_EMS) != 0, "FistsHit PREFER_EMS");
    EXPECT_TRUE(rx[0].payload.synth.effect_hash == lh_fnv1a_hash("FistsHit"), "FistsHit hash");
    float fist_hit_e = rx[0].payload.synth.energy;

    EXPECT_TRUE(LH_D3Q_ProcessWeaponMelee(LH_D3Q_WEAP_FISTS, true, false, false), "FistsSwing");
    n = recv_packets(rx, 8);
    EXPECT_TRUE(n == 1 && rx[0].payload.synth.energy < fist_hit_e && (rx[0].flags & LH_FLAG_SUPPRESS_EMS) != 0, "FistsSwing lighter SUPPRESS_EMS");
    EXPECT_TRUE(rx[0].payload.synth.effect_hash == lh_fnv1a_hash("FistsSwing") &&
                rx[0].payload.synth.effect_hash != lh_fnv1a_hash("FistsHit"), "FistsSwing distinct hash");

    EXPECT_TRUE(LH_D3Q_ProcessWeaponMelee(LH_D3Q_WEAP_FLASHLIGHT, false, true, false), "FlashlightMelee");
    n = recv_packets(rx, 8);
    EXPECT_TRUE(n == 2 && (rx[0].flags & LH_FLAG_PREFER_EMS) != 0 && rx[0].payload.synth.effect_hash == lh_fnv1a_hash("FlashlightMelee"), "FlashlightMelee hash");

    EXPECT_TRUE(LH_D3Q_ProcessWeaponMelee(LH_D3Q_WEAP_FLASHLIGHT, false, false, false), "FlashlightSwing");
    n = recv_packets(rx, 8);
    EXPECT_TRUE(n == 1 && (rx[0].flags & LH_FLAG_SUPPRESS_EMS) != 0 && rx[0].payload.synth.effect_hash == lh_fnv1a_hash("FlashlightSwing"), "FlashlightSwing distinct hash");

    EXPECT_TRUE(LH_D3Q_ProcessWeaponMelee(LH_D3Q_WEAP_CHAINSAW, false, true, true), "ChainsawHit");
    n = recv_packets(rx, 8);
    EXPECT_TRUE(n == 2 && (rx[0].flags & LH_FLAG_PREFER_EMS) != 0 && rx[0].payload.synth.effect_hash == lh_fnv1a_hash("ChainsawHit"), "ChainsawHit hash");

    LH_D3Q_ResetState(); /* clear 75ms chainsaw fire throttle for air-cut check */
    drain_rx();
    EXPECT_TRUE(LH_D3Q_ProcessWeaponMelee(LH_D3Q_WEAP_CHAINSAW, false, false, false), "ChainsawFire air cut");
    n = recv_packets(rx, 8);
    EXPECT_TRUE(n == 2 && (rx[0].flags & LH_FLAG_SUPPRESS_EMS) != 0 &&
                (rx[0].flags & LH_FLAG_REPLACE_BY_HASH) != 0 &&
                (rx[0].flags & LH_FLAG_SUSTAINED) != 0 &&
                rx[0].payload.synth.effect_hash == lh_fnv1a_hash("ChainsawFire"), "ChainsawFire empty-air suppresses EMS + sustained");

    EXPECT_TRUE(LH_D3Q_ProcessWeaponAction(LH_D3Q_WACT_CHAINSAW_IDLE, false, false), "ChainsawIdle");
    n = recv_packets(rx, 8);
    EXPECT_TRUE(n == 1 && (rx[0].flags & LH_FLAG_SUPPRESS_EMS) != 0 &&
                (rx[0].flags & LH_FLAG_REPLACE_BY_HASH) != 0 &&
                (rx[0].flags & LH_FLAG_SUSTAINED) == 0 &&
                rx[0].payload.synth.effect_hash == lh_fnv1a_hash("ChainsawIdle"), "ChainsawIdle SUPPRESS_EMS + REPLACE_BY_HASH (no SUSTAINED)");

    /* 7. RoE Grabber (GrabberHold = SUPPRESS_EMS, GrabberCatch & GrabberLaunch = PREFER_EMS) & Artifact (SUPPRESS_EMS) */
    EXPECT_TRUE(LH_D3Q_ProcessGrabber(LH_D3Q_GRAB_HOLD, false, false, 0.5f), "GrabberHold");
    n = recv_packets(rx, 8);
    EXPECT_TRUE(n == 1 && (rx[0].flags & LH_FLAG_SUPPRESS_EMS) != 0 && rx[0].payload.synth.effect_hash == lh_fnv1a_hash("GrabberHold"), "GrabberHold");

    EXPECT_TRUE(LH_D3Q_ProcessGrabber(LH_D3Q_GRAB_CATCH_PROJECTILE, false, false, 1.0f), "GrabberCatch parry");
    n = recv_packets(rx, 8);
    EXPECT_TRUE(n == 2 && (rx[0].flags & LH_FLAG_PREFER_EMS) != 0 &&
                rx[0].payload.synth.effect_hash == lh_fnv1a_hash("GrabberCatch"), "GrabberCatch distinct hash & PREFER_EMS");

    EXPECT_TRUE(LH_D3Q_ProcessGrabber(LH_D3Q_GRAB_LAUNCH, false, true, 1.0f), "GrabberLaunch");
    n = recv_packets(rx, 8);
    EXPECT_TRUE(n == 3 && (rx[0].flags & LH_FLAG_PREFER_EMS) != 0 &&
                rx[0].payload.synth.effect_hash == lh_fnv1a_hash("GrabberLaunch") &&
                rx[0].payload.synth.effect_hash != lh_fnv1a_hash("GrabberCatch"), "GrabberLaunch PREFER_EMS & distinct from Catch");

    EXPECT_TRUE(LH_D3Q_ProcessArtifact("helltime"), "ArtifactActivate");
    n = recv_packets(rx, 8);
    EXPECT_TRUE(n == 1 && (rx[0].flags & LH_FLAG_SUPPRESS_EMS) != 0 &&
                fabsf(rx[0].entry_pos[2]) < 0.01f &&
                rx[0].payload.synth.effect_hash == lh_fnv1a_hash("ArtifactActivate"), "Artifact single central Z=0 SUPPRESS_EMS");

    /* 8. UI weapon actions: Canonical Flashlight (0xE7060113), Reload, Switch, SoulCubeReady, SoulCubeFire vs SoulCubeReturn */
    EXPECT_TRUE(LH_D3Q_ProcessWeaponAction(LH_D3Q_WACT_FLASHLIGHT_TOGGLE, false, false), "Flashlight");
    n = recv_packets(rx, 8);
    EXPECT_TRUE(n == 1 && rx[0].bus_id == LH_BUS_UI_FEEDBACK && (rx[0].flags & LH_FLAG_SUPPRESS_EMS) != 0, "Flashlight UI SUPPRESS_EMS");
    EXPECT_TRUE(rx[0].payload.synth.effect_hash == 0xE7060113u, "Canonical Flashlight hash 0xE7060113");

    EXPECT_TRUE(LH_D3Q_ProcessWeaponAction(LH_D3Q_WACT_RELOAD, false, false), "WeaponReload");
    n = recv_packets(rx, 8);
    EXPECT_TRUE(n == 1 && rx[0].bus_id == LH_BUS_UI_FEEDBACK && (rx[0].flags & LH_FLAG_SUPPRESS_EMS) != 0, "WeaponReload SUPPRESS_EMS");

    EXPECT_TRUE(LH_D3Q_ProcessWeaponAction(LH_D3Q_WACT_SWITCH, false, false), "WeaponSwitch");
    n = recv_packets(rx, 8);
    EXPECT_TRUE(n == 1 && rx[0].bus_id == LH_BUS_UI_FEEDBACK && (rx[0].flags & LH_FLAG_SUPPRESS_EMS) != 0, "WeaponSwitch SUPPRESS_EMS");

    EXPECT_TRUE(LH_D3Q_ProcessWeaponAction(LH_D3Q_WACT_SOULCUBE_READY, false, false), "SoulCubeReady");
    n = recv_packets(rx, 8);
    EXPECT_TRUE(n == 1 && rx[0].bus_id == LH_BUS_PLAYER_VITALS && (rx[0].flags & LH_FLAG_SUPPRESS_EMS) != 0 &&
                rx[0].payload.synth.effect_hash == lh_fnv1a_hash("SoulCubeReady"), "SoulCubeReady SUPPRESS_EMS");

    EXPECT_TRUE(LH_D3Q_ProcessWeaponFire(LH_D3Q_WEAP_SOULCUBE, false, false, 1.0f), "SoulCubeFire");
    n = recv_packets(rx, 8);
    EXPECT_TRUE(n == 2 && rx[0].payload.synth.effect_hash == lh_fnv1a_hash("SoulCubeFire") &&
                rx[1].payload.synth.effect_hash == lh_fnv1a_hash("SoulCubeFire"), "SoulCubeFire shared hash");

    EXPECT_TRUE(LH_D3Q_ProcessWeaponAction(LH_D3Q_WACT_SOULCUBE_RETURN, false, false), "SoulCubeReturn");
    n = recv_packets(rx, 8);
    EXPECT_TRUE(n == 2 && (rx[0].flags & LH_FLAG_SUPPRESS_EMS) != 0 &&
                rx[0].payload.synth.effect_hash == lh_fnv1a_hash("SoulCubeReturn") &&
                rx[1].payload.synth.effect_hash == lh_fnv1a_hash("SoulCubeReturn") &&
                rx[0].payload.synth.effect_hash != lh_fnv1a_hash("SoulCubeFire"), "SoulCubeReturn distinct hash & SUPPRESS_EMS");

    g_tests_passed++;
}

static void test_environment_vitals_and_pda() {
    LH_D3Q_ResetState();
    drain_rx();

    const float chest[3] = { 0.0f, 0.0f, 46.0f };
    const float near_exp[3] = { 180.0f, 0.0f, 46.0f };
    const float far_exp[3]  = { 900.0f, 0.0f, 46.0f };
    LH_EventPacket rx[8];

    /* 1. Nearby 3D explosion (<600u) vs culled distant explosion (>600u) */
    EXPECT_TRUE(!LH_D3Q_ProcessExplosion(far_exp, 180.0f, 1.0f, chest, 0.0f), "Far explosion (>600u) culled");
    EXPECT_TRUE(LH_D3Q_ProcessExplosion(near_exp, 180.0f, 1.0f, chest, 0.0f), "Near explosion emitted");
    size_t n = recv_packets(rx, 8);
    EXPECT_TRUE(n == 1 && rx[0].bus_id == LH_BUS_ENVIRONMENT && (rx[0].flags & LH_FLAG_SUPPRESS_EMS) != 0, "Explosion3D SUPPRESS_EMS");
    EXPECT_TRUE(rx[0].payload.synth.base_freq_hz >= 26.0f && rx[0].payload.synth.base_freq_hz <= 38.0f, "Explosion3D 26..38Hz");

    /* 2. ScreenShake central torso (|z| < 0.25) */
    EXPECT_TRUE(LH_D3Q_ProcessScreenShake(0.8f, 280.0f), "ScreenShake");
    n = recv_packets(rx, 8);
    EXPECT_TRUE(n == 1 && fabsf(rx[0].entry_pos[2]) < 0.25f && (rx[0].flags & LH_FLAG_SUPPRESS_EMS) != 0, "ScreenShake central SUPPRESS_EMS");

    /* 3. Landing, Teleport, Optional Footstep */
    EXPECT_TRUE(LH_D3Q_ProcessLanding(16.0f), "Landing");
    n = recv_packets(rx, 8);
    EXPECT_TRUE(n == 1 && rx[0].zone_hint == LH_ZONE_FEET && (rx[0].flags & LH_FLAG_SUPPRESS_EMS) != 0, "Landing feet SUPPRESS_EMS");

    EXPECT_TRUE(LH_D3Q_ProcessTeleport(), "Teleport");
    n = recv_packets(rx, 8);
    EXPECT_TRUE(n == 1 && rx[0].bus_id == LH_BUS_ENVIRONMENT && (rx[0].flags & LH_FLAG_SUPPRESS_EMS) != 0, "Teleport SUPPRESS_EMS");

    EXPECT_TRUE(!LH_D3Q_ProcessFootstep(false, 1.0f), "Footstep disabled by default");
    EXPECT_TRUE(LH_D3Q_ProcessFootstep(true, 1.0f), "Footstep enabled");
    n = recv_packets(rx, 8);
    EXPECT_TRUE(n == 1 && rx[0].zone_hint == LH_ZONE_FEET && (rx[0].flags & LH_FLAG_SUPPRESS_EMS) != 0, "Footstep feet SUPPRESS_EMS");

    /* 4. Dynamic Heartbeat lub-dub at (-0.30, 0.65, 0.95) + Mars LowOxygen (<35% air) + cinematic pause suppression */
    LH_D3Q_ProcessFrameState(1000, true, false, false, 18, 0, false, 100, false, false, true, true);
    n = recv_packets(rx, 8);
    EXPECT_TRUE(n == 1 && rx[0].bus_id == LH_BUS_PLAYER_VITALS && (rx[0].flags & LH_FLAG_SUPPRESS_EMS) != 0, "HeartbeatLub emitted");
    EXPECT_NEAR(rx[0].entry_pos[0], -0.30f, 0.01f, "Heart X=-0.30");
    EXPECT_NEAR(rx[0].entry_pos[1],  0.65f, 0.01f, "Heart Y=+0.65");
    EXPECT_NEAR(rx[0].entry_pos[2],  0.95f, 0.01f, "Heart Z=+0.95");
    EXPECT_TRUE(rx[0].payload.synth.effect_hash == lh_fnv1a_hash("HeartbeatLub"), "HeartbeatLub hash");

    LH_D3Q_ProcessFrameState(1140, true, false, false, 18, 0, false, 100, false, false, true, true);
    n = recv_packets(rx, 8);
    EXPECT_TRUE(n == 1 && rx[0].payload.synth.effect_hash == lh_fnv1a_hash("HeartbeatDub"), "HeartbeatDub emitted");

    /* Mars Low Oxygen (<35% in vacuum) */
    LH_D3Q_ProcessFrameState(2000, true, false, false, 90, 0, true, 20, false, false, true, true);
    n = recv_packets(rx, 8);
    EXPECT_TRUE(n == 1 && rx[0].payload.synth.effect_hash == lh_fnv1a_hash("LowOxygen") && (rx[0].flags & LH_FLAG_SUPPRESS_EMS) != 0, "LowOxygen emitted");

    /* Cinematic suppresses vitals */
    LH_D3Q_ProcessFrameState(4000, true, false, true, 10, 0, true, 10, false, false, true, true);
    uint8_t probe[LH_PACKET_SIZE_BYTES];
    EXPECT_TRUE(recv(g_rx_fd, probe, sizeof(probe), MSG_DONTWAIT) < 0, "Cinematic suppresses heartbeat & oxygen");

    /* 5. HealStation, Pickups, PDA events (all SUPPRESS_EMS) */
    EXPECT_TRUE(LH_D3Q_ProcessHealStation(80, 100), "HealStation");
    n = recv_packets(rx, 8);
    EXPECT_TRUE(n == 1 && (rx[0].flags & LH_FLAG_SUPPRESS_EMS) != 0 && rx[0].payload.synth.effect_hash == lh_fnv1a_hash("HealStation"), "HealStation");

    /* Simultaneous PickupHealth + PickupArmor must NOT suppress each other (separate debounce timers) */
    LH_D3Q_ResetState();
    drain_rx();
    EXPECT_TRUE(LH_D3Q_ProcessPickup(LH_D3Q_PICKUP_HEALTH, 25, false), "PickupHealth");
    n = recv_packets(rx, 8);
    EXPECT_TRUE(n == 1 && (rx[0].flags & LH_FLAG_SUPPRESS_EMS) != 0 && rx[0].payload.synth.effect_hash == lh_fnv1a_hash("PickupHealth"), "PickupHealth");

    EXPECT_TRUE(LH_D3Q_ProcessPickup(LH_D3Q_PICKUP_ARMOR, 25, false), "Simultaneous PickupArmor after PickupHealth");
    n = recv_packets(rx, 8);
    EXPECT_TRUE(n == 1 && (rx[0].flags & LH_FLAG_SUPPRESS_EMS) != 0 && rx[0].payload.synth.effect_hash == lh_fnv1a_hash("PickupArmor"), "PickupArmor independent of health timer");

    /* Immediate duplicate PickupArmor is still debounced within 140ms */
    EXPECT_TRUE(!LH_D3Q_ProcessPickup(LH_D3Q_PICKUP_ARMOR, 25, false), "Duplicate PickupArmor debounced");

    EXPECT_TRUE(LH_D3Q_ProcessPickup(LH_D3Q_PICKUP_AMMO, 12, false), "PickupAmmo");
    n = recv_packets(rx, 8);
    EXPECT_TRUE(n == 1 && (rx[0].flags & LH_FLAG_SUPPRESS_EMS) != 0 && rx[0].payload.synth.effect_hash == lh_fnv1a_hash("PickupAmmo"), "PickupAmmo");

    EXPECT_TRUE(LH_D3Q_ProcessPickup(LH_D3Q_PICKUP_WEAPON, 1, false), "PickupWeapon");
    n = recv_packets(rx, 8);
    EXPECT_TRUE(n == 2 && (rx[0].flags & LH_FLAG_SUPPRESS_EMS) != 0 && rx[0].payload.synth.effect_hash == lh_fnv1a_hash("PickupWeapon"), "PickupWeapon");

    EXPECT_TRUE(LH_D3Q_ProcessPdaEvent(LH_D3Q_PDA_OPEN, false), "PdaOpen");
    n = recv_packets(rx, 8);
    EXPECT_TRUE(n == 1 && rx[0].bus_id == LH_BUS_UI_FEEDBACK && (rx[0].flags & LH_FLAG_SUPPRESS_EMS) != 0, "PdaOpen");

    EXPECT_TRUE(LH_D3Q_ProcessPdaEvent(LH_D3Q_PDA_TOUCH, false), "PdaTouch");
    n = recv_packets(rx, 8);
    EXPECT_TRUE(n == 1 && rx[0].zone_hint == LH_ZONE_HAND_RIGHT && (rx[0].flags & LH_FLAG_SUPPRESS_EMS) != 0, "PdaTouch hand");
    EXPECT_NEAR(rx[0].entry_pos[0], 1.80f, 0.01f, "Hand TCS X=+1.80");

    EXPECT_TRUE(LH_D3Q_ProcessPdaEvent(LH_D3Q_PDA_ALARM, false), "PdaAlarm");
    n = recv_packets(rx, 8);
    EXPECT_TRUE(n == 1 && rx[0].payload.synth.effect_hash == lh_fnv1a_hash("PdaAlarm"), "PdaAlarm");

    g_tests_passed++;
}

static void test_all_lh_test_commands() {
    LH_D3Q_ResetState();
    drain_rx();

    const char *effects[] = {
        "front", "back", "left", "right", "headshot", "melee", "plasma", "explosion",
        "pistol", "shotgun", "doublebarrel", "machinegun", "chaingun", "plasmagun",
        "rocket", "bfg", "chainsaw", "soulcube", "grabber", "flashlight",
        "pda", "heal", "oxygen", "heartbeat", "teleport", "death",
        "fists", "grenade", "artifact", "fire", "shock", "armor", "fall", "shake", "landing", "footstep"
    };
    const size_t count = sizeof(effects) / sizeof(effects[0]);
    for (size_t i = 0; i < count; ++i) {
        drain_rx();
        EXPECT_TRUE(LH_D3Q_TriggerTestEffect(effects[i], false, true), effects[i]);
        LH_EventPacket rx[8];
        size_t n = recv_packets(rx, 8);
        EXPECT_TRUE(n >= 1, effects[i]);
        EXPECT_TRUE(rx[0].sequence_id > 0, "Monotonic sequence_id assigned");
        EXPECT_TRUE(rx[0].payload.synth.effect_hash != 0u, "Non-zero FNV-1a effect_hash stamped");
        for (size_t j = 0; j < n; ++j) {
            EXPECT_TRUE(rx[j].payload.synth.effect_hash == rx[0].payload.synth.effect_hash,
                        "Batch packets share identical effect_hash");
            EXPECT_TRUE(has_exclusive_ems_flag(rx[j].flags), "Every packet sets explicit EMS flag");
        }
    }

    EXPECT_TRUE(!LH_D3Q_TriggerTestEffect("nonexistent_effect", false, false), "Unknown effect returns false");

    LH_UdpStats st;
    lh_udp_get_stats(&st);
    EXPECT_TRUE(st.packets_sent >= count && st.send_errors == 0, "All UDP loopback datagrams delivered with zero errors");

    g_tests_passed++;
}

static void test_wave6_spreads_c2_armor_break_and_chainsaw_anti_tetanus() {
    LH_D3Q_ResetState();
    LH_D3Q_SetTestNowMs(0ULL);
    drain_rx();
    LH_EventPacket rx[16];

    /* 1. Wave 6 SetActiveGame on ResetState */
    LH_D3Q_ResetState();
    size_t n = recv_packets(rx, 16);
    EXPECT_TRUE(n >= 1 && rx[0].payload_type == LH_PAYLOAD_CONTROL &&
                rx[0].payload.control.control_op == LH_CONTROL_SET_ACTIVE_GAME &&
                strncmp(rx[0].payload.control.data.game_id, "standalone-Doom3Quest", 21) == 0,
                "ResetState emits SetActiveGame(standalone-Doom3Quest)");

    /* 2. Per-weapon torso spread_radius differentiation & torso_decay >= 85 ms */
    drain_rx();
    EXPECT_TRUE(LH_D3Q_ProcessWeaponFire(LH_D3Q_WEAP_PISTOL, false, false, 1.0f), "Pistol");
    n = recv_packets(rx, 8);
    float sp_pistol = rx[1].spread_radius;
    EXPECT_TRUE(n >= 2 && rx[1].payload.synth.decay_ms >= 85.0f, "Pistol torso decay >= 85 ms");

    EXPECT_TRUE(LH_D3Q_ProcessWeaponFire(LH_D3Q_WEAP_MACHINEGUN, false, true, 1.0f), "MachineGun");
    n = recv_packets(rx, 8);
    float sp_mg = rx[1].spread_radius;
    EXPECT_TRUE(n >= 2 && rx[1].payload.synth.decay_ms >= 85.0f, "MachineGun torso decay >= 85 ms");

    EXPECT_TRUE(LH_D3Q_ProcessWeaponFire(LH_D3Q_WEAP_CHAINGUN, false, true, 1.0f), "Chaingun");
    n = recv_packets(rx, 8);
    float sp_cg = rx[1].spread_radius;

    EXPECT_TRUE(LH_D3Q_ProcessWeaponFire(LH_D3Q_WEAP_SHOTGUN, false, true, 1.0f), "Shotgun");
    n = recv_packets(rx, 8);
    float sp_sg = rx[1].spread_radius;

    EXPECT_TRUE(LH_D3Q_ProcessWeaponFire(LH_D3Q_WEAP_DOUBLE_BARREL, false, true, 1.0f), "Shotgun2x");
    n = recv_packets(rx, 8);
    float sp_db = rx[1].spread_radius;

    EXPECT_TRUE(sp_pistol < sp_mg && sp_mg < sp_cg && sp_cg < sp_sg && sp_sg < sp_db,
                "Weapon spreads differentiate: Pistol < MachineGun < Chaingun < Shotgun < Shotgun2x");

    /* 3. Heavy unarmored piercing bullet (>= 40 dmg) -> C.2 Penetration with 0x38..0x3F == 0 */
    const float chest[3] = { 0.0f, 0.0f, 46.0f };
    const float src_front[3] = { 100.0f, 0.0f, 46.0f };
    EXPECT_TRUE(LH_D3Q_ProcessDamage(55, 0, 0, LH_D3Q_DMG_BULLET, false, src_front, nullptr, chest, 0.0f, true),
                "Heavy piercing bullet emits C.2");
    n = recv_packets(rx, 8);
    EXPECT_TRUE(n == 1 && (rx[0].flags & LH_FLAG_PENETRATION) != 0, "Heavy bullet sets C.2 PENETRATION");
    EXPECT_NEAR(rx[0].payload.trajectory.exit_dir[2], -1.0f, 0.02f, "C.2 exit_dir points to back");
    for (int i = 0; i < 8; ++i) {
        EXPECT_TRUE(rx[0].payload.trajectory.reserved[i] == 0u, "C.2 bytes 0x38..0x3F == 0");
    }

    /* 4. Armor shatter has dedicated "ArmorBreak" hash distinct from DamageBullet/DamageArmor */
    EXPECT_TRUE(LH_D3Q_ProcessDamage(12, 18, 0, LH_D3Q_DMG_BULLET, false, src_front, nullptr, chest, 0.0f, true),
                "Armor shatter");
    n = recv_packets(rx, 8);
    EXPECT_TRUE(n == 2 && rx[0].payload.synth.effect_hash == lh_fnv1a_hash("DamageArmor") &&
                rx[1].payload.synth.effect_hash == lh_fnv1a_hash("ArmorBreak"),
                "Armor shatter emits distinct ArmorBreak hash alongside DamageArmor");

    /* 5. ChainsawHit Anti-Tetanus: continuous 75 ms vibro, EMS pulsed >= 280 ms (gap >= 225 ms) */
    LH_D3Q_ResetState();
    drain_rx();
    uint64_t ems_times[4] = { 0, 0, 0, 0 };
    int ems_count = 0;
    int total_ticks = 0;
    for (uint64_t t = 5000ULL; t <= 5800ULL; t += 75ULL) {
        LH_D3Q_SetTestNowMs(t);
        if (LH_D3Q_ProcessWeaponMelee(LH_D3Q_WEAP_CHAINSAW, false, true, true)) {
            total_ticks++;
            n = recv_packets(rx, 8);
            EXPECT_TRUE(n == 2 && (rx[0].flags & LH_FLAG_SUSTAINED) != 0 && (rx[1].flags & LH_FLAG_SUPPRESS_EMS) != 0,
                        "ChainsawHit sustained vibro + torso SUPPRESS_EMS");
            if ((rx[0].flags & LH_FLAG_PREFER_EMS) != 0) {
                EXPECT_TRUE(rx[0].payload.synth.decay_ms <= 60.0f, "ChainsawHit EMS pulse decay <= 60 ms");
                if (ems_count < 4) ems_times[ems_count++] = t;
            }
        }
    }
    EXPECT_TRUE(total_ticks >= 10 && ems_count >= 2, "Multiple chainsaw vibro ticks and >= 2 EMS pulses");
    EXPECT_TRUE((ems_times[1] - ems_times[0]) >= 280ULL, "ChainsawHit EMS interval >= 280 ms (gap >= 225 ms)");

    /* 6. Sustained StopByHash on loop exit / death */
    drain_rx();
    LH_D3Q_SetTestNowMs(7000ULL);
    EXPECT_TRUE(LH_D3Q_ProcessWeaponCharge(LH_D3Q_WEAP_BFG, false, false, 0.7f), "Start BFGCharge");
    drain_rx();
    EXPECT_TRUE((LH_D3Q_GetActiveSustainedMask() & LH_D3Q_SUST_BFG_CHARGE) != 0, "BFGCharge active bit set");
    LH_D3Q_StopSustained(LH_D3Q_SUST_BFG_CHARGE | LH_D3Q_SUST_CHAINSAW_HIT);
    n = recv_packets(rx, 8);
    EXPECT_TRUE(n >= 2 && rx[0].payload_type == LH_PAYLOAD_CONTROL &&
                rx[0].payload.control.control_op == LH_CONTROL_STOP_BY_HASH,
                "StopSustained emits LH_CONTROL_STOP_BY_HASH packets");
    EXPECT_TRUE(LH_D3Q_GetActiveSustainedMask() == 0u, "Active sustained mask cleared after StopSustained");

    /* 7. Hotfix checks: ChainsawIdle omits SUSTAINED, GrabberHold <=75ms, foot hit skips C.2, BFGFire stops BFGCharge */
    LH_D3Q_ResetState();
    drain_rx();
    LH_D3Q_SetTestNowMs(8000ULL);
    EXPECT_TRUE(LH_D3Q_ProcessWeaponAction(LH_D3Q_WACT_CHAINSAW_IDLE, false, false), "ChainsawIdle emits");
    n = recv_packets(rx, 8);
    EXPECT_TRUE(n == 1 && (rx[0].flags & LH_FLAG_REPLACE_BY_HASH) != 0 && (rx[0].flags & LH_FLAG_SUSTAINED) == 0,
                "ChainsawIdle uses REPLACE_BY_HASH without SUSTAINED watchdog");

    EXPECT_TRUE(LH_D3Q_ProcessGrabber(LH_D3Q_GRAB_HOLD, false, false, 0.5f), "GrabberHold t=8000");
    n = recv_packets(rx, 8);
    EXPECT_TRUE(n == 1 && (rx[0].flags & LH_FLAG_SUSTAINED) != 0, "GrabberHold uses SUSTAINED");
    LH_D3Q_SetTestNowMs(8075ULL);
    EXPECT_TRUE(LH_D3Q_ProcessGrabber(LH_D3Q_GRAB_HOLD, false, false, 0.5f), "GrabberHold refreshes at +75 ms (< 80 ms)");
    drain_rx();

    const float src_foot[3] = { 100.0f, 0.0f, 10.0f };
    EXPECT_TRUE(LH_D3Q_ProcessDamage(55, 0, 0, LH_D3Q_DMG_BULLET, false, src_foot, nullptr, chest, 0.0f, true),
                "Heavy foot bullet damage");
    n = recv_packets(rx, 8);
    EXPECT_TRUE(n == 1 && rx[0].zone_hint == LH_ZONE_FEET && (rx[0].flags & LH_FLAG_PENETRATION) == 0,
                "Heavy bullet to feet stays LH_ZONE_FEET without C.2 promotion");

    LH_D3Q_SetTestNowMs(9000ULL);
    EXPECT_TRUE(LH_D3Q_ProcessWeaponCharge(LH_D3Q_WEAP_BFG, false, false, 0.8f), "Start BFGCharge before fire");
    drain_rx();
    EXPECT_TRUE(LH_D3Q_ProcessWeaponFire(LH_D3Q_WEAP_BFG, false, false, 1.0f), "BFGFire");
    n = recv_packets(rx, 8);
    EXPECT_TRUE(n == 1 && rx[0].payload_type == LH_PAYLOAD_CONTROL &&
                rx[0].payload.control.control_op == LH_CONTROL_STOP_BY_HASH &&
                rx[0].payload.control.data.stop.effect_hash == lh_fnv1a_hash("BFGCharge"),
                "BFGFire immediately emits StopByHash for BFGCharge");
    n = recv_packets(rx, 8);
    EXPECT_TRUE(n == 2 && rx[0].payload.synth.effect_hash == lh_fnv1a_hash("BFGFire"),
                "BFGFire batch follows StopByHash");

    LH_D3Q_SetTestNowMs(0ULL);
    g_tests_passed++;
}

int main() {
    printf("=== Doom3Quest LibreHaptics Native C++17 & UDP Loopback Test Suite ===\n");
    setup_loopback_rx();
    printf("Bound test UDP receiver on 127.0.0.1:%u\n", static_cast<unsigned>(g_rx_port));

    test_abi_layout_and_hashes();
    test_tcs_projection();
    test_damage_classification_and_synthesis();
    test_arsenal_handedness_and_batches();
    test_environment_vitals_and_pda();
    test_all_lh_test_commands();
    test_wave6_spreads_c2_armor_break_and_chainsaw_anti_tetanus();

    LH_D3Q_Shutdown();
    if (g_rx_fd >= 0) close(g_rx_fd);

    printf("Results: %d passed, %d failed\n", g_tests_passed, g_tests_failed);
    return (g_tests_failed == 0) ? 0 : 1;
}
