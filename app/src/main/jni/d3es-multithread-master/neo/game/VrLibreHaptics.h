/**
 * LibreHaptics (Loom Engine) Spatial Telemetry & Synthesis Bridge for Doom3Quest
 * File: VrLibreHaptics.h (ABI v1.1 + LHFX v1.1)
 *
 * Native idTech 4 / Doom 3 VR integration supporting:
 *   - Doom 3 (base), Resurrection of Evil (d3xp), The Lost Mission (d3le),
 *     Classic Doom (cdoom), Doom 2 (Doom_II_for_Doom_3_unofficial), and
 *     The Failed Project / Phobos (tfphobos).
 *   - Sends strict 64-byte LH_EventPacket frames via non-blocking POSIX UDP
 *     (127.0.0.1:19800) to LibreHaptics Player Lite (:loom_service).
 *
 * Defensive modding guarantees:
 *   - Zero background threads (strictly main game thread, monotonic rate-limited)
 *   - Zero heap allocations on hot path (stack-allocated LH_EventPacket batches)
 *   - Non-blocking socket (O_NONBLOCK / MSG_DONTWAIT) with silent error isolation
 */

#ifndef VR_LIBREHAPTICS_H
#define VR_LIBREHAPTICS_H

#include <stdint.h>
#include <stdbool.h>
#include "lh_udp_client.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ============================================================================
 * Spatial Projection Types (idTech 4 3D World (+Z Up) -> LibreHaptics TCS)
 * ============================================================================ */

typedef struct {
    float   x;
    float   y;
    float   z;
    uint8_t zone_hint;
    bool    is_headshot;
} LH_D3Q_TcsHitPoint;

typedef enum {
    LH_D3Q_DMG_BULLET    = 0,
    LH_D3Q_DMG_MELEE     = 1,
    LH_D3Q_DMG_PLASMA    = 2,
    LH_D3Q_DMG_FIRE      = 3,
    LH_D3Q_DMG_SHOCK     = 4,
    LH_D3Q_DMG_EXPLOSION = 5,
    LH_D3Q_DMG_FALL      = 6,
    LH_D3Q_DMG_SUFFOCATE = 7,
    LH_D3Q_DMG_BURN      = 8,
    LH_D3Q_DMG_CRUSH     = 9
} LH_D3Q_DamageKind;

typedef enum {
    LH_D3Q_WEAP_UNKNOWN        = 0,
    LH_D3Q_WEAP_FISTS          = 1,
    LH_D3Q_WEAP_FLASHLIGHT     = 2,
    LH_D3Q_WEAP_CHAINSAW       = 3,
    LH_D3Q_WEAP_PISTOL         = 4,
    LH_D3Q_WEAP_SHOTGUN        = 5,
    LH_D3Q_WEAP_DOUBLE_BARREL  = 6,
    LH_D3Q_WEAP_MACHINEGUN     = 7,
    LH_D3Q_WEAP_CHAINGUN       = 8,
    LH_D3Q_WEAP_HANDGRENADE    = 9,
    LH_D3Q_WEAP_PLASMAGUN      = 10,
    LH_D3Q_WEAP_ROCKETLAUNCHER = 11,
    LH_D3Q_WEAP_BFG            = 12,
    LH_D3Q_WEAP_SOULCUBE       = 13,
    LH_D3Q_WEAP_GRABBER        = 14,
    LH_D3Q_WEAP_ARTIFACT       = 15
} LH_D3Q_WeaponId;

typedef enum {
    LH_D3Q_WACT_RELOAD            = 0,
    LH_D3Q_WACT_RELOAD_FINISH     = 1,
    LH_D3Q_WACT_SWITCH            = 2,
    LH_D3Q_WACT_FLASHLIGHT_TOGGLE = 3,
    LH_D3Q_WACT_GRENADE_PIN       = 4,
    LH_D3Q_WACT_SOULCUBE_READY    = 5,
    LH_D3Q_WACT_SOULCUBE_RETURN   = 6,
    LH_D3Q_WACT_CHAINSAW_IDLE     = 7
} LH_D3Q_WeaponAction;

