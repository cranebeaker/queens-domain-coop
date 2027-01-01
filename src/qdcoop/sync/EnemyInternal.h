// QD Coop — enemy sync internals shared by the Enemy*.cpp files (not a public header; see EnemySync.h for the
// ownership model). Everything lives in qd::sync::enemy. Game thread only.
//
// Include order: SDK headers FIRST (see GameQueries.cpp for why).
#pragma once
#include "SDK/Engine_classes.hpp"
#include "SDK/Engine_parameters.hpp"
#include "SDK/GameplayTags_structs.hpp"
#include "SDK/GameplayTags_classes.hpp"
#include "SDK/GameplayTags_parameters.hpp"
#include "SDK/FBAttributes_structs.hpp"
#include "SDK/FBAttributes_classes.hpp"
#include "SDK/FBAttributes_parameters.hpp"
#include "SDK/QueensDomain_classes.hpp"
#include "SDK/QueensDomain_parameters.hpp"
#include "SDK/EnemyData_classes.hpp"
#include "SDK/EnemyBase_classes.hpp"
#include "SDK/EnemyBase_parameters.hpp"
#include "SDK/EnemySpawner_classes.hpp"
#include "SDK/EnemySpawner_parameters.hpp"
#include "SDK/FS_PlayerChar_classes.hpp"
#include "SDK/FS_PlayerChar_parameters.hpp"
#include "SDK/EnemyHealthBar_base_classes.hpp"

#include "qdcoop/sync/EnemySync.h"
#include "qdcoop/sync/BossSync.h"

#include "qdcoop/core/Config.h"
#include "qdcoop/core/Core.h"
#include "qdcoop/core/Hooks.h"
#include "qdcoop/core/Log.h"
#include "qdcoop/core/Unreal.h"
#include "qdcoop/core/Util.h"
#include "qdcoop/sync/Coop.h"
#include "qdcoop/sync/GameQueries.h"
#include "qdcoop/sync/Party.h"
#include "qdcoop/sync/PlayerSync.h"
#include "qdcoop/sync/Reflection.h"
#include "qdcoop/sync/SnapBuffer.h"
#include "qdcoop/sync/SyncMath.h"
#include "qdcoop/ui/I18n.h"
#include "qdcoop/ui/Overlay.h"


#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <random>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace qd::sync::enemy {

constexpr const char* kTag = "enemysync";

// ---- classes (resolved lazily with ue::FindClass; BP classes may load late)
constexpr const char* kEnemyBaseClass = "/Game/Enemies/EnemyBase.EnemyBase_C";
constexpr const char* kSpawnerClass   = "/Game/Enemies/EnemySpawner.EnemySpawner_C";

