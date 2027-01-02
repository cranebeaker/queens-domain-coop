// Knights' Domain — wire protocol contract (v2 = enemy ownership; v3 = mod name/author in Hello). Little-endian. Every message starts with [u8 MsgType].
// Encode/Decode must round-trip exactly; Decode returns false on any truncation or out-of-range value.
#pragma once
#include <array>
#include <cstdint>
#include <string>
#include <vector>

#include "qdcoop/net/Transport.h"

namespace qd::net {

constexpr uint16_t kProtocolVersion = 18;   // v18: LevelList (72, active UFS_LevelList sync for cross-region teleports); v17: EnemyBlob (46) removed; v16: key items shared again, KeyUsed, WorldFlags i<guid><item> (what a key holder holds); v15: Character versions, Where/Here; v14: Voice (proximity chat); v13: Look (avatar head); v12: Character (host keeps friends' characters); v11: Party Gift (shared items); v10: Lobby (waiting room: ready up, the host's save start); v9: HpScale carries enemy damage (difficulty); v8: Party (revive, party rest, trading); v7: Call (boss / arena Blueprint calls); v6: WorldFlags in use, Hazard; v5: EnemyBlob, EnemyEvent Interacted (v4: Woke/CustomAttack, EnemyState flag bit4)
constexpr int      kMaxPlayers = 4;
constexpr size_t   kMaxNameBytes = 72;    // UTF-8, 24 CJK chars
constexpr size_t   kMaxItemPathBytes = 256;   // MsgEquip::itemPath

enum class MsgType : uint8_t {
    Hello = 1, Welcome, Reject, PeerJoined, PeerLeft, NameChanged,
    PlayerState = 20, PlayerEvent, Equip = 22,
    EnemyStates = 40, EnemyEvent, DamageRequest, EnemyOwner = 45, EnemyMontage = 47,   // 46 was EnemyBlob (until v16)
    WorldFlags = 60, InteractRequest, InteractResult, HpScale, Summon, Hazard = 65, Call = 66, Party = 67, Lobby = 68, Character = 69, Look = 70,
    Voice = 71,   // [71][voice wire bytes] (qdcoop/voice/voice_wire.h), unreliable; the host relays (sync/Voice.cpp)
    LevelList = 72,   // active UFS_LevelList path + trigger flag (sync/Summon.cpp), reliable; host relays
    Heartbeat = 250,   // consumed by Session
};
static_assert(kProbeByte == static_cast<uint8_t>(MsgType::Heartbeat), "the transports' session probe is a Heartbeat");

struct Vec3f { float x = 0, y = 0, z = 0; };

// ---- handshake ----
enum class SaveMode : uint8_t { OwnSave = 0, CoopCopy = 1 };
// modName / modAuthor are checked by the host against core::kModName / kModAuthor ("Knights' Domain" /
// "Mangolotis"); a mismatch is rejected as RejectReason::ModVersion. Wire order = declaration order (saveMode last).
struct MsgHello   {
    uint16_t    protocol = kProtocolVersion;
    std::string modName, modAuthor, modVersion, gameBuild, name;
    SaveMode    saveMode = SaveMode::OwnSave;
};
enum class RejectReason : uint8_t { Full = 1, ModVersion, GameBuild, Protocol, Kicked };
struct MsgReject  { RejectReason reason = RejectReason::Full; };
struct PeerEntry  { uint8_t slot = 0; uint64_t peerId = 0; std::string name; };
struct MsgWelcome { uint8_t yourSlot = 0; std::vector<PeerEntry> peers; };          // peers includes the host (slot 0)
struct MsgPeerJoined  { PeerEntry peer; };
struct MsgPeerLeft    { uint8_t slot = 0; };
struct MsgNameChanged { uint8_t slot = 0; std::string name; };

// ---- players ----
struct MsgPlayerState {          // Unreliable, 20 Hz. Host relays clients' states to the other clients.
    uint8_t  slot = 0;
    uint16_t seq = 0;            // wraps; receivers drop older-than-latest (serial-number arithmetic)
    Vec3f    pos;                // cm, world
    float    yaw = 0, pitch = 0; // degrees
    Vec3f    vel;
    uint8_t  moveMode = 0;       // EMovementMode
    uint16_t actionId = 0;       // animation action id
    uint16_t weaponId = 0;       // index into the shared weapon table, 0 = none
    uint8_t  hpPct = 100;        // 0..100
    uint16_t areaId = 0;         // hash16 of the current area name
};
enum class PlayerEventType : uint8_t { Attack = 1, Hit, Died, Respawned, Teleported, EnterUI, ExitUI,
                                      Ping = 8 };   // 1.6.13: pos = the spot the player pinged (middle mouse)
struct MsgPlayerEvent { uint8_t slot = 0; PlayerEventType type = PlayerEventType::Attack; int32_t arg = 0; Vec3f pos; };
// Reliable, on change + once to every member that joins. Host relays clients' Equip to the other clients (slot
// rewritten to the sender's real slot). itemPath = path of the in-hand weapon's FS_ItemData_C asset, <= kMaxItemPathBytes
// (Encode cuts longer strings at a UTF-8 boundary, Decode rejects them); "" = empty-handed.
struct MsgEquip { uint8_t slot = 0; std::string itemPath; };

// ---- enemies ----
struct EnemyState {
    uint64_t enemyId = 0;        // SpawnerGUID-derived or FNV-1a64(actor path)
    Vec3f    pos;
    float    yaw = 0;
    float    hp = 0, maxHp = 0;
    uint8_t  stateIndex = 0, subState = 0;
    uint8_t  flags = 0;          // bit0 dead, bit1 staggered, bit2 aggro (aggro'd / chasing / attacking), bit3 boss,
                                 // bit4 dormant (EnemyBase.InTrapMode: lying / not risen yet)
                                 // bit5 woken (ActivateTrap has run on the owner's copy), bit6 boss bar shown
    uint8_t  targetSlot = 0xFF;  // 0xFF = none
};
// sent by the enemies' simulator (owner). ownerSlot = the sender; the host overwrites it with the real sender's slot
// when relaying a client's snapshot to the other clients. Every chunk of an EncodeSplit carries the same seq + ownerSlot.
// keep the encoded size <= kMaxUnreliablePayload; split otherwise (EncodeSplit)
struct MsgEnemyStates { uint16_t seq = 0; uint8_t ownerSlot = 0; std::vector<EnemyState> enemies; };
// Woke: the sender's copy left trap mode (risen / boss fight started). Accepted from ANY slot: waking is sticky, every
// receiver wakes its own copy. CustomAttack: the owner ran a BP attack function that plays its own montage and drives
// its own hitboxes (e.g. the Grave Guardian's DoNormalAttack / DoBigAttack); arg = index into the custom-attack table.
// Interacted: the sender's player started talking to / interacting with this enemy (dialogue-started boss fights).
// Accepted from any slot; receivers only show a notice.
enum class EnemyEventType : uint8_t { AttackStart = 1, Staggered, Died, BossBarOn, BossBarOff, Woke, CustomAttack, Interacted };
// seed: AttackStart only — the owner seeded the game's rand() with it right before running the attack, a follower that
// replays the attack's Blueprint (elite / boss) seeds the same, so random attack choices come out the same.
struct MsgEnemyEvent  { uint64_t enemyId = 0; EnemyEventType type = EnemyEventType::AttackStart; int32_t arg = 0; uint32_t seed = 0; uint8_t ownerSlot = 0; };
struct TagValue       { std::string tag; float value = 0; };
// bit1: the first owner no longer owned the enemy when the hit arrived (ownership changed on the way) and sent it back
// to the host once, which settles it with the current owner. attackerSlot is kept as the host first wrote it.
constexpr uint8_t kDamageForwarded = 2;
constexpr uint8_t kDamageHitNotifyOnly = 1;   // MsgDamageRequest::flags bit0: "slot X hit enemy Y" (host records aggro only)
struct MsgDamageRequest {
    uint64_t enemyId = 0;
    float    damage = 0;
    std::vector<std::string> damageTags;   // FGameplayTag names
    std::vector<TagValue>    dataTags;
    std::array<uint32_t, 4>  sourceGuid{};
    uint8_t  attackerSlot = 0;             // host rewrites it with the real sender when relaying to the enemy's owner
    uint8_t  flags = 0;                    // kDamageHitNotifyOnly; other bits must be 0
};
// host -> clients, reliable, whenever an enemy's simulator changes (and to a newcomer for every ownerSlot != 0).
// hp/maxHp/pos/yaw = the host's copy at the moment of the change (the new owner aligns to it when it has no fresher snapshot).
struct MsgEnemyOwner { uint64_t enemyId = 0; uint8_t ownerSlot = 0; float hp = 0, maxHp = 0; Vec3f pos; float yaw = 0; };

// the montage the owner's copy is playing (path of the UAnimMontage, "" = it stopped). Sent when it changes;
// followers play the same asset, so every boss animation — attacks that bypass BP_StartAttackState, intros, phase
// changes, roars — shows on every machine, with the montage's own notifies (hitboxes). Reliable; host relays.
constexpr size_t kMaxMontagePathBytes = 220;
struct MsgEnemyMontage { uint64_t enemyId = 0; uint8_t ownerSlot = 0; float rate = 1; std::string path; };

// ---- world ----
struct FlagValue          { std::string name; int32_t value = 0; };
struct MsgWorldFlags      { bool full = false; std::vector<FlagValue> flags; };
struct MsgInteractRequest { uint32_t requestId = 0; std::string actorPath; };
enum class InteractOutcome : uint8_t { Allowed = 1, Denied, DoneByHost };
struct MsgInteractResult  { uint32_t requestId = 0; InteractOutcome outcome = InteractOutcome::Denied; };
struct MsgHpScale         { float normal = 1, elite = 1, boss = 1; uint8_t playerCount = 1; float damage = 1; };
struct MsgSummon          { Vec3f pos; float yaw = 0; std::string areaName; };
// the owner's copy of an enemy spawned a projectile / area attack actor (arrow, fireball, puddle ...). Followers spawn
// the same class at the same place with their copy of the enemy as instigator, so it shows and hurts on every
// machine. rot = pitch, yaw, roll in degrees. Reliable; host relays.
constexpr size_t kMaxClassPathBytes = 220;
// flags: bit0 the enemy is the actor's Owner, bit1 the enemy is its Instigator, bit2 a loot drop of the enemy (the
// owner rolled it; the others skip their own roll and spawn this one with the same save GUID, so it is picked up once). vars = the actor's plain Blueprint
// variables as the owner's copy had them right after spawning (layout = hash of their names and sizes; ignored on a
// mismatch); an object variable that pointed at the enemy travels as one byte and is pointed at the local copy.
constexpr size_t kMaxHazardVarBytes = 600;
struct MsgHazard {
    uint64_t enemyId = 0; uint8_t ownerSlot = 0; uint8_t flags = 0; std::string classPath; Vec3f pos, rot, scale{1, 1, 1};
    uint32_t layout = 0; std::vector<uint8_t> vars;
    std::array<uint32_t, 4> guid{};   // drops: GUIDs[0] of the pickup on the owner's copy
};
// A Blueprint function from BossSync's table ran on the sender's machine (an arena door closed, a boss fight started,
// a boss changed form, an enemy switched a hitbox on). The others run the same function on their copy of the same
// object: a level-placed actor by its path name (target = kCallActor), or a registered enemy by id (kCallEnemy).
// fnPath = the UFunction's path (receivers only run functions of their own table). params = the parameters, marshalled
// by BossSync (plain values; object references as "a player" / an enemy id / a component name / an actor path).
// senderPos = where the sender's player stood. Reliable; host relays.
constexpr uint8_t kCallActor = 0, kCallEnemy = 1;
constexpr size_t kMaxCallPathBytes = 300;
constexpr size_t kMaxCallParamBytes = 600;
struct MsgCall {
    uint8_t ownerSlot = 0; uint8_t target = kCallActor; uint64_t enemyId = 0;
    std::string actorPath, fnPath; Vec3f senderPos; std::vector<uint8_t> params;
};

// ---- party: revive, party rest, trading ----
// One message for the party features. fromSlot = the player it is about / who sent it (the host rewrites it with the
// real sender when relaying a client's message); toSlot = the one player it is for, or kPartyAll. Reliable; host relays.
// Downed      arg 1 = the sender is down (would have died; a teammate can revive them), 0 = up again
// Reviving    arg 1 = the sender started reviving toSlot, 0 = stopped
// Revive      the sender revived toSlot (toSlot stands up at the revive health)
// Rest        the sender rested (arg 0) or saved (arg 1) at a checkpoint; text = the checkpoint's location data asset
//             path, pos = the checkpoint. id = a sequence number per sender. Everyone else rests / saves there too.
// TradeRequest / TradeAccept / TradeDecline / TradeCancel   id = the trade's number (picked by the requester)
// TradeOffer  items = everything the sender offers now (replaces the last offer; confirmations are reset)
// TradeConfirm arg 1 = the sender confirms the current offers, 0 = takes it back; id = trade, a = offer version seen
// TradeCommit the requester, once both confirmed: both sides hand over their offers now (items = what toSlot gets)
// TradeDone   the receiver of a commit carried it out (arg 1) or could not (0)
enum class PartyKind : uint8_t {
    Downed = 1, Reviving, Revive, Rest,
    Saved = 5,   // 1.6.11, host -> everyone: the host's game was just saved; friends save their character now
    Chat = 6,    // 1.6.24: a text chat line (text, at most kMaxPartyText bytes)
    TradeRequest = 10, TradeAccept, TradeDecline, TradeCancel, TradeOffer, TradeConfirm, TradeCommit, TradeDone,
    KeyUsed = 21,   // 1.6.25: the sender used up key items (a slot, a door, an NPC took them): items = what; everyone
                    // gives up as many of theirs (keys are shared: everyone got one when it was picked up)
    Gift = 20,   // the sender got items (picked up, from an NPC, a chest, an altar...; never bought): items = what
};
constexpr uint8_t kPartyAll = 0xFF;
constexpr size_t  kMaxPartyText = 256;     // Encode cuts longer text at a UTF-8 boundary
constexpr size_t  kMaxPartyItems = 40;
constexpr int32_t kMaxPartyItemCount = 9999;   // PartyItem::count, per entry
struct PartyItem { std::string path; int32_t count = 0; };   // path = the FS_ItemData_C asset
struct MsgParty {
    PartyKind kind = PartyKind::Downed;
    uint8_t   fromSlot = 0, toSlot = kPartyAll;
    uint32_t  id = 0;
    int32_t   arg = 0, a = 0;
    Vec3f     pos;
    std::string text;
    std::vector<PartyItem> items;
};

// ---- waiting room (the title screen of a lobby) ----
// Ready   client -> host: readyMask bit 0 = the sender is ready (the host rewrites fromSlot with the real sender).
// State   host -> everyone, on every change and to a newcomer: readyMask = bit per slot that is ready, started = the
//         host already started the game (a joiner then is not held at the main menu).
// Start   host -> everyone, when the host picks a save on the main menu: saveSlot = the slot, isNew = a new game.
//         Every machine boots into its own save of that slot (or a new game) at the same moment.
enum class LobbyKind : uint8_t { Ready = 1, State, Start };
constexpr uint8_t kMaxSaveSlots = 16;   // MsgLobby::saveSlot < kMaxSaveSlots
struct MsgLobby { LobbyKind kind = LobbyKind::State; uint8_t fromSlot = 0, readyMask = 0, started = 0, saveSlot = 0, isNew = 0; };

// ---- co-op characters (the host keeps every friend's character save) ----
// Request  client -> host: send me my character (for the host's current save slot).
// None     host -> client: none kept yet (the client starts a fresh one).
// Begin / Chunk / End   a save file in pieces: purpose 0 = host -> client (load it), 1 = client -> host (keep it).
//          Begin: total = size in bytes; Chunk: offset + data (<= 1024 bytes); End closes the file `id`.
// Request: total = the version of the client's own copy (its play time in seconds, 0 = none). None: use your own copy
// (the host has no newer one). Begin: offset = the version of the file that follows. Where: the client asks where the
// host is; Here: data = the path of the host's last checkpoint (FS_LocationData), empty when unknown.
enum class CharacterKind : uint8_t { Request = 1, None, Begin, Chunk, End, Where, Here };
constexpr size_t kMaxCharacterBytes = 8u * 1024u * 1024u;
constexpr size_t kMaxCharacterChunkBytes = 1024;   // MsgCharacter::data (Chunk; Here's path)
struct MsgCharacter {
    CharacterKind kind = CharacterKind::Request; uint8_t purpose = 0; uint32_t id = 0, total = 0, offset = 0;
    std::vector<uint8_t> data;
};

// ---- how a player's avatar looks to the others (the knight's head, 0 to kLookHeads-1). Reliable; host relays and
// sends everyone's to a newcomer. slot = whose look (the host rewrites it with the real sender).
constexpr uint8_t kLookHeads = 7;
struct MsgLook { uint8_t slot = 0, head = 0; };

// ---- active streaming region (UFS_LevelList) for cross-region teleports ----
// Sent reliably on change, on session start, on world unload (path = ""), and to newcomers. Host rewrites ownerSlot
// with the verified sender and relays to other clients. flags: bit0 (kLevelListFromTriggers) = ActiveList came from
// TriggerLevelListStack; all other bits must be 0. path <= kMaxLevelListPathBytes.
constexpr uint8_t kLevelListFromTriggers = 1;
constexpr size_t  kMaxLevelListPathBytes = 256;
struct MsgLevelList { uint8_t ownerSlot = 0, flags = 0; std::string path; };

// ---- codec ----
MsgType PeekType(const uint8_t* data, size_t size);   // returns (MsgType)0 if size == 0
// Reads only [u8 Hello][u16 protocol] of a Hello, so a host can answer a Hello of another protocol version (which it
// cannot Decode) with Reject(Protocol). False if `data` is not a Hello or is too short.
bool PeekHelloProtocol(const uint8_t* data, size_t size, uint16_t& protocol);

#define QD_MSG(T) \
    std::vector<uint8_t> Encode(const T& m); \
    bool Decode(const uint8_t* data, size_t size, T& out);
QD_MSG(MsgHello) QD_MSG(MsgReject) QD_MSG(MsgWelcome) QD_MSG(MsgPeerJoined) QD_MSG(MsgPeerLeft) QD_MSG(MsgNameChanged)
QD_MSG(MsgPlayerState) QD_MSG(MsgPlayerEvent) QD_MSG(MsgEquip)
QD_MSG(MsgEnemyStates) QD_MSG(MsgEnemyEvent) QD_MSG(MsgDamageRequest) QD_MSG(MsgEnemyOwner) QD_MSG(MsgEnemyMontage)
QD_MSG(MsgWorldFlags) QD_MSG(MsgInteractRequest) QD_MSG(MsgInteractResult) QD_MSG(MsgHpScale) QD_MSG(MsgSummon) QD_MSG(MsgHazard) QD_MSG(MsgCall) QD_MSG(MsgParty) QD_MSG(MsgLobby) QD_MSG(MsgCharacter) QD_MSG(MsgLook) QD_MSG(MsgLevelList)
#undef QD_MSG

// Splits a large enemy snapshot into several complete MsgEnemyStates messages, each <= maxBytes when encoded
// (at least one enemy per message even if maxBytes is absurdly small). Every chunk carries the same m.seq, so
// receivers must treat an equal seq as "same snapshot" (only drop strictly older ones). Empty input -> one message.
std::vector<std::vector<uint8_t>> EncodeSplit(const MsgEnemyStates& m, size_t maxBytes = kMaxUnreliablePayload);

}  // namespace qd::net