typedef enum {
    LH_D3Q_GRAB_HOLD             = 0,
    LH_D3Q_GRAB_LAUNCH           = 1,
    LH_D3Q_GRAB_CATCH_PROJECTILE = 2
} LH_D3Q_GrabberAction;

typedef enum {
    LH_D3Q_PICKUP_HEALTH = 0,
    LH_D3Q_PICKUP_ARMOR  = 1,
    LH_D3Q_PICKUP_AMMO   = 2,
    LH_D3Q_PICKUP_WEAPON = 3
} LH_D3Q_PickupKind;

typedef enum {
    LH_D3Q_PDA_OPEN  = 0,
    LH_D3Q_PDA_CLOSE = 1,
    LH_D3Q_PDA_TOUCH = 2,
    LH_D3Q_PDA_ALARM = 3
} LH_D3Q_PdaEvent;

typedef enum {
    LH_D3Q_SUST_NONE          = 0u,
    LH_D3Q_SUST_BFG_CHARGE    = 1u << 0,
    LH_D3Q_SUST_CHAINGUN_SPIN = 1u << 1,
    LH_D3Q_SUST_GRABBER_HOLD  = 1u << 2,
    LH_D3Q_SUST_CHAINSAW_IDLE = 1u << 3,
    LH_D3Q_SUST_CHAINSAW_HIT  = 1u << 4,
    LH_D3Q_SUST_CHAINSAW_FIRE = 1u << 5
} LH_D3Q_SustainedBit;

/* ============================================================================
 * Lifecycle & Pure Testable Entry Points (host unit tests + idTech 4 hooks)
 * ============================================================================ */

void LH_D3Q_Init(void);
void LH_D3Q_Shutdown(void);
void LH_D3Q_ResetState(void);
void LH_D3Q_StopSustained(uint32_t bit_mask);
void LH_D3Q_StopAllSustained(void);
uint32_t LH_D3Q_GetActiveSustainedMask(void);

/**
 * Projects an idTech 4 world-space delta (sourcePos - playerChestPos, +Z up,
 * yaw=0 -> +X forward, +Y left) onto the LibreHaptics Torso Coordinate System
 * (TCS: -X Left / +X Right, -Y Waist / +Y Head, -Z Back / +Z Front).
 * Torso hits remain on the pure normalized unit cylinder (ux, y, uz).
 */
LH_D3Q_TcsHitPoint LH_D3Q_ProjectWorldDelta(
    float dx,
    float dy,
    float dz,
    float torso_yaw_deg,
    bool has_exact_height
);

/**
 * Classifies an idTech 4 damageDef name and dictionary flags into LH_D3Q_DamageKind.
 */
LH_D3Q_DamageKind LH_D3Q_ClassifyDamageDef(
    const char *damage_def_name,
    bool dict_burn,
    bool dict_no_air,
    bool dict_has_radius,
    bool attacker_is_world
);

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
);

bool LH_D3Q_ProcessWeaponFire(
    LH_D3Q_WeaponId weapon,
    bool is_left_hand,
    bool is_stabilised,
    float power_scale
);

bool LH_D3Q_ProcessWeaponMelee(
    LH_D3Q_WeaponId weapon,
    bool is_left_hand,
    bool did_hit,
    bool hit_flesh
);

bool LH_D3Q_ProcessWeaponCharge(
    LH_D3Q_WeaponId weapon,
    bool is_left_hand,
    bool is_stabilised,
    float charge_norm
);

bool LH_D3Q_ProcessWeaponAction(
    LH_D3Q_WeaponAction action,
    bool is_left_hand,
    bool is_stabilised
);

bool LH_D3Q_ProcessGrabber(
    LH_D3Q_GrabberAction action,
    bool is_left_hand,
    bool is_stabilised,
    float intensity_norm
);

bool LH_D3Q_ProcessArtifact(
    const char *powerup_name
);

bool LH_D3Q_ProcessExplosion(
    const float explosion_pos[3],
    float radius,
    float dmg_power,
    const float player_chest_pos[3],
    float torso_yaw_deg
);