// ---- hooked functions (full UFunction paths)
// the GetTargetPlayer / GetDistanceToPlayerForAI rewrite hooks are gone — under ownership the simulating machine's
// player 0 IS the target, nothing needs rewriting (and nothing is logged from there either).
constexpr const char* kFnStartAttackState = "/Script/QueensDomain.FS_EnemyCharacterBase:BP_StartAttackState";
// Ordinary enemies start their attacks here (TickBehaviour), not through BP_StartAttackState.
constexpr const char* kFnAttemptAttack    = "/Game/Enemies/EnemyBase.EnemyBase_C:AttemptAttack";
constexpr const char* kFnTryApplyDamage   = "/Game/Enemies/EnemyBase.EnemyBase_C:TryApplyDamage";
constexpr const char* kFnManagedDied      = "/Game/Enemies/EnemySpawner.EnemySpawner_C:ManagedEnemyDied";
constexpr const char* kFnBossBarOn        = "/Game/Player/FS_PlayerChar.FS_PlayerChar_C:ActivateBossHPBar";
constexpr const char* kFnLocalPlayerDamage = "/Game/Player/FS_PlayerChar.FS_PlayerChar_C:TryApplyDamage";
constexpr const char* kFnBossBarOff       = "/Game/Player/FS_PlayerChar.FS_PlayerChar_C:DeactivateBossHPBar";
// Trap mode (EnemyBase.InTrapMode): skeletons lying in pieces, the Grave Guardian kneeling at its shrine. Only the
// machine whose copy rises calls ActivateTrap, so the rise is shared (EnemyEvent Woke + EnemyState flag bit4).
constexpr const char* kFnActivateTrap     = "/Game/Enemies/EnemyBase.EnemyBase_C:ActivateTrap";
constexpr const char* kFnActivateEnemyAI  = "/Game/Enemies/EnemyBase.EnemyBase_C:ActivateEnemyAI";
constexpr const char* kFnEnterTrapMode    = "/Game/Enemies/EnemyBase.EnemyBase_C:EnterTrapMode";
// EnemyBase's chase: CreateMoveToProxyObject(TargetActor = GetChaseTarget()), and GetChaseTarget just returns the
// TargetPlayer variable (always the local player). Its result is an OUT parameter, which a post hook cannot change,
// so while it runs for a boss that fights a remote player, TargetPlayer holds that player's stand-in (the body
// reads nothing else) and is put back right after.
constexpr const char* kFnGetChaseTarget   = "/Game/Enemies/EnemyBase.EnemyBase_C:GetChaseTarget";
// EnemyBase copies its native line-of-sight component (traced to the local player) into HasPlayerlos /
// bPlayerIsSeen / SeenPlayerRange here, and CheckLOSFlagsForAttack only lets an attack start with HasPlayerlos.
constexpr const char* kFnUpdateCanSeePlayer = "/Game/Enemies/EnemyBase.EnemyBase_C:UpdateCanSeePlayer";
// Edges the game raises itself: StartStagger (runs Stagger, then reads bIsStaggered) and Aggrod / UnAggrod. The owner
// reports them at once instead of at its next snapshot poll; the poll stays as the backstop.
constexpr const char* kFnStartStagger     = "/Game/Enemies/EnemyBase.EnemyBase_C:StartStagger";
constexpr const char* kFnAggrod           = "/Game/Enemies/EnemyBase.EnemyBase_C:Aggrod";
constexpr const char* kFnUnAggrod         = "/Game/Enemies/EnemyBase.EnemyBase_C:UnAggrod";
// BP attack functions that play their own montage and drive their own hitboxes from montage callbacks. Replaying the
// generic attack montage (PlayAttack) on a follower shows the swing but deals no damage, so the owner sends
// CustomAttack(index) and followers run the same function on their copy. Index = position in this table (wire value).
struct CustomAttackFn { const char* path; const char* name; };
constexpr CustomAttackFn kCustomAttacks[] = {
    {"/Game/Enemies/Boner_00/Skeletons24/ShrineBoss/Boner_Shrineboss_BP.Boner_Shrineboss_BP_C:DoNormalAttack", "DoNormalAttack"},
    {"/Game/Enemies/Boner_00/Skeletons24/ShrineBoss/Boner_Shrineboss_BP.Boner_Shrineboss_BP_C:DoBigAttack", "DoBigAttack"},
};
constexpr int kCustomAttackCount = static_cast<int>(sizeof(kCustomAttacks) / sizeof(kCustomAttacks[0]));
// enemies the player talks to / interacts with to start the encounter (tools/enemy_scan.py, flag INTERACT).
constexpr const char* kInteractFns[] = {
    "/Game/Enemies/Boner_00/Skeletons24/Black/Mage/Boner_Black_Mage_BP.Boner_Black_Mage_BP_C:Interact",
    "/Game/Enemies/Boner_00/Skeletons24/ShrineBoss/Boner_Shrineboss_BP.Boner_Shrineboss_BP_C:Interact",
    "/Game/Enemies/Boner_00/Skeletons24/Standard/LostLibrarian_BP.LostLibrarian_BP_C:Interact",
    "/Game/Enemies/FishWifeEvil/FishWifeEvil_BP.FishWifeEvil_BP_C:Interact",
    "/Game/Enemies/Golem/Golem_WhiteTree_BP.Golem_WhiteTree_BP_C:Interact",
    "/Game/Enemies/JosamiKnight_00/JosamiKnight_Base.JosamiKnight_Base_C:Interact",
    "/Game/Enemies/JosamiLord/BloodSisters/JosamiBloodLord_Gun_BP.JosamiBloodLord_Gun_BP_C:Interact",
    "/Game/Enemies/JosamiLord/BloodSisters/JosamiBloodLord_Sword_BP.JosamiBloodLord_Sword_BP_C:Interact",
    "/Game/Enemies/JosamiLord/JosamiLord_BP.JosamiLord_BP_C:Interact",
    "/Game/Enemies/LargeRobot/LargeRobot_Rusty_BP.LargeRobot_Rusty_BP_C:Interact",
    "/Game/Enemies/MechaKnight/MechaKnight_DualAxe_Mossy_BP.MechaKnight_DualAxe_Mossy_BP_C:Interact",
    "/Game/Enemies/MechaKnight/MechaKnight_MausLance.MechaKnight_MausLance_C:Interact",
    "/Game/Enemies/Necronomicon/Necronomicon_BP.Necronomicon_BP_C:Interact",
    "/Game/Enemies/Orbiter_00/Orbiter_BP.Orbiter_BP_C:Interact",
    "/Game/Enemies/Queen/Queen_BP.Queen_BP_C:Interact",
    "/Game/Enemies/RoyalDuo/Fated_Wheeler_Miniboss_BP.Fated_Wheeler_Miniboss_BP_C:Interact",
    "/Game/Enemies/Sipeha/Sipeha_BP.Sipeha_BP_C:Interact",
    "/Game/Enemies/WhaleKing/WhaleKing_SG/Whaleking_SZ_BP.Whaleking_SZ_BP_C:Interact",
    "/Game/Enemies/WhaleKing/Whaleking_Boss_BP.Whaleking_Boss_BP_C:Interact",
};
constexpr const char* kFnBossLeftArena = "/Game/Enemies/WhaleKing/WhaleKing_SG/Whaleking_SZ_BP.Whaleking_SZ_BP_C:PlayerLeftArena";
constexpr const char* kFnSpawnerTeleported = "/Game/Enemies/EnemySpawner.EnemySpawner_C:PlayerTeleported";
constexpr const char* kSpawnerBlocked[] = {
    "/Game/Enemies/EnemySpawner.EnemySpawner_C:Respawn",
    "/Game/Enemies/EnemySpawner.EnemySpawner_C:RespawnEnemy",
    "/Game/Enemies/EnemySpawner.EnemySpawner_C:StartRespawnTimer",
    "/Game/Enemies/EnemySpawner.EnemySpawner_C:PlayerRested",
    "/Game/Enemies/EnemySpawner.EnemySpawner_C:Reset",
    "/Game/Enemies/EnemySpawner.EnemySpawner_C:Force Respawn",
};

