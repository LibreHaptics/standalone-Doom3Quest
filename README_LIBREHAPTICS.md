# Doom3Quest + LibreHaptics (Doom 3 VR for Meta Quest)

Native **LibreHaptics (ABI v1.1 + LHFX v1.1)** integration for [Team-Beef-Studios/Doom3Quest](https://github.com/Team-Beef-Studios/Doom3Quest) (idTech 4 + OpenXR, `arm64-v8a`), streaming strict 64-byte `LH_EventPacket` frames directly to **LibreHaptics Player Lite** (`org.librehaptics.player.quest`) over non-blocking local UDP (`127.0.0.1:19800`) with `:loom_service` OOM protection (`BIND_AUTO_CREATE | BIND_IMPORTANT`).

Because the hooks operate natively inside the unified **`libd3es_game.so`** game library, full spatial haptics work automatically across:
- **Doom 3** (`base` — plus bundled official demo)
- **Doom 3: Resurrection of Evil (RoE)** (`d3xp` — Double-Barrel Shotgun, Grabber, Artifact)
- **Doom 3: The Lost Mission** (`d3le`)
- **Classic Doom** (`cdoom`), **Doom 2** (`Doom_II_for_Doom_3_unofficial`), and **The Failed Project / Phobos** (`tfphobos`)

---

## Architecture Highlights

- **Zero background threads & zero hot-path heap allocations:** All telemetry is synthesized synchronously on the main game thread with stack-allocated `LH_EventPacket` frames and monotonic rate limiters.
- **Non-blocking POSIX UDP (`O_NONBLOCK` / `MSG_DONTWAIT`):** Missing or restarting LibreHaptics Player Lite never stalls VR frame pacing or logs errors.
- **Pure TCS Unit Cylinder Projection:** idTech 4 3D world vectors (`+Z` up, `+X` forward at yaw 0, `+Y` left) are projected relative to real-time 6DoF HMD torso yaw onto the normalized unit torso cylinder `(ux, y, uz)` without Z flattening or lateral packet duplication.
- **Explicit EMS Modality Control (`ABI v1.1`):** Sharp combat hits, electrical/plasma impacts, firearms, melee impacts, and Grabber parries/launches explicitly set `LH_FLAG_PREFER_EMS`; explosions, screen shakes, falls, Mars vacuum/suffocation, background fire/acid, heartbeat, healing, armor, pickups, PDA, and UI cues explicitly set `LH_FLAG_SUPPRESS_EMS`.
- **Full Handedness & Dual-Wielding Support:** Detects exact firing hand (`vr_weaponHand`, `vr_dualWield`) and two-handed stabilisation (`weapon_stabilised`), emitting coordinated arm + shoulder + off-hand batches sharing a single `effect_hash`.
- **Backwards Compatibility Preserved:** Upstream `ExternalHapticsService` hooks remain intact.

---

## Installation on Meta Quest

### Option A — 1-Click via LibreHaptics Player Lite (Recommended)
1. Open **LibreHaptics Player Lite** on your Meta Quest and refresh the game catalog (`↻ GitHub`).
2. Select **Doom3Quest (Doom 3 VR)** and tap **Install**.
   *(If stock Doom3Quest from SideQuest is installed with a different signing key, uninstall it first — your retail `.pk4` files and saves in `/sdcard/Doom3Quest/` are preserved).*

### Option B — Manual Sideload (SideQuest / ADB)
1. Uninstall stock Doom3Quest if installed from SideQuest (your assets and saves in `/sdcard/Doom3Quest/` remain untouched).
2. Download `Doom3Quest-1.4.8.2-arm64.apk` from **GitHub Releases** (or build locally) and install via SideQuest or ADB:
   ```bash
   ./install_to_quest.sh
   ```
   *(Optional: pass `--sync-assets` to push retail `base/pak*.pk4` and `d3xp/pak*.pk4` from `~/.local/share/Steam/steamapps/common/Doom 3` or `$DOOM3_DIR` to `/sdcard/Doom3Quest/`.)*

### Running on Headset
1. Launch **LibreHaptics Player Lite** and connect your haptic vest/arms (TrueGear / bHaptics / OWO / DIY).
2. Launch **Doom3Quest** — it automatically binds `:loom_service` (OOM protection) and streams 64-byte `LH_EventPacket` frames to `127.0.0.1:19800`.

---

## idTech 4 Console Variables & Commands (`DoomConfig.cfg`)

| Cvar / Command | Default | Description |
|---|---|---|
| `lh_enable` | `"1"` | Enables / disables LibreHaptics UDP telemetry |
| `lh_host` | `"127.0.0.1"` | `UdpEventReceiver` target IP address |
| `lh_port` | `"19800"` | `UdpEventReceiver` target UDP port |
| `lh_intensity` | `"1.0"` | Global intensity multiplier (`0.0 .. 2.0`) |
| `lh_heartbeat` | `"1"` | Dynamic low-HP heartbeat (*lub-dub*, 72–126 BPM) when HP ≤ 30 |
| `lh_oxygen` | `"1"` | Low-oxygen warning pulses on Mars surface when air < 35% |
| `lh_footsteps` | `"0"` | Optional subtle footstep pulses on the feet zone (off by default) |
| `lh_chainsaw_idle` | `"0"` | Optional gentle chainsaw idle rumble (off by default) |
| `lh_debug` | `"0"` | Log outgoing packets and `hash=0x...` tags to console / `logcat` |
| `lh_status` | *(command)* | Prints socket state, endpoint, TX/error counts, active hand, 2H stabilisation, HP/Armor/Air |
| `lh_test <effect>` | *(command)* | Triggers a test pulse: `front`, `back`, `left`, `right`, `headshot`, `melee`, `plasma`, `fire`, `shock`, `armor`, `fall`, `explosion`, `shake`, `landing`, `footstep`, `fists`, `pistol`, `shotgun`, `doublebarrel`, `machinegun`, `chaingun`, `grenade`, `plasmagun`, `rocket`, `bfg`, `chainsaw`, `soulcube`, `grabber`, `artifact`, `flashlight`, `pda`, `heal`, `oxygen`, `heartbeat`, `teleport`, `death` |

---

## Custom `.lhfx` Overrides & Muting (`effect_hash`)

Every outgoing parametric `LH_EventPacket` stamps a deterministic 32-bit **FNV-1a (lowercase ASCII)** `effect_hash` at byte offset `0x3C`. Multi-packet batches (e.g., two-handed `Shotgun2x`, `RocketLauncher`, `BFGFire`, `ArtifactActivate`) share the same `effect_hash` so `UdpEventReceiver` deduplicates `.lhfx` overrides cleanly.

| Category | Effect Tags (`metadata.id`, case-insensitive) |
|---|---|
| **Directional 3D Damage** | `DamageBullet`, `DamageArmor`, `DamageMelee`, `DamagePlasma`, `DamageFire`, `DamageShock`, `DamageExplosion`, `DamageFall`, `DamageSuffocate`, `DamageBurn`, `DamageCrush`, `PlayerDeath` |
| **Weapons (Doom 3 + RoE)** | `FistsHit`, `FistsSwing`, `Flashlight` *(canonical `0xE7060113`)*, `FlashlightMelee`, `FlashlightSwing`, `Pistol`, `Shotgun`, `Shotgun2x` *(`0x850757E7`)*, `MachineGun`, `ChaingunSpin`, `Chaingun`, `HandGrenadePin`, `HandGrenadeThrow`, `PlasmaGun`, `RocketLauncher`, `BFGCharge`, `BFGFire`, `ChainsawIdle`, `ChainsawFire`, `ChainsawHit`, `SoulCubeReady`, `SoulCubeFire`, `SoulCubeReturn`, `GrabberHold`, `GrabberCatch`, `GrabberLaunch`, `ArtifactActivate`, `WeaponReload`, `WeaponReloadFinish`, `WeaponSwitch`, `StabiliseLock` |
| **Environment & Physics** | `Explosion3D`, `ScreenShake`, `Landing`, `Teleport`, `Footstep` |
| **Vitals & UAC Interface** | `HeartbeatLub`, `HeartbeatDub`, `LowOxygen`, `HealStation`, `PickupHealth`, `PickupArmor`, `PickupAmmo`, `PickupWeapon`, `PdaOpen`, `PdaClose`, `PdaTouch`, `PdaAlarm` |

- **Zero setup required:** Without custom `.lhfx` assets installed, Player Lite renders all built-in procedural synthesis automatically.
- **Inherit 3D hit coordinates:** Set `spatial.default_position: null` with `spatial.mode: "tcs_point"` in your `.lhfx` asset to inherit live 3D impact coordinates from Doom 3.
- **Mute any effect:** Provide a matching `.lhfx` asset with all layers disabled (`"enabled": false`) or muted (`"is_muted": true`).
- **Inspect live tags:** Enable `lh_debug 1` in the console to print each emitted tag and `hash=0x...` to `logcat`.

---

## Building & Tests

```bash
./build_doom3quest_lh.sh          # runs C++17 unit + UDP loopback tests & builds signed Release APK
./build_doom3quest_lh.sh Debug    # builds Debug variant
```

Release signing:
- Place a gitignored `keystore.properties` (`storeFile`, `storePassword`, `keyAlias`, `keyPassword`) at the repository root, or pass `-Pkey.store=... -Pkey.store.password=... -Pkey.alias=... -Pkey.alias.password=...` after `Release`.
- If omitted, release builds fall back to the local debug signing config so the APK remains installable and passes `apksigner verify`.

Output APK:
- `Doom3Quest-1.4.8.2-arm64.apk` (staged at repo root for Release builds)
- `app/build/outputs/apk/release/app-release.apk`