bool LH_D3Q_ProcessScreenShake(
    float shake_volume,
    float duration_ms
);

bool LH_D3Q_ProcessLanding(
    float impact_delta
);

bool LH_D3Q_ProcessTeleport(void);

bool LH_D3Q_ProcessFootstep(
    bool footsteps_enabled,
    float speed_norm
);

bool LH_D3Q_ProcessPickup(
    LH_D3Q_PickupKind kind,
    int amount,
    bool is_left_hand
);

bool LH_D3Q_ProcessHealStation(
    int new_health,
    int max_health
);

bool LH_D3Q_ProcessPdaEvent(
    LH_D3Q_PdaEvent event_type,
    bool weapon_is_left_hand
);

bool LH_D3Q_ProcessDeath(void);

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
);

bool LH_D3Q_TriggerTestEffect(
    const char *effect_name,
    bool is_left_handed,
    bool is_stabilised
);

#ifdef LH_STANDALONE_TEST
void LH_D3Q_SetTestNowMs(uint64_t now_ms);
#endif

#ifdef __cplusplus
} /* extern "C" */
#endif

/* ============================================================================
 * idTech 4 / Doom3Quest Engine Hooks (compiled into libd3es_game.so)
 * ============================================================================ */
#if defined(__cplusplus) && !defined(LH_STANDALONE_TEST)

class idPlayer;
class idWeapon;
class idEntity;
class idDict;
class idVec3;
class idCmdArgs;

void LH_D3Q_OnFrame( idPlayer *player, bool airless, int airPct );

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
);

void LH_D3Q_OnPlayerDeath( idPlayer *player );
void LH_D3Q_OnPlayerTeleport( idPlayer *player );
void LH_D3Q_OnPlayerCrashLand( idPlayer *player, float delta, bool dealtDamage );
void LH_D3Q_OnPlayerFootstep( idPlayer *player, float horizSpeed );
void LH_D3Q_OnPlayerFlashlightToggle( idPlayer *player );
void LH_D3Q_OnPlayerHealStation( idPlayer *player, int newHealth, int maxHealth );
void LH_D3Q_OnPlayerPickup( idPlayer *player, LH_D3Q_PickupKind kind, int amount );
void LH_D3Q_OnPlayerPdaEvent( idPlayer *player, LH_D3Q_PdaEvent eventType );
void LH_D3Q_OnPlayerSoulCubeReady( idPlayer *player );
void LH_D3Q_OnPlayerSoulCubeReturn( idPlayer *player );
void LH_D3Q_OnPlayerArtifact( idPlayer *player, const char *powerupName );

void LH_D3Q_OnWeaponBeginAttack( idWeapon *weapon );
void LH_D3Q_OnWeaponTick( idWeapon *weapon, bool isAttacking, int lastAttackTime );
void LH_D3Q_OnWeaponFire( idWeapon *weapon, float powerScale, bool isDoubleBarrelEllipse );
void LH_D3Q_OnWeaponMelee( idWeapon *weapon, bool isFlashlight, bool didHit, bool hitFlesh );
void LH_D3Q_OnWeaponReload( idWeapon *weapon, bool finished );
void LH_D3Q_OnWeaponSwitch( idPlayer *player, int hand );

void LH_D3Q_OnGrabberHold( idPlayer *player, idWeapon *weapon, float progressNorm );
void LH_D3Q_OnGrabberLaunch( idPlayer *player, idWeapon *weapon );
void LH_D3Q_OnGrabberCatchProjectile( idPlayer *player, idWeapon *weapon );

void LH_D3Q_OnRadiusExplosion(
    const idVec3 &origin,
    float radius,
    float dmgPower,
    bool localPlayerWasDamaged
);

void LH_D3Q_OnScreenShake( idPlayer *player, float shakeVolume, float durationMs );

/* Console commands registered in SysCmds.cpp */
void Cmd_LH_Status_f( const idCmdArgs &args );
void Cmd_LH_Test_f( const idCmdArgs &args );

#endif /* __cplusplus && !LH_STANDALONE_TEST */

#endif /* VR_LIBREHAPTICS_H */