// ---- tuning
// an enemy whose state changed since it was last sent goes out at 20 Hz; one that did not (standing, lying in
// trap mode, a dead spawner on the host) only every 0.5 s. Most enemies near a player are idle, so this cuts the
// enemy traffic by well over half while the ones that matter update twice as often as before (was a flat 10 Hz).
constexpr float  kStateInterval    = 0.05f;     // simulator snapshot tick, 20 Hz
// Measured in the starting area: ~126 entries within 60 m of the players, almost all idle. A flat 10 Hz would
// be ~45 KB/s; idle at 2 Hz still was 9.1 KB/s. Idle live enemies now go once a second, dead / unspawned spawner
// entries (host only) every 4 s; anything that changes is still sent on the next 20 Hz tick.
constexpr double kIdleStateInterval = 1.0;      // unchanged live enemies: 1 Hz (the "owner silent" limits are 3 s)
constexpr double kDeadStateInterval = 4.0;      // unchanged dead / unspawned entries
// Second measurement: with idle enemies throttled the host still sent 8.5 KB/s — ~9 enemies that wander or turn all
// the time (not fighting anyone) were "changed" on every tick. An enemy that only moved / turned and is not engaged
// goes at 5 Hz; followers stretch their interpolation delay for it (FollowDelay). Engaged enemies and any change of
// HP / flags / state / target still go on the next 20 Hz tick.
constexpr double kWanderStateInterval = 0.2;
constexpr double kGapAnchorSec     = 0.45;      // follower: a snapshot after a longer gap gets an anchor (see AcceptStates)
constexpr float  kRebuildInterval  = 0.5f;      // id map rebuild
constexpr float  kIdleRebuildInterval = 3.0f;   // ... while not in a session (solo play pays almost nothing)
constexpr float  kOwnerEvalInterval = 0.5f;     // host: ownership evaluation
constexpr float  kStatsInterval    = 0.25f;
constexpr float  kRelevantRange    = 6000.0f;   // cm: enemies within 60 m of any player are synced / evaluated
constexpr double kHitAggroSec      = 6.0;       // rule 1: the last hitter within this window owns the enemy
constexpr double kOwnerSwitchSec   = 6.0;       // rule 4: min. time between two owner changes (not for hits)
constexpr double kHostThereGraceSec = 4.0;       // host-run enemies: the host counts as there this long after it was seen (see hostThereAt)
// Measured in a play test (662 changes, up to 19 per enemy): proximity hand-over needs a clear winner.
constexpr float  kNearAssignRange  = 3000.0f;   // cm: "nearest" only hands an enemy to a player within 30 m of it
constexpr float  kNearMarginCm     = 800.0f;    // ... who is at least 8 m closer than the current owner
constexpr float  kNearMarginRatio  = 0.7f;      // ... and at most 70 % of the current owner's distance
constexpr double kHitSwitchMinSec  = 3.0;       // hits: floor between two changes
// 1.6.5: a player who has not hit their enemy for this long no longer keeps it from a teammate who is hitting it
// (was kHitAggroSec, 6 s: the enemy kept chasing the first player while the second one hit it)
constexpr double kOwnerFightHitSec = 3.0;
// Balance: an enemy only fights the machine that runs it, and every enemy starts on the host, so with two players side
// by side the "clearly closer" rule above never fired and the host took every enemy of a group while the client was
// left alone. An ordinary enemy that is not fighting yet (or only just started) now goes to the player with the fewest
// enemies on them among the players about as close as the nearest one.
constexpr float  kBalanceBandCm    = 700.0f;    // cm: players within this of the nearest player's distance count as near
// Only the enemies that matter to the players are shared out: those fighting someone and those within this of a
// player. Counting everything within 30 m handed the client the far, idle ones while every enemy actually attacking
// stayed on the host (test: B owned three enemies 11 to 28 m away and took no hits). A fighting enemy may move as long
// as the player it fights has not hit it lately (kHitAggroSec): someone fighting back keeps their enemy.
constexpr float  kBalanceNearCm    = 1500.0f;
constexpr int    kBalanceMinGap    = 2;         // move only when the owner has at least this many more enemies
// A player who just arrived (teleport, fast travel, load) has no copies of the enemies around them yet: their machine
// cannot run one handed to it (test: given 1 s after B arrived, taken back as silent 3 s later, the rest respawned
// late on B and never attacked). Balance only hands enemies to a player who has been in one place this long.
constexpr double kBalanceSettleSec = 6.0;
constexpr float  kArriveJumpCm     = 1500.0f;   // a move this large between two looks is an arrival, not a walk
// bosses / elites keep private Blueprint state per copy (phase counters, intro flags). Every hand-over risks a
// repeated phase change, so they change owner rarely: a hit moves them at most every 12 s, proximity never while the
// owner is alive and near.
constexpr double kBossHitSwitchSec = 12.0;
// 1.0.4: in two-player fights a boss still changed owner every ~25 s (each player's hits pulled it over), and every
// change restarts its AI on another machine: skill cooldowns, timers and phase logic never ran to the end, so bosses
// mostly did basic attacks and skipped phase changes. Once a boss / elite is fighting, it now stays with the machine
// that runs it until that player dies, leaves or moves out of the arena.
// 1.0.5: a hit only pulls an enemy away from an owner who is not fighting it (not engaged, far away, or no hit of
// their own within kHitAggroSec). Before, every hit (and every tick of a damage-over-time effect) moved the enemy to
// the hitter, so two players attacking one enemy passed it back and forth and its AI kept restarting.
constexpr float  kOwnerFightRange  = 2500.0f;   // cm: beyond this the owner is not considered to be fighting it
// 1.0.6: 45 m was the size of the test arena. The main Whaleking's arena is far larger, players there were often more
// than 45 m from the boss, the lock was dropped and the boss changed machine ten times in 90 s.
constexpr float  kBossLockRange    = 9000.0f;
constexpr double kBossLockIdleSec  = 8.0;       // a lock holder with no hit of their own this long hands it to the hitter
constexpr double kRiseWatchSec     = 5.0;       // a dormant enemy is watched this long after ActivateTrap for its rise
// 1.0.6 boss targets. A locked boss runs on one machine, and there the game's "target player" is always that
// machine's player, so bosses only ever fought their owner. The owner now picks the target among all players near
// the boss by threat (damage dealt, fading with a 12 s half-life) and hands the game that player's avatar.
constexpr double kThreatHalfLife   = 12.0;
constexpr double kTargetMinSec     = 3.0;       // a target is kept at least this long (1.6.5: was 8 s)
constexpr float  kTargetSwitchRatio = 1.35f;    // ... and only lost to someone with 35 % more threat
constexpr double kTargetIdleSec    = 14.0;      // nobody dealt damage this long -> the nearest player
constexpr const char* kFnGetTargetPlayer = "/Script/QueensDomain.FS_EnemyCharacterBase:GetTargetPlayer";
constexpr double kBossInteractSec  = 30.0;      // a talk-to-start boss goes to the player who talked to it (this long)
constexpr double kInteractNoticeSec = 8.0;      // at most one Interacted notice per enemy per 8 s
constexpr double kOwnerStaleSec    = 3.0;       // host: an owner silent this long loses the enemy ("失联")
constexpr double kStaleExcludeSec  = 10.0;      // ... and is not picked as "nearest" for it again for this long
constexpr double kOwnerGraceSec    = 1.0;       // a Died from the previous owner is still accepted this long
constexpr double kAlignFreshSec    = 1.3;       // takeover: align to the last snapshot only if it is this fresh (idle = 2 Hz)
constexpr double kHitNotifySec     = 0.5;       // client simulator: at most one HitNotifyOnly per enemy per 0.5 s
constexpr double kInterpDelay      = 0.075;     // render enemies 75 ms in the past (1.5 snapshot intervals at 20 Hz)
constexpr size_t kSnapMax          = 16;
constexpr double kOwnerSilentSec   = 3.0;       // follower: no snapshot for this long -> stop driving the enemy
constexpr double kRemoteStaleSec   = 3.0;
constexpr float  kFeetToCenter     = 90.0f;     // remote poses are feet; compare against capsule centres
constexpr float  kMaxDamage        = 5000.0f;
constexpr size_t kMaxTags          = 32;
constexpr float  kShieldHp         = 1.0e9f;
constexpr double kDeadGraceSec     = 1.0;       // owner says dead without a Died event yet -> wait, then Kill(NoRewards)
constexpr double kAliveConfirmSec  = 1.0;       // owner must report "alive" this long before a client Force Respawns
constexpr double kRespawnRetrySec  = 2.5;
constexpr double kNativeSpawnWaitSec = 2.0;     // client: the spawner's own attempt gets this long before we force it
                                                // (tests: with the window open it still produced nothing in 11 s)
constexpr double kDupCleanSec      = 30.0;      // client: a second copy appearing this soon after a force is removed
constexpr double kKillRetrySec     = 2.0;
constexpr double kSpawnerAllowSec  = 6.0;       // our own Force Respawn may chain into Respawn/RespawnEnemy/timers
constexpr double kEntryStaleSec    = 5.0;
constexpr double kMaxHpRefreshSec  = 1.0;
constexpr double kAttackDedupSec   = 0.25;
// AttackStart arg bit: the owner's attack came through AttemptAttack, so a follower replays it the same way
constexpr int32_t kAttackViaAttempt = 0x40000000;
constexpr int    kActorBufferCap   = 16384;     // GetAllActorsOfClass output buffer (never reallocated by the engine)
constexpr size_t kInboxMax         = 4096;
constexpr double kBarWatchSec      = 3.5;       // health bars are checked this long after a death we learn of

enum Tier : uint8_t { kNormal = 0, kElite = 1, kBoss = 2 };

inline bool Valid(const SDK::UObject* o) { return o && ue::IsValid(o); }

inline unsigned ShortId(uint64_t id) { return static_cast<unsigned>(id & 0xFFFF); }

// ------------------------------------------------------------------ state

// The owner's snapshots of one enemy, newest last.
using SnapBuf = SnapBuffer<net::EnemyState, kSnapMax>;

struct Entry {
    uint64_t id = 0;
    SDK::AEnemySpawner_C* spawner = nullptr;
    SDK::AEnemyBase_C*    enemy = nullptr;
    bool seenSpawner = false, seenEnemy = false;   // rebuild bookkeeping
    // ---- simulator side (this machine owns the enemy)
    bool        relevant = false;                  // inside 60 m of some player at the last state tick (owned only)
    const void* diedSentFor = nullptr;             // Died already sent (or never to be sent) for this enemy instance
    bool        prevStaggered = false;
    bool        bossBar = false;                   // ActivateBossHPBar seen for this enemy
    float       maxHp = 0;                         // local GetMaxHP cache
    double      maxHpAt = -100;
    double      lastAttackAt = -100;
    int32_t     lastAttackIdx = -1;
    double      attemptAt = -100;   // owner: last AttemptAttack (its BP_StartAttackState, if any, is not sent again)
    double      lastNotifyAt = -100;               // client simulator: last HitNotifyOnly sent
    // ---- host: ownership inputs
    uint8_t lastHitSlot = 0xFF;
    double  lastHitAt = -100;
    double  hitAt[net::kMaxPlayers] = {-100, -100, -100, -100};   // host: last hit per slot (1.0.5)
    double  resetBlockLogAt = -100;                // last "reset to dormant not run" log line (1.0.6)
    double  respawnSkipLogAt = -100;               // client: last "out of range" log line (1.0.5)
    double  missingSince = -1, missingSeenAt = -100;   // client: how long our copy has been missing (1.0.5)
    double  forcedAt = -100;                       // client: last Force Respawn of this spawner (1.0.5)
    bool    savedAiDisabled = false;               // bIsAIDisabled of the copy when we started following it (1.0.5)
    uint8_t bossLockSlot = 0xFF;                   // host: the fighting boss stays with this slot (1.0.4)
    uint64_t pairLeader = 0;                       // host: the paired boss this one follows (0 = none) (1.0.6)
    float   threat[net::kMaxPlayers] = {0, 0, 0, 0};   // owner: damage dealt per slot, fading (1.0.6)
    double  threatAt = -100;                       // owner: last fade / last damage
    double  threatHitAt = -100;
    uint8_t targetSlot = 0xFF;                     // owner: who the boss fights (0xFF = not chosen yet)
    uint8_t followTarget = 0xFF;                   // follower: who the owner's copy is attacking (1.0.6)
    bool    hostRun = false;                       // host: bosses and dormant-type enemies stay on the host (1.0.6)
    double  hostThereAt = 0;                       // host: last time the host's player was within boss range of it
    double  targetSince = -100;
    uint8_t interactSlot = 0xFF;                   // host: who talked to it last
    double  interactAt = -100;
    uint8_t excludeSlot = 0xFF;                    // owner that went silent: not "nearest" again until excludeUntil
    double  excludeUntil = 0;
    // ---- follower side (another machine owns the enemy)
    SnapBuf snaps;                                 // from the current owner only
    double seenAt = -100;                          // last accepted snapshot
    double ownerAliveSince = -1;
    double ownerDeadSince = -1;
    bool   controlled = false;
    SDK::AEnemyBase_C* controlledEnemy = nullptr;
    SDK::EMovementMode savedMoveMode = SDK::EMovementMode::MOVE_Walking;
    // this enemy instance was seen with a movement mode of its own (walking, falling, flying...) while we did not hold
    // it. An enemy never seen so is one that does not move: the laser flower (Looker) hangs with MOVE_None.
    const SDK::AEnemyBase_C* mobileFor = nullptr;
    double nextReconcileAt = 0;
    double clientMaxAt = -100;
    // ---- trap mode / custom attacks (every machine)
    const void* wokenFor = nullptr;                // this enemy instance has left trap mode here (ActivateTrap ran)
    bool        customAttacks = false;             // uses kCustomAttacks: the generic AttackStart is not sent for it
    const void* customCheckedFor = nullptr;        // instance customAttacks was computed for
    double      interactSentAt = -100;
    int16_t     stateSet = -1, subSet = -1;        // last state index / sub-state (phase) we pushed onto our copy
    // ---- montage mirror
    net::EnemyState sentState;                     // owner: the state we sent last (idle throttling)
    bool        sentHave = false;
    double      sentAt = -100;
    double      followDelay = kInterpDelay;        // follower: current interpolation delay for this enemy
    const void* lastMontage = nullptr;             // owner: montage reported last (UAnimMontage*, identity only)
    double      lastMontageAt = -100;              // owner: when lastMontage was sent (periodic resend for dead bosses)
    const void* mirroredDeadMontage = nullptr;     // follower: looping defeated montage we started (so "" stops only it)
};

// Ownership of one enemy id. Kept outside Entry so it survives world changes and entry pruning (a snapshot from the
// owner must never be rejected just because the local entry was rebuilt). Missing = owned by the host.
struct OwnerRec {
    uint8_t slot = 0;
    uint8_t prev = 0;
    double  changedAt = -100;
};

struct Cand {
    uint8_t      slot = 0;
    SDK::FVector pos;
    bool         alive = true;
};

struct SeqTrack {
    bool     has = false;
    uint16_t last = 0;
};

struct DataInfo {
    float   orig = 0;       // EnemyData.HP before we touched it
    uint8_t tier = kNormal;
};

struct DamageTemplate {
    SDK::FFB_DamageAttributeSet set;      // engine-owned containers, kept for the whole process (bounded cache)
    std::vector<SDK::FName>     dataNames;  // same order as the request's dataTags
};

struct ShieldFrame {
    const SDK::UObject* enemy = nullptr;
    bool  active = false;
    float savedHp = 0;
};

struct Classes {
    SDK::UClass* enemyBase = nullptr;
    SDK::UClass* spawner = nullptr;
};

// ActivateTrap / ActivateEnemyAI: the enemy's state when the call began (pre hook), matched by the post hook.
struct TrapCall {
    const SDK::UObject* enemy = nullptr;
    bool trap = false, aiOff = false;
};

// A remote Woke waiting for the encounter start that may raise the enemy by itself (see QueueRemoteWake).
struct PendingWake {
    uint64_t id = 0;
    const SDK::UObject* enemy = nullptr;
    bool damaged = false;
    double due = 0, giveUp = 0;
};

// A dormant enemy watched after ActivateTrap for its rise (see RiseWatchTick).
struct RiseWatch {
    uint64_t id = 0;
    const SDK::UObject* enemy = nullptr;
    const void* montage = nullptr;
    bool   trap = false, aiOff = false, damaged = false;
    double until = 0;
};

// GetChaseTarget of a boss fighting a remote player: TargetPlayer swapped for the call (see OnGetChaseTargetPre).
struct ChaseSwap {
    SDK::AEnemyBase_C* enemy = nullptr;
    SDK::AFS_PlayerChar_C* saved = nullptr;
};

// Rebuild: the path-hash id of a placed enemy, kept while the same actor is seen (PathName costs a string per actor).
struct PathId {
    int32_t    index = -1;   // UObject index: a new actor at a freed address is not taken for the old one
    SDK::FName name;
    uint64_t   id = 0;
};

// Fn(): (class, function name) -> UFunction. The name is keyed by its address: callers pass string literals.
struct FnKey {
    const void* cls;
    const char* name;
    bool operator==(const FnKey& o) const { return cls == o.cls && name == o.name; }
};
struct FnKeyHash {
    size_t operator()(const FnKey& k) const {
        return std::hash<const void*>()(k.cls) ^ (std::hash<const void*>()(k.name) * 0x9E3779B97F4A7C15ull);
    }
};

// Why an owned enemy's state differs from the one it sent last (StateChange).
enum class Change : uint8_t { None, Flags, Hp, Yaw, Pos };

using RawHandler = void (*)(uint8_t fromSlot, const uint8_t* data, size_t size);
struct Deferred {
    RawHandler           fn = nullptr;
    uint8_t              from = 0;
    std::vector<uint8_t> bytes;
};

struct OwnerChange {
    uint64_t    id;
    uint8_t     slot;
    const char* reason;
    bool        align;
};

struct State {
    bool inited = false;
    gamethread::TickerId ticker = 0;
    std::vector<hooks::HookId> hookIds;

    SDK::UWorld* world = nullptr;
    bool    active = false;   // coop::InSession()
    bool    wakingLocal = false;       // inside our own ActivateTrap call (don't echo a Woke)
    bool    callingBossBar = false;    // inside our own boss bar call (follower showing the owner's bar)
    int     remoteTargets = 0;         // target stand-ins alive: the target hooks do nothing while it is 0 (1.0.6)
    SDK::ACharacter* proxy[net::kMaxPlayers] = {};   // invisible stand-in character per remote player (1.0.6)
    bool    nativeTargetHooks = false;
    int     customDepth = 0;           // nesting of kCustomAttacks calls (only the outermost is sent)
    bool    replayingCustom = false;   // inside a follower replay of a custom attack
    bool    isHost = true;
    uint8_t localSlot = 0;
    Classes cls;

    std::unordered_map<uint64_t, Entry>          entries;
    std::unordered_map<uint64_t, OwnerRec>       owners;   // session-scoped; survives world changes
    std::unordered_map<const void*, uint64_t>    byEnemy;
    std::unordered_map<const void*, uint64_t>    spawnerIds;
    std::unordered_map<uint64_t, const void*>    idOwner;   // id -> spawner (duplicate GUID detection)
    std::unordered_map<const void*, double>      spawnerAllowUntil;
    std::unordered_map<SDK::UEnemyData_C*, DataInfo> datas;   // NOT cleared on world change (assets outlive worlds)
    std::unordered_map<std::string, std::unique_ptr<DamageTemplate>> damageCache;   // process-wide (engine-owned sets)
    std::vector<ShieldFrame> shield;
    std::vector<Cand>        cands;
    std::array<SeqTrack, net::kMaxPlayers>    seqs{};      // EnemyStates seq per sending owner

    // ---- world-scoped: ResetWorld() clears these (the old world's actors, classes and functions go with it)
    std::unordered_map<const void*, uint64_t>    aliases;   // copied boss adds -> the owner's id (EnemySyncAlias)
    std::unordered_map<const void*, PathId>      pathIds;   // placed enemies -> their path-hash id (Rebuild)
    std::unordered_map<const void*, uint8_t>     classTier;
    std::unordered_map<FnKey, SDK::UFunction*, FnKeyHash> fnCache;
    std::unordered_map<const void*, bool>        whaleClass;    // IsWhaleking per class
    std::unordered_map<const void*, refl::BoolBit> inArenaFlag; // KeepInArenaFlag per class
    std::unordered_map<const void*, bool>        keepsLocal;    // KeepsLocalPlayer per script function
    std::unordered_map<const void*, int>         reactivateLogged;   // SkipFollowedReactivate log lines per enemy
    std::vector<TrapCall>    trapCalls, aiCalls;   // ActivateTrap / ActivateEnemyAI calls running now (nested: a stack)
    std::vector<RiseWatch>   riseWatch;
    std::vector<PendingWake> pendingWakes;
    const SDK::UObject*      trapModeSkipped = nullptr;   // EnterTrapMode pre skipped this call (post: nothing to do)
    ChaseSwap                chaseSwap;                   // GetChaseTarget calls nothing, so calls never nest
    // Every enemy whose health bar is on the screen, whoever turned it on (the game or a remote event), with when it
    // was first seen dead. The game takes a bar down at the end of the death it plays itself; an enemy killed another
    // way (by a teammate's hit landing at the same moment, a remote Died) could keep its bar forever (TickBars).
    std::map<SDK::AEnemyBase_C*, double> barsOn;
    std::map<const void*, double> barDeadSince;           // small health bar -> when its enemy was first seen dead
    double   barWatchUntil = 0;                           // TickEnemyBars runs until then (a death we learnt of)
    double   barsNextAt = 0, enemyBarsNextAt = 0;
    bool     whalekingHere = false;                       // a Whaleking / King of Stone is registered (Rebuild)

    // ---- players (balance): when each player last arrived somewhere
    double       settledSince[net::kMaxPlayers] = {0, 0, 0, 0};
    SDK::FVector lastCandPos[net::kMaxPlayers];
    bool         hasCandPos[net::kMaxPlayers] = {false, false, false, false};

    std::vector<SDK::AActor*> scratchSpawners, scratchEnemies;   // Rebuild's actor lists, reused
    double   bossResetLogAt = 0;   // LogBossResetKept rate limit
    bool     sendNow = false;      // an owned enemy's engagement changed: the next tick sends states at once
    std::vector<Deferred>    inbox;                        // messages that arrived while a hook callback was running
    std::vector<uint8_t>     pendingOwnerSync;             // host: newcomers that still need the owner table
    std::vector<const void*> hostSpawnerResets;            // host: spawners that ran PlayerRested / Reset

    float    rebuildAccum = kRebuildInterval, stateAccum = 0, ownerAccum = 0, statsAccum = 0;
    uint16_t seq = 0;
    int      lastPlayerCount = 0;
    bool     resendHpScale = false;
    bool     rescalePending = false;   // client: a new HpScale arrived
    net::MsgHpScale hpScale;
    int      simulated = 0;
    int      followed = 0;
    int      controlledCount = 0;
    bool     scaleVerified = false;
    int      blockedLogs = 0;
    bool     applyingRemote = false;
    std::unique_ptr<SDK::Params::EnemyBase_C_TryApplyDamage> tadParams;   // reused: AppliedDamage keeps its engine allocation
    double   startTime = 0;
    int      hookDepth = 0;   // >0 while one of our hook callbacks / message handlers runs (see HookScope)
};

inline State& S() {
    static State s;
    return s;
}

// Any ProcessEvent made inside a hook callback can run gamethread::Pump() and with it our ticker (and coop's, which
// dispatches network messages), which rebuild the maps the callback may be holding iterators into. Hook callbacks and
// message handlers open a HookScope; Tick() skips a frame while one is open (the next frame catches up) and handlers
// that arrive inside one are queued in S().inbox.
struct HookScope {
    HookScope() { ++S().hookDepth; }
    ~HookScope() { --S().hookDepth; }
    HookScope(const HookScope&) = delete;
    HookScope& operator=(const HookScope&) = delete;
};

// Hook registration: every callback runs inside a HookScope.
inline hooks::HookId Pre(const char* path, hooks::PreCallback fn) {
    return hooks::AddPre(path, [fn = std::move(fn)](hooks::CallInfo& ci) {
        HookScope scope;
        return fn(ci);
    });
}
inline hooks::HookId Post(const char* path, hooks::PostCallback fn) {
    return hooks::AddPost(path, [fn = std::move(fn)](hooks::CallInfo& ci) {
        HookScope scope;
        fn(ci);
    });
}
// The engine-function hooks run for every script call of those functions: nothing to do (and no scope) while no
// target stand-in exists.
inline bool NativePost(const char* path, hooks::NativePostCallback fn) {
    return hooks::AddNativePost(path, [fn = std::move(fn)](SDK::UObject* caller, SDK::UFunction* callerFn, void* result) {
        if (S().remoteTargets <= 0) return;
        HookScope scope;
        fn(caller, callerFn, result);
    });
}

// The entry of a registered enemy actor, or nullptr.
inline Entry* EntryOf(const void* actor) {
    auto& s = S();
    auto bi = s.byEnemy.find(actor);
    if (bi == s.byEnemy.end()) return nullptr;
    auto ei = s.entries.find(bi->second);
    return ei == s.entries.end() ? nullptr : &ei->second;
}

inline const OwnerRec& OwnerOf(uint64_t id) {
    static const OwnerRec kHostOwned{};
    const auto& o = S().owners;
    auto it = o.find(id);
    return it == o.end() ? kHostOwned : it->second;
}
inline bool IsMine(uint64_t id) { return OwnerOf(id).slot == S().localSlot; }

inline bool MemberPresent(uint8_t slot) {
    if (slot >= net::kMaxPlayers) return false;
    const coop::Member& m = coop::Members()[slot];
    return m.present;
}

// A Blueprint function of `obj` by name (cached per class; `name` must be a string literal).
SDK::UFunction* Fn(SDK::UObject* obj, const char* name);   // EnemyRegistry.cpp

template <class P>
bool Call(SDK::UObject* obj, const char* name, P& parms) {
    SDK::UFunction* f = Fn(obj, name);
    if (!f) return false;
    ue::CallFunction(obj, f, &parms);
    return true;
}

// ------------------------------------------------------------------ declarations, by the file that defines them

// EnemySync.cpp
const char* EventName(net::EnemyEventType t);
void PushLine(std::deque<std::string>& q, const std::string& line);
void LogEvent(const std::string& line);
void LogOwner(uint64_t id, uint8_t from, uint8_t to, const char* reason);
void BeginSession();
void EndSession(bool wasHost);
void RefreshSession();
void Receive(RawHandler fn, uint8_t from, const uint8_t* data, size_t size);
void DrainInbox();
void PublishStats();
void ResetWorld(SDK::UWorld* world);
void Tick(float dt);

// EnemyRegistry.cpp
SDK::UFunction* Fn(SDK::UObject* obj, const char* name);
void RefreshClasses();
bool LocalDead(SDK::ACharacter* ch);
float QueryMaxHp(SDK::AEnemyBase_C* en);
float CachedMaxHp(Entry& e, SDK::AEnemyBase_C* en, double now);
void WatchBars();
void KillEnemy(SDK::AEnemyBase_C* en, bool noRewards, bool suppressSound);
bool IsPreview(const SDK::AEnemyBase_C* en);
bool EngagedLive(const SDK::AEnemyBase_C* en);
uint64_t SpawnerId(SDK::AEnemySpawner_C* sp);
uint64_t TwinId(uint64_t spawnerId);
bool AttachEnemy(Entry& e, SDK::AEnemyBase_C* en);
uint64_t PlacedId(SDK::AEnemyBase_C* en);
void Rebuild(double now);
bool IsWhaleking(SDK::AEnemyBase_C* en);

// EnemyScaling.cpp
float PerPlayer(uint8_t tier);
float DamageMult();
float MultFor(uint8_t tier);
uint8_t ClassTier(const SDK::UObject* en);
DataInfo* RegisterData(SDK::UEnemyData_C* d);
bool IsBoss(const Entry& e, SDK::AEnemyBase_C* en);
bool NoteEnemyTier(SDK::AEnemyBase_C* en, bool bossBar);
void ApplyScaling(const char* reason);
void RestoreAllData();
void ClientMatchMaxHp(Entry& e, SDK::AEnemyBase_C* en, float hostMax, double now);
bool IsBossLike(const Entry& e, SDK::AEnemyBase_C* en);
void BroadcastHpScale(int count);
uint8_t TierOf(SDK::AEnemyBase_C* en);
void OnHpScale(uint8_t, const uint8_t* data, size_t size);

// EnemyOwnership.cpp
void ReleaseControl(Entry& e);
void TakeControl(Entry& e, SDK::AEnemyBase_C* en);
void BecomeSimulator(Entry& e, const net::MsgEnemyOwner* hint, bool align, double now);
void BecomeFollower(Entry& e, bool wasSimulator);
bool SetOwnerLocal(uint64_t id, uint8_t newOwner, const char* reason, const net::MsgEnemyOwner* hint, bool align);
void FillOwnerMsg(net::MsgEnemyOwner& m);
void HostSetOwner(uint64_t id, uint8_t newOwner, const char* reason, bool align);
void NoteSettled(const Cand& c, double now);
bool RemoteFresh(uint8_t slot, double now, bool& dead, uint16_t& area);
void BuildCandidates(double now);
bool NearAnyPlayer(const SDK::FVector& p, float range);
const Cand* CandOf(uint8_t slot);
bool CandAlive(uint8_t slot);
const Cand* PlayerNear(const SDK::FVector& pos, float range, uint8_t excludeSlot);
bool SlotNear(uint8_t slot, const SDK::FVector& pos, float range, bool alive);
bool Engaged(const Entry& e, SDK::AEnemyBase_C* en, uint8_t owner, double now);
const Cand* NearestCand(const SDK::FVector& pos, const Entry& e, double now);
void HostLinkBossPairs();
uint8_t BalancePick(const SDK::FVector& pos, Entry& e, uint8_t cur, const int* load, double now);
void HostEvaluateOwners(double now);
void HostSendOwnerTable(uint8_t slot);
void OnEnemyOwner(uint8_t, const uint8_t* data, size_t size);

// EnemySimulate.cpp
void ReportMontage(Entry& e, SDK::AEnemyBase_C* en, double now, bool periodic = false);
void SendEvent(uint64_t id, net::EnemyEventType type, int32_t arg, uint32_t seed = 0);
Change StateChange(const net::EnemyState& a, const net::EnemyState& b);
void SimTick(double now, float dt);
uint32_t NextSeed();
bool HasCustomAttacks(Entry& e, SDK::AEnemyBase_C* en);
int32_t PackAttack(int32_t index, const Entry& e);
int32_t AttackIndex(int32_t arg);
uint8_t AttackTarget(int32_t arg, uint8_t ownerSlot);
bool OnStartAttackPre(hooks::CallInfo& ci);
bool OnAttemptAttackPre(hooks::CallInfo& ci);
bool OnCustomAttackPre(hooks::CallInfo& ci, int index);
void OnEnemyInteractPost(hooks::CallInfo& ci);
void OnCustomAttackPost(hooks::CallInfo&);
void OnStartStaggerPost(hooks::CallInfo& ci);
void OnAggroPost(hooks::CallInfo& ci);
void OnManagedDiedPost(hooks::CallInfo& ci);

// EnemyWake.cpp
bool RisenTwinHere(const SDK::AEnemyBase_C* en);
void WakeLocal(Entry& e, SDK::AEnemyBase_C* en, bool damaged, const char* why);
void QueueRemoteWake(Entry& e, SDK::AEnemyBase_C* en, bool damaged);
void PendingWakeTick(double now);
void AnnounceRise(Entry& e, SDK::AEnemyBase_C* en, bool damaged, const char* how);
void RiseWatchTick(double now);
bool SkipFollowedReactivate(SDK::AEnemyBase_C* en);
void PushCall(std::vector<TrapCall>& calls, const SDK::UObject* obj);
bool PopCall(std::vector<TrapCall>& calls, const SDK::UObject* obj, TrapCall& before);
bool OnActivateAiPre(hooks::CallInfo& ci);
void OnActivateAiPost(hooks::CallInfo& ci);
uint8_t UnlistedFighter(Entry& e);
bool OnEnterTrapModePre(hooks::CallInfo& ci);
void OnEnterTrapModePost(hooks::CallInfo& ci);
bool OnActivateTrapPre(hooks::CallInfo& ci);
void OnActivateTrapPost(hooks::CallInfo& ci);
void WakeOnHit(Entry& e, SDK::AEnemyBase_C* en);

// EnemyDamage.cpp
bool OnLocalDamagePre(hooks::CallInfo& ci);
std::string DamageKey(const net::MsgDamageRequest& m);
std::unique_ptr<DamageTemplate> BuildTemplate(const net::MsgDamageRequest& m);
SDK::FFB_DamageAttributeSet* PrepareDamage(const net::MsgDamageRequest& m);
void ApplyRemoteDamage(Entry& e, const net::MsgDamageRequest& m);
void OnDamageRequest(uint8_t fromSlot, const uint8_t* data, size_t size);
bool IsShielded(const SDK::UObject* en);
bool IsLocalPlayerSource(SDK::AActor* applier);
void SendDamageRequest(Entry& e, uint8_t owner, const SDK::FFB_DamageAttributeSet& d);
void NoteLocalHit(Entry& e, float damage);
bool OnTryApplyDamagePre(hooks::CallInfo& ci);
void OnTryApplyDamagePost(hooks::CallInfo& ci);

// EnemySpawners.cpp
bool OtherPlayerInBossFight(const SDK::UObject* spawner, const char** why = nullptr);
void LogBossResetKept(const SDK::UObject* spawner, const char* what);
bool OnBossLeftArenaPre(hooks::CallInfo& ci);
bool OnSpawnerTeleportedPre(hooks::CallInfo& ci);
bool OnSpawnerPre(hooks::CallInfo& ci);
void HostTakeBackResets();
SDK::AEnemyBase_C* LivingEnemyOf(const Entry& self, SDK::AEnemySpawner_C* spawner);
void ForceRespawn(Entry& e);

// EnemyTarget.cpp
void FadeThreat(Entry& e, double now);
void AddThreat(Entry& e, uint8_t slot, float damage);
void ChooseBossTarget(Entry& e, SDK::AEnemyBase_C* en, double now);
SDK::ACharacter* TargetProxy(uint8_t slot, bool create);
void UpdateTargetProxies();
void DestroyTargetProxies();
SDK::ACharacter* RemoteTargetOf(SDK::UObject* enemy);
bool KeepsLocalPlayer(SDK::UFunction* fn);
void OnNativeGetPlayer(SDK::UObject* caller, SDK::UFunction* callerFn, void* result);
SDK::ACharacter* ProxyForScript(SDK::UObject* caller, SDK::UFunction* callerFn);
void OnNativeGetActorLocation(SDK::UObject* caller, SDK::UFunction* callerFn, void* result);
template <bool kHorizontal>
void OnNativeDistanceTo(SDK::UObject* caller, SDK::UFunction* callerFn, void* result);
void OnGetTargetPlayerPost(hooks::CallInfo& ci);
bool OnGetChaseTargetPre(hooks::CallInfo& ci);
void OnGetChaseTargetPost(hooks::CallInfo& ci);
void OnUpdateCanSeePlayerPost(hooks::CallInfo& ci);
void OnNativeActorQuickLoc(SDK::UObject* caller, SDK::UFunction* callerFn, void* result);

// EnemyFollow.cpp
void MirrorMontage(Entry& e, SDK::AEnemyBase_C* en, const std::string& path);
void NotifyHpWidgets(SDK::AEnemyBase_C* en, float damage);
void PlayAttack(SDK::AEnemyBase_C* en, int32_t idx);
void ReplayAttack(Entry& e, SDK::AEnemyBase_C* en, int32_t arg, uint32_t seed);
void AcceptStates(const net::MsgEnemyStates& m);
void OnEnemyStates(uint8_t fromSlot, const uint8_t* data, size_t size);
bool AcceptEvent(const net::MsgEnemyEvent& ev);
void ApplyEvent(const net::MsgEnemyEvent& ev);
void OnEnemyEvent(uint8_t fromSlot, const uint8_t* data, size_t size);
void OnEnemyMontage(uint8_t fromSlot, const uint8_t* data, size_t size);
void KeepInArenaFlag(SDK::AEnemyBase_C* en);
void DriveEnemy(Entry& e, SDK::AEnemyBase_C* en, uint8_t owner, double now);
void FollowBossState(Entry& e, SDK::AEnemyBase_C* en, const net::EnemyState& prev, const net::EnemyState& last);
void FollowerTick(double now);

// EnemyBars.cpp
void OnBossBarPost(hooks::CallInfo& ci, bool on);
void CallBossBar(SDK::AEnemyBase_C* en, bool on);
void TickBars(double now);
std::vector<SDK::UEnemyHealthBar_base_C*> EnemyBarWidgets();
void TickEnemyBars(double now);

#if QD_DEV
// EnemyDebug.cpp
void DrawDebugTab();
#endif

}  // namespace qd::sync::enemy
