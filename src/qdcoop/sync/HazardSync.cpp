// Knights' Domain: enemy projectiles and area attacks. See HazardSync.h.
//
// Enemy attacks that are more than a swing spawn an actor from the enemy's Blueprint (SpawnActor node =
// GameplayStatics.BeginDeferredActorSpawnFromClass + FinishSpawningActor). Only the enemy's owner runs that
// Blueprint, so only the owner had the arrow / fireball / puddle. Here the owner watches FinishSpawningActor; when the
// calling script belongs to an enemy it owns, it sends the class, transform and the actor's plain variables. The
// others spawn the same class with their own copy of the enemy as Owner / Instigator. What such an actor spawns in
// turn (a fireball's puddle) is not sent: every copy of the fireball spawns its own.
//
// Include order: SDK headers FIRST (see GameQueries.cpp for why).
#include "SDK/Engine_classes.hpp"
#include "SDK/QueensDomain_classes.hpp"
#include "SDK/SavableActor_classes.hpp"
#include "SDK/CoreItemPickupActor_classes.hpp"
#include "SDK/SpawnItemDrop_parameters.hpp"
#include "SDK/FBAttributes_structs.hpp"

#include "qdcoop/sync/HazardSync.h"
#include "qdcoop/sync/WorldSync.h"

#include "qdcoop/core/Core.h"
#include "qdcoop/core/Hooks.h"
#include "qdcoop/core/Log.h"
#include "qdcoop/core/Unreal.h"
#include "qdcoop/sync/BossSync.h"
#include "qdcoop/sync/Coop.h"
#include "qdcoop/sync/EnemySync.h"
#include "qdcoop/sync/PlayerSync.h"
#include "qdcoop/sync/Reflection.h"
#include "qdcoop/core/Util.h"
#include "qdcoop/sync/SyncMath.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstring>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace qd::sync {
namespace {

constexpr const char* kTag = "hazard";
constexpr uint8_t kOwnerIsEnemy = 1, kInstigatorIsEnemy = 2, kIsDrop = 4, kIsAdd = 8;
// 1.6.14: guid[0..2] carry the projectile's velocity (float bits)
constexpr uint8_t kIsFired = 16;          // a held projectile (DisableAutoFire) sent once activated: fired on arrival
constexpr uint8_t kIsPlayerShot = 32;     // a player's projectile (thrown knives, axes, shots): a copy that only shows
constexpr uint8_t kHasVelocity = 64;      // guid[0..2] carry ProjectileMovement->Velocity (float bits)
constexpr uint8_t kHasHomingTarget = 128; // guid[3] carries target player slot + 1 (1..kMaxPlayers)
constexpr double  kShotMaxSec = 3.0;      // a player's shot copy lives at most this long (until what it would hit)
constexpr double  kPendingTimeoutSec = 10.0; // max wait for a DisableAutoFire held projectile to activate before dropping

SDK::UProjectileMovementComponent* ProjectileOf(SDK::AActor* a) {
    if (!a) return nullptr;
    SDK::UActorComponent* c = a->GetComponentByClass(SDK::UProjectileMovementComponent::StaticClass());
    return c && ue::IsValid(c) ? static_cast<SDK::UProjectileMovementComponent*>(c) : nullptr;
}
bool FiniteVec(const SDK::FVector& v) {
    return std::isfinite(v.X) && std::isfinite(v.Y) && std::isfinite(v.Z);
}
void PutVelocity(std::array<uint32_t, 4>& g, const SDK::FVector& v) {
    std::memcpy(&g[0], &v.X, 4);
    std::memcpy(&g[1], &v.Y, 4);
    std::memcpy(&g[2], &v.Z, 4);
}
SDK::FVector GetVelocity(const std::array<uint32_t, 4>& g) {
    SDK::FVector v{};
    std::memcpy(&v.X, &g[0], 4);
    std::memcpy(&v.Y, &g[1], 4);
    std::memcpy(&v.Z, &g[2], 4);
    return v;
}
// Where an actor is: position, rotation (pitch, yaw, roll) and scale, as the message carries them.
void PutTransform(net::MsgHazard& m, SDK::AActor* a) {
    const SDK::FRotator rot = a->K2_GetActorRotation();
    m.pos = ToVec(a->K2_GetActorLocation());
    m.rot = {rot.Pitch, rot.Yaw, rot.Roll};
    m.scale = ToVec(a->GetActorScale3D());
}
// ... and back, as a spawn transform. Check Finite() first: a NaN in a transform crashes the engine.
SDK::FTransform SpawnTransform(const net::MsgHazard& m) {
    SDK::FTransform t{};
    t.Rotation = SDK::UKismetMathLibrary::Conv_RotatorToTransform(SDK::FRotator(m.rot.x, m.rot.y, m.rot.z)).Rotation;
    t.Translation = ToFVector(m.pos);
    t.Scale3D = ToFVector(m.scale);
    return t;
}
bool Finite(const net::MsgHazard& m) {
    for (float v : {m.pos.x, m.pos.y, m.pos.z, m.rot.x, m.rot.y, m.rot.z, m.scale.x, m.scale.y, m.scale.z})
        if (!std::isfinite(v)) return false;
    return true;
}
// Within 100 m of the local player (what is further away is not shown here). False without a player.
bool NearLocalPlayer(const net::Vec3f& p) {
    SDK::ACharacter* me = ue::LocalCharacter();
    return me && Dist(me->K2_GetActorLocation(), p) <= 10000.f;
}

constexpr const char* kTrySpawningItem = "/Game/Blueprints/ItemSystem/SpawnItemDrop.SpawnItemDrop_C:TrySpawningItem";
constexpr const char* kPickupClass = "/Game/Blueprints/CoreItemPickupActor.CoreItemPickupActor_C";
// Reward and dialogue NPCs a boss spawns for the player who talks to its body (Shrineboss / Necronomicon / Whaleking
// DummyNPCs). Each player talks to their own copy; a copy sent to the others stood at the world origin forever.
constexpr const char* kNpcClass = "/Game/NPCs/NPC_Base.NPC_Base_C";
constexpr const char* kEnemyBaseClass = "/Game/Enemies/EnemyBase.EnemyBase_C";
// Attack actors that only make sense on the machine that runs the enemy: the Whaleking's fish carrier holds the add it
// releases (the add itself is copied, see kIsAdd).
constexpr const char* kLocalOnly[] = {
    "/Game/Enemies/WhaleKing/FishSpawnProjectile.FishSpawnProjectile_C",
};
constexpr size_t kDropperOffset = offsetof(SDK::Params::SpawnItemDrop_C_TrySpawningItem, Dropper);
constexpr size_t kLocationOffset = offsetof(SDK::Params::SpawnItemDrop_C_TrySpawningItem, Location);
constexpr double kRollWindowSec = 4.0;     // a drop pickup this soon after a roll ...
constexpr float  kRollRadiusCm = 600.0f;   // ... and this close to where it was rolled belongs to it

constexpr uint8_t kRefNone = 0, kRefEnemy = 1;

struct Field {
    int32_t offset = 0;
    uint8_t size = 0;      // bytes in the object (bool: 1; damage set: 4 = its DamageAmount)
    uint8_t mask = 0;      // != 0: bool bit mask
    bool    isRef = false; // object pointer: one byte on the wire (kRefNone / kRefEnemy)
};
struct Layout {
    uint32_t hash = 0;
    size_t   bytes = 0;    // on the wire
    std::vector<Field> fields;
};

struct State {
    bool inited = false;
    gamethread::TickerId ticker = 0;
    std::vector<hooks::HookId> hookIds;
    double nextPrune = 0;
    bool spawningRemote = false;
    SDK::UClass* pickupCls = nullptr;
    SDK::UClass* npcCls = nullptr;
    SDK::UClass* enemyCls = nullptr;
    // loot rolls made on this machine (enemies we run, chests / pots opened here; enemy id 0 = not an enemy). The
    // pickup appears a moment after the roll (the item class loads first), so new drop pickups near a recent roll
    // are matched to it and sent.
    struct Roll { double at; uint64_t enemy; SDK::FVector where; };
    struct Recent { double at; SDK::UClass* cls; SDK::FVector where; };
    // Enemy hazards queued on FinishSpawningActor and snapshotted on Tick() after the spawning Blueprint finishes
    // configuring post-spawn Velocity / HomingTargetComponent (or after a DisableAutoFire projectile activates).
    struct PendingHazard {
        SDK::AActor* actor = nullptr;
        int32_t      actorIndex = -1;
        SDK::FName   actorName;
        uint64_t     enemyId = 0;
        uint8_t      ownerSlot = 0;
        uint8_t      flags = 0;
        uint64_t     addId = 0;
        double       spawnedAt = 0;
        bool         disableAutoFire = false;
    };
    struct WeakCacheEntry {
        int32_t             index = -1;
        SDK::FName          name;
        SDK::FWeakObjectPtr weak{};
    };
    std::vector<Recent> sentDrops;            // drops we rolled and sent: a twin from another machine is not spawned
    std::vector<Roll> rolls;
    // drop pickups already seen (sent or received). Keyed by address: pruned of actors that are gone before every
    // scan, so a new pickup the engine puts at a freed one's address is not taken for it.
    std::unordered_set<const void*> knownDrops;
    SDK::UWorld* world = nullptr;
    std::vector<PendingHazard> pending;      // filled inside OnSpawned, snapshotted & drained by Tick
    std::vector<net::MsgHazard> outbox;      // ready to broadcast on Tick
    std::vector<net::MsgHazard> inbox;       // received, spawned by the ticker (never inside a hook)
    std::unordered_map<const void*, Layout> layouts;
    std::unordered_map<const void*, refl::BoolBit> disableAutoFireBits;
    std::unordered_map<const void*, WeakCacheEntry> weakPtrs;
    int sent = 0, spawned = 0;
};
State& S() {
    static State s;
    return s;
}

bool HasDisableAutoFire(SDK::AActor* a) {
    if (!a || !a->Class) return false;
    auto& cache = S().disableAutoFireBits;
    refl::BoolBit bit;
    if (auto it = cache.find(a->Class); it != cache.end()) {
        bit = it->second;
    } else {
        bit = refl::FindBool(a->Class, "DisableAutoFire");
        cache.emplace(a->Class, bit);
    }
    if (bit.offset < 0 || !bit.mask) return false;
    return (reinterpret_cast<const uint8_t*>(a)[bit.offset] & bit.mask) != 0;
}

// Identify which player slot (0..kMaxPlayers-1) owns a projectile's HomingTargetComponent (-1 if not a player).
int HomingTargetSlot(SDK::USceneComponent* comp) {
    if (!comp || !ue::IsValid(comp) || !comp->IsA(SDK::USceneComponent::StaticClass())) return -1;
    SDK::AActor* owner = comp->GetOwner();
    if (!owner || !ue::IsValid(owner)) return -1;
    const auto localSlot = coop::LocalSlot();
    if (localSlot) {
        if (SDK::ACharacter* me = ue::LocalCharacter(); me && owner == me) return *localSlot;
    }
    for (uint8_t slot = 0; slot < net::kMaxPlayers; ++slot) {
        if (localSlot && slot == *localSlot) continue;
        if (owner == EnemyTargetProxy(slot) || owner == playersync::PuppetActor(slot)) return slot;
    }
    return -1;
}

// Resolve a player slot's RootComponent on this machine for homing projectiles (local character, or remote proxy / puppet).
SDK::USceneComponent* HomingTargetComponentForSlot(uint8_t slot) {
    if (slot >= net::kMaxPlayers) return nullptr;
    const auto localSlot = coop::LocalSlot();
    SDK::AActor* actor = nullptr;
    if (localSlot && slot == *localSlot) {
        actor = ue::LocalCharacter();
    } else {
        actor = EnemyTargetProxy(slot);
        if (!actor || !ue::IsValid(actor)) actor = playersync::PuppetActor(slot);
    }
    if (!actor || !ue::IsValid(actor)) return nullptr;
    SDK::USceneComponent* root = actor->K2_GetRootComponent();
    return (root && ue::IsValid(root)) ? root : nullptr;
}

// Build an engine-valid FWeakObjectPtr (with allocated FUObjectItem serial number) via Conv_ObjectToSoftObjectReference,
// cached per live UObject so we only invoke the engine once per player RootComponent.
SDK::FWeakObjectPtr WeakPtrOf(SDK::UObject* obj) {
    SDK::FWeakObjectPtr out{};
    out.ObjectIndex = -1;
    out.ObjectSerialNumber = 0;
    if (!obj || !ue::IsValid(obj)) return out;
    auto& cache = S().weakPtrs;
    if (auto it = cache.find(obj); it != cache.end() && it->second.index == obj->Index && it->second.name == obj->Name)
        return it->second.weak;
    const auto soft = SDK::UKismetSystemLibrary::Conv_ObjectToSoftObjectReference(obj);
    if (soft.WeakPtr.ObjectIndex == obj->Index && soft.WeakPtr.ObjectSerialNumber != 0) {
        if (cache.size() > 256) cache.clear();
        cache[obj] = {obj->Index, obj->Name, soft.WeakPtr};
        return soft.WeakPtr;
    }
    return out;
}

bool GeneratedName(const std::string& n) {   // timeline outputs: they belong to a running timeline
    if (n.find("__Direction_") != std::string::npos) return true;
    if (n.size() > 33 && n[n.size() - 33] == '_') {
        bool hex = true;
        for (size_t i = n.size() - 32; i < n.size() && hex; ++i) hex = std::isxdigit(static_cast<unsigned char>(n[i])) != 0;
        if (hex) return true;
    }
    return false;
}

// The variables a Blueprint declares below AActor: bool / int / float / byte / small enum, vectors and rotators,
// and object pointers (only "points at the enemy" is carried).
const Layout& LayoutFor(SDK::UClass* cls) {
    auto& cache = S().layouts;
    if (auto it = cache.find(cls); it != cache.end()) return it->second;
    Layout l;
    uint64_t h = 1469598103934665603ull;
    SDK::UClass* actorCls = SDK::AActor::StaticClass();
    int depth = 0;
    for (SDK::UStruct* st = cls; st && st != actorCls && depth < 16; st = st->SuperStruct, ++depth) {
        // native classes keep engine state in their properties: only Blueprint-declared variables are copied
        if (ue::PathName(st).rfind("/Script/", 0) == 0) break;
        for (SDK::FField* f = st->ChildProperties; f; f = f->Next) {
            if (!f->ClassPrivate) continue;
            const std::string type = ue::ToString(f->ClassPrivate->Name);
            auto* p = static_cast<SDK::FProperty*>(f);
            if (p->ArrayDim != 1 || p->Offset < 0) continue;
            Field fd;
            size_t wire = 0;
            if (type == "BoolProperty") {
                auto* b = static_cast<SDK::FBoolProperty*>(f);
                if (b->ByteMask == 0) continue;
                fd.offset = p->Offset + b->ByteOffset;
                fd.size = 1;
                fd.mask = b->ByteMask;
                wire = 1;
            } else if (type == "IntProperty" || type == "FloatProperty") {
                fd.offset = p->Offset;
                fd.size = 4;
                wire = 4;
            } else if (type == "ByteProperty" || (type == "EnumProperty" && p->ElementSize == 1)) {
                fd.offset = p->Offset;
                fd.size = 1;
                wire = 1;
            } else if (type == "StructProperty") {
                auto* sp = static_cast<SDK::FStructProperty*>(f);
                const std::string sn = sp->Struct ? ue::Name(sp->Struct) : std::string();
                if (sn == "FB_DamageAttributeSet") {
                    // set by the attack when it spawns the actor (ExposeOnSpawn). Its tag containers are engine
                    // allocations and stay at the class defaults here; the amount (first member) is a plain float.
                    fd.offset = p->Offset + static_cast<int32_t>(offsetof(SDK::FFB_DamageAttributeSet, DamageAmount));
                    fd.size = 4;
                    wire = 4;
                } else if ((sn == "Vector" || sn == "Rotator") && p->ElementSize == 12) {
                    fd.offset = p->Offset;
                    fd.size = 12;
                    wire = 12;
                } else {
                    continue;
                }
            } else if (type == "ObjectProperty") {
                // components the Blueprint created itself are also object variables: never touch those
                auto* op = static_cast<SDK::FObjectPropertyBase*>(f);
                if (!op->PropertyClass || op->PropertyClass->IsSubclassOf(SDK::UActorComponent::StaticClass())) continue;
                fd.offset = p->Offset;
                fd.size = 8;
                fd.isRef = true;
                wire = 1;
            } else {
                continue;
            }
            const std::string name = ue::ToString(f->Name);
            if (GeneratedName(name)) continue;
            l.fields.push_back(fd);
            l.bytes += wire;
            for (const char c : name) h = (h ^ static_cast<uint8_t>(c)) * 1099511628211ull;
            h = (h ^ (static_cast<uint64_t>(fd.size) | (fd.mask ? 0x100u : 0u) | (fd.isRef ? 0x200u : 0u))) * 1099511628211ull;
        }
    }
    if (l.bytes > net::kMaxHazardVarBytes) {
        l.fields.clear();
        l.bytes = 0;
    }
    l.hash = static_cast<uint32_t>(h ^ (h >> 32));
    return cache.emplace(cls, std::move(l)).first->second;
}

void Capture(SDK::AActor* a, const Layout& l, const SDK::AActor* enemy, std::vector<uint8_t>& out) {
    out.resize(l.bytes);
    const uint8_t* obj = reinterpret_cast<const uint8_t*>(a);
    size_t o = 0;
    for (const Field& f : l.fields) {
        if (f.isRef) {
            const void* v = nullptr;
            std::memcpy(&v, obj + f.offset, 8);
            out[o++] = v == enemy ? kRefEnemy : kRefNone;
        } else if (f.mask) {
            out[o++] = (obj[f.offset] & f.mask) ? 1 : 0;
        } else {
            std::memcpy(&out[o], obj + f.offset, f.size);
            o += f.size;
        }
    }
}

void Apply(SDK::AActor* a, const Layout& l, SDK::AActor* enemy, const std::vector<uint8_t>& data) {
    if (data.size() != l.bytes) return;
    uint8_t* obj = reinterpret_cast<uint8_t*>(a);
    size_t o = 0;
    for (const Field& f : l.fields) {
        if (f.isRef) {
            if (data[o++] == kRefEnemy && enemy) std::memcpy(obj + f.offset, &enemy, 8);
        } else if (f.mask) {
            if (data[o++]) obj[f.offset] |= f.mask;
            else obj[f.offset] &= static_cast<uint8_t>(~f.mask);
        } else {
            if (f.size == 4 || f.size == 12) {   // floats inside: refuse NaN / infinity
                bool ok = true;
                for (int i = 0; i < f.size; i += 4) {
                    float v = 0;
                    std::memcpy(&v, &data[o + i], 4);
                    uint32_t bits = 0;
                    std::memcpy(&bits, &v, 4);
                    if ((bits & 0x7F800000u) == 0x7F800000u) ok = false;
                }
                if (ok) std::memcpy(obj + f.offset, &data[o], f.size);
            } else {
                std::memcpy(obj + f.offset, &data[o], f.size);
            }
            o += f.size;
        }
    }
}

// The registered enemy this script object belongs to: the enemy itself or something it owns (component, anim instance).
uint64_t EnemyOfCaller(SDK::UObject* caller) {
    int depth = 0;
    for (SDK::UObject* o = caller; o && depth < 4; o = o->Outer, ++depth) {
        if (!o->IsA(SDK::AActor::StaticClass())) continue;
        return EnemyIdOfActor(static_cast<SDK::AActor*>(o));
    }
    return 0;
}

// Runs after every FinishSpawningActor made from a script, on the game thread.
void OnSpawned(SDK::UObject* caller, SDK::UFunction*, void* result) {
    auto& s = S();
    if (s.spawningRemote || !result || !caller || !coop::InSession()) return;
    SDK::AActor* actor = *static_cast<SDK::AActor**>(result);
    if (!actor || !ue::IsValid(actor) || !actor->Class) return;
    if (!ue::IsValid(s.pickupCls)) s.pickupCls = ue::FindClass(kPickupClass);
    if (s.pickupCls && actor->IsA(s.pickupCls)) return;   // loot: matched to its roll by ScanDrops
    if (!ue::IsValid(s.npcCls)) s.npcCls = ue::FindClass(kNpcClass);
    if (s.npcCls && actor->IsA(s.npcCls)) return;   // a reward / dialogue NPC: every player has their own
    // 1.6.14: a projectile the local player threw or shot (knives, axes, guns): the others see a copy fly
    if (SDK::ACharacter* me = ue::LocalCharacter();
        me && (static_cast<SDK::AActor*>(actor->Instigator) == me || actor->Owner == me) && !actor->IsA(SDK::APawn::StaticClass())) {
        SDK::UProjectileMovementComponent* pm = ProjectileOf(actor);
        const auto slot = coop::LocalSlot();
        if (!pm || !slot) return;
        net::MsgHazard m;
        m.ownerSlot = *slot;
        m.flags = kIsPlayerShot;
        m.classPath = ue::PathName(actor->Class);
        if (m.classPath.empty() || m.classPath.size() > net::kMaxClassPathBytes) return;
        PutTransform(m, actor);
        PutVelocity(m.guid, pm->Velocity);
        s.outbox.push_back(std::move(m));
        return;
    }
    uint64_t id = EnemyOfCaller(caller);
    // spawned from an anim notify or a component's script: the caller is not the enemy, the new actor's
    // Instigator / Owner usually is
    if (id == 0 && actor->Instigator) id = EnemyIdOfActor(actor->Instigator);
    if (id == 0 && actor->Owner) id = EnemyIdOfActor(actor->Owner);
    if (id != 0 && !EnemyOwnedHere(id) && BossSyncReplaying() && !actor->IsA(SDK::APawn::StaticClass()) &&
        !actor->IsA(SDK::ASavableActor_C::StaticClass())) {
        // our copy of a followed enemy runs a call its owner sent (a form change, a laser): what it spawns here is
        // the owner's attack actor, which arrives through this module. Keep one.
        actor->K2_DestroyActor();
        return;
    }
    if (id == 0 || !EnemyOwnedHere(id)) return;
    // not attacks: players and other pawns, and saved world actors (loot is sent as a drop). An enemy the boss spawns
    // (an add) is copied as one, with the id it gets here.
    if (!ue::IsValid(s.enemyCls)) s.enemyCls = ue::FindClass(kEnemyBaseClass);
    const bool add = s.enemyCls && actor->IsA(s.enemyCls);
    if (actor->IsA(SDK::APawn::StaticClass()) && !add) return;
    if (SDK::UClass* sav = SDK::ASavableActor_C::StaticClass(); sav && actor->IsA(sav)) return;
    const std::string classPath = ue::PathName(actor->Class);
    if (classPath.empty() || classPath.size() > net::kMaxClassPathBytes) return;
    for (const char* lo : kLocalOnly)
        if (classPath == lo) return;
    SDK::AActor* enemy = EnemyActorOfId(id);
    if (!enemy) return;
    const auto slot = coop::LocalSlot();
    if (!slot) return;

    // Defer snapshotting until Tick() so the spawning Blueprint can finish setting post-spawn Velocity /
    // HomingTargetComponent, and DisableAutoFire held projectiles (e.g. golem rocks) wait until activated.
    uint8_t flags = 0;
    uint64_t addId = 0;
    if (add) {
        flags |= kIsAdd;
        addId = EnemyIdForNewActor(actor);
    }
    if (actor->Owner == enemy) flags |= kOwnerIsEnemy;
    if (static_cast<SDK::AActor*>(actor->Instigator) == enemy) flags |= kInstigatorIsEnemy;
    s.pending.push_back(State::PendingHazard{
        actor,
        actor->Index,
        actor->Name,
        id,
        *slot,
        flags,
        addId,
        util::NowSec(),
        HasDisableAutoFire(actor),
    });
}

void DrainPending(double now) {
    auto& s = S();
    if (s.pending.empty()) return;
    std::vector<State::PendingHazard> batch;
    batch.swap(s.pending);
    std::vector<State::PendingHazard> keep;
    for (State::PendingHazard& p : batch) {
        if (!ue::IsValid(p.actor) || p.actor->Index != p.actorIndex || p.actor->Name != p.actorName ||
            !p.actor->IsA(SDK::AActor::StaticClass()) || !p.actor->Class)
            continue;
        if (!EnemyOwnedHere(p.enemyId)) continue;
        SDK::AActor* enemy = EnemyActorOfId(p.enemyId);
        if (!enemy) continue;

        const bool isAdd = (p.flags & kIsAdd) != 0;
        SDK::UProjectileMovementComponent* pm = isAdd ? nullptr : ProjectileOf(p.actor);
        if (!p.disableAutoFire && HasDisableAutoFire(p.actor)) p.disableAutoFire = true;
        if (p.disableAutoFire && pm && !pm->IsActive()) {
            if (now - p.spawnedAt <= kPendingTimeoutSec) keep.push_back(std::move(p));
            continue;
        }

        net::MsgHazard m;
        m.enemyId = p.enemyId;
        m.ownerSlot = p.ownerSlot;
        m.flags = p.flags;
        if (p.actor->Owner == enemy) m.flags |= kOwnerIsEnemy;
        if (static_cast<SDK::AActor*>(p.actor->Instigator) == enemy) m.flags |= kInstigatorIsEnemy;
        m.classPath = ue::PathName(p.actor->Class);
        if (m.classPath.empty() || m.classPath.size() > net::kMaxClassPathBytes) continue;
        PutTransform(m, p.actor);
        if (!Finite(m)) continue;
        const Layout& l = LayoutFor(p.actor->Class);
        m.layout = l.hash;
        if (!l.fields.empty()) Capture(p.actor, l, enemy, m.vars);
        if (isAdd) {
            m.guid = {static_cast<uint32_t>(p.addId), static_cast<uint32_t>(p.addId >> 32), 0, 0};
        } else if (pm) {
            const SDK::FVector vel = pm->Velocity;
            if (FiniteVec(vel)) {
                PutVelocity(m.guid, vel);
                m.flags |= p.disableAutoFire ? kIsFired : kHasVelocity;
            } else if (p.disableAutoFire) {
                m.flags |= kIsFired;
            }
            if (pm->bIsHomingProjectile && pm->HomingTargetComponent.ObjectSerialNumber != 0) {
                const int targetSlot = HomingTargetSlot(pm->HomingTargetComponent.Get());
                if (targetSlot >= 0 && targetSlot < net::kMaxPlayers) {
                    m.guid[3] = static_cast<uint32_t>(targetSlot + 1);
                    m.flags |= kHasHomingTarget;
                }
            }
        }
        s.outbox.push_back(std::move(m));
    }
    if (!keep.empty()) {
        if (s.pending.empty()) {
            s.pending = std::move(keep);
        } else {
            keep.insert(keep.end(), std::make_move_iterator(s.pending.begin()), std::make_move_iterator(s.pending.end()));
            s.pending = std::move(keep);
        }
    }
}

bool IsDropPickup(SDK::AActor* a) {
    auto& s = S();
    if (!ue::IsValid(s.pickupCls)) s.pickupCls = ue::FindClass(kPickupClass);
    return s.pickupCls && a && ue::IsValid(a) && a->IsA(s.pickupCls) &&
           static_cast<SDK::ACoreItemPickupActor_C*>(a)->IsADrop;
}

// Pickups that are gone leave the known set: once the engine frees one, a new pickup may get its address. Run often
// (every scan, every roll, and every few seconds), so an entry goes before its address can be reused.
void PruneKnownDrops() {
    std::erase_if(S().knownDrops, [](const void* p) { return !ue::IsValid(static_cast<const SDK::UObject*>(p)); });
}

// Owner: send every new drop pickup that belongs to a recent roll of one of our enemies.
void ScanDrops(double now) {
    auto& s = S();
    PruneKnownDrops();
    std::erase_if(s.rolls, [&](const State::Roll& r) { return now - r.at > kRollWindowSec; });
    std::erase_if(s.sentDrops, [&](const State::Recent& r) { return now - r.at > kRollWindowSec * 2; });
    if (s.rolls.empty() || !ue::IsValid(s.pickupCls)) return;
    std::vector<SDK::AActor*> found;
    ActorsOfClass(s.pickupCls, found);
    const auto slot = coop::LocalSlot();
    if (!slot) return;
    for (SDK::AActor* a : found) {
        if (s.knownDrops.count(a) || !ue::IsValid(a)) continue;
        // 1.6.21: held, not lying on the ground (a teammate's weapon in their avatar's hand uses the weapon's pickup
        // class: swapped next to a kill, it was sent as that enemy's loot and the weapon lay on the ground)
        if (a->GetAttachParentActor()) {
            s.knownDrops.insert(a);
            continue;
        }
        // a pickup the game hands over through the world, never loot: a weapon that evolves (WeaponEvoAnimation
        // spawns the new weapon at the player and grants it from there), a reward an enemy or NPC gives. Next to a
        // kill it was sent as that enemy's loot, and the evolved weapon lay on the ground for everyone else.
        if (static_cast<SDK::ACoreItemPickupActor_C*>(a)->TransientPickup) {
            s.knownDrops.insert(a);
            continue;
        }
        // spawned at run time: "<Class>_C_<number>". Pickups placed in a level ("Herb_Item_BP_2") that stream in
        // near a kill are not its loot.
        if (ue::Name(a).rfind(ue::Name(a->Class) + "_", 0) != 0) {
            s.knownDrops.insert(a);
            continue;
        }
        const SDK::FVector at = a->K2_GetActorLocation();
        const State::Roll* best = nullptr;
        float bestD = kRollRadiusCm;
        for (const auto& r : s.rolls) {
            const float d = Dist(at, r.where);
            if (d <= bestD) { bestD = d; best = &r; }
        }
        if (!best) continue;
        s.knownDrops.insert(a);
        net::MsgHazard m;
        m.enemyId = best->enemy;
        m.ownerSlot = *slot;
        m.flags = kIsDrop;
        m.classPath = ue::PathName(a->Class);
        if (m.classPath.empty() || m.classPath.size() > net::kMaxClassPathBytes) continue;
        PutTransform(m, a);
        auto* sa = static_cast<SDK::ASavableActor_C*>(a);
        if (sa->GUIDs.Num() >= 1) {
            const SDK::FGuid& g = sa->GUIDs[0];
            m.guid = {static_cast<uint32_t>(g.A), static_cast<uint32_t>(g.B), static_cast<uint32_t>(g.C),
                      static_cast<uint32_t>(g.D)};
        }
        const Layout& l = LayoutFor(a->Class);
        m.layout = l.hash;
        if (!l.fields.empty()) Capture(a, l, nullptr, m.vars);
        QD_INFO(kTag, "drop {} matched to roll of {:016X} ({:.0f} cm away)", m.classPath, best->enemy, bestD);
        s.sentDrops.push_back({now, a->Class, at});
        s.outbox.push_back(std::move(m));
    }
}

// 1.6.14: a teammate's projectile: the same actor, flying the same way, with no collision (its hits count on the
// thrower's machine only) and gone where it would have hit something.
void SpawnPlayerShot(const net::MsgHazard& m) {
    auto& s = S();
    SDK::UWorld* w = ue::World();
    SDK::ACharacter* me = ue::LocalCharacter();
    SDK::UClass* cls = ue::FindClass(m.classPath);
    if (!w || !me || !cls || !cls->IsSubclassOf(SDK::AActor::StaticClass()) || cls->IsSubclassOf(SDK::APawn::StaticClass())) return;
    const SDK::FVector vel = GetVelocity(m.guid);
    if (!Finite(m) || !std::isfinite(vel.X) || !std::isfinite(vel.Y) || !std::isfinite(vel.Z)) return;
    if (!NearLocalPlayer(m.pos)) return;   // far away: nothing to show
    const SDK::FTransform t = SpawnTransform(m);
    s.spawningRemote = true;
    SDK::AActor* a = SDK::UGameplayStatics::BeginDeferredActorSpawnFromClass(w, cls, t, SDK::ESpawnActorCollisionHandlingMethod::AlwaysSpawn, nullptr);
    if (a) {
        a->SetActorEnableCollision(false);
        SDK::UGameplayStatics::FinishSpawningActor(a, t);
        a->SetActorEnableCollision(false);
        if (SDK::UProjectileMovementComponent* pm = ProjectileOf(a)) pm->Velocity = vel;
        // gone where it would hit: a trace along its flight
        const float speed = std::sqrt(vel.X * vel.X + vel.Y * vel.Y + vel.Z * vel.Z);
        float life = static_cast<float>(kShotMaxSec);
        if (speed > 1.0f) {
            const float reach = speed * life;
            const SDK::FVector end(m.pos.x + vel.X / speed * reach, m.pos.y + vel.Y / speed * reach, m.pos.z + vel.Z / speed * reach);
            SDK::FHitResult hit{};
            SDK::TArray<SDK::AActor*> ignore;
            if (SDK::UKismetSystemLibrary::LineTraceSingle(me, t.Translation, end, SDK::ETraceTypeQuery::TraceTypeQuery1, false, ignore,
                                                           SDK::EDrawDebugTrace::None, &hit, true, SDK::FLinearColor(),
                                                           SDK::FLinearColor(), 0.0f) &&
                hit.bBlockingHit)
                life = std::clamp(hit.Distance / speed, 0.05f, life);
        }
        a->SetLifeSpan(life);
        ++s.spawned;
    }
    s.spawningRemote = false;
}

void SpawnRemote(const net::MsgHazard& m) {
    auto& s = S();
    if (m.flags & kIsPlayerShot) return SpawnPlayerShot(m);
    SDK::UWorld* w = ue::World();
    SDK::UClass* cls = ue::FindClass(m.classPath);
    SDK::AActor* enemy = EnemyActorOfId(m.enemyId);
    const bool isDrop = (m.flags & kIsDrop) != 0;
    if (!w || !cls) return;
    // an attack of an enemy that is not loaded here: nothing to show. An add is an enemy of its own: it is spawned
    // even when our copy of whatever spawned it is not mapped yet (a spawner's second boss, right after a respawn).
    if (!enemy && !isDrop) {
        if (!(m.flags & kIsAdd)) return;
        if (!NearLocalPlayer(m.pos)) return;   // ... and only near us (the spawner's area is loaded here)
    }
    if (isDrop) {
        const double now = util::NowSec();
        for (const auto& r : s.sentDrops) {
            if (r.cls == cls && now - r.at < kRollWindowSec * 2 && Dist(r.where, m.pos) < 200.f) {
                QD_INFO(kTag, "drop {} skipped: we rolled the same one here", m.classPath);
                return;
            }
        }
    }
    const bool add = (m.flags & kIsAdd) != 0;
    if (!cls->IsSubclassOf(SDK::AActor::StaticClass()) || (cls->IsSubclassOf(SDK::APawn::StaticClass()) && !add)) return;
    if (!Finite(m)) return;

    const SDK::FTransform t = SpawnTransform(m);
    s.spawningRemote = true;
    SDK::AActor* a = SDK::UGameplayStatics::BeginDeferredActorSpawnFromClass(
        w, cls, t, SDK::ESpawnActorCollisionHandlingMethod::AlwaysSpawn,
        (enemy && (m.flags & kOwnerIsEnemy)) ? enemy : nullptr);
    if (a) {
        if (isDrop) s.knownDrops.insert(a);
        if (enemy && (m.flags & kInstigatorIsEnemy) && enemy->IsA(SDK::APawn::StaticClass()))
            a->Instigator = static_cast<SDK::APawn*>(enemy);
        const Layout& l = LayoutFor(cls);
        if (l.hash == m.layout && !l.fields.empty()) Apply(a, l, enemy, m.vars);
        const bool drop = (m.flags & kIsDrop) && (m.guid[0] | m.guid[1] | m.guid[2] | m.guid[3]) != 0 &&
                          a->IsA(SDK::ASavableActor_C::StaticClass());
        auto setGuid = [&] {
            auto* sa = static_cast<SDK::ASavableActor_C*>(a);
            if (sa->GUIDs.Num() < 1) return false;
            SDK::FGuid& g = sa->GUIDs[0];
            g.A = m.guid[0]; g.B = m.guid[1]; g.C = m.guid[2]; g.D = m.guid[3];
            return true;
        };
        if (drop) setGuid();
        if (add) EnemySyncAlias(a, static_cast<uint64_t>(m.guid[0]) | (static_cast<uint64_t>(m.guid[1]) << 32));
        SDK::UGameplayStatics::FinishSpawningActor(a, t);
        if (m.flags & kIsFired) {   // held projectile activated on the owner: fire and match its exact launch velocity
            const SDK::FVector vel = GetVelocity(m.guid);
            const bool velOk = FiniteVec(vel);
            if (SDK::UProjectileMovementComponent* pm = ProjectileOf(a); pm && velOk) pm->Velocity = vel;
            const bool fired = ue::CallNoParams(a, "Fire");
            if (ue::IsValid(a)) {
                if (SDK::UProjectileMovementComponent* pm = ProjectileOf(a)) {
                    if (!fired && !pm->IsActive()) pm->Activate(false);
                    if (velOk) pm->Velocity = vel;
                }
            }
        } else if (m.flags & kHasVelocity) {
            const SDK::FVector vel = GetVelocity(m.guid);
            if (FiniteVec(vel)) {
                if (SDK::UProjectileMovementComponent* pm = ProjectileOf(a)) pm->Velocity = vel;
            }
        }
        if (ue::IsValid(a) && (m.flags & kHasHomingTarget) && m.guid[3] >= 1 && m.guid[3] <= net::kMaxPlayers) {
            if (SDK::UProjectileMovementComponent* pm = ProjectileOf(a)) {
                const uint8_t targetSlot = static_cast<uint8_t>(m.guid[3] - 1);
                if (SDK::USceneComponent* targetComp = HomingTargetComponentForSlot(targetSlot)) {
                    const SDK::FWeakObjectPtr weak = WeakPtrOf(targetComp);
                    if (weak.ObjectSerialNumber != 0) {
                        pm->HomingTargetComponent.ObjectIndex = weak.ObjectIndex;
                        pm->HomingTargetComponent.ObjectSerialNumber = weak.ObjectSerialNumber;
                        pm->bIsHomingProjectile = true;
                    }
                }
            }
        }
        if (drop && !setGuid()) QD_WARN(kTag, "drop {} spawned without a GUID slot", m.classPath);
        if (drop) {
            // the owner's TrySpawningItem wrote its ItemDrops entry; ours was skipped, so the pickup writes it now
            // (only drops the game saves: coins and pot loot are not kept in the save)
            if (IsDropPickup(a)) ue::CallNoParams(a, "SaveDropData");
            QD_INFO(kTag, "drop {} spawned and saved with the owner's GUID {:08X}...", m.classPath, m.guid[0]);
        }
        ++s.spawned;
    }
    s.spawningRemote = false;
}

void OnHazard(uint8_t fromSlot, const uint8_t* data, size_t size) {
    net::MsgHazard m;
    if (!net::Decode(data, size, m)) return;
    if (!coop::AcceptRelayed(fromSlot, m, &net::MsgHazard::ownerSlot, net::Channel::Reliable)) return;
    if (!(m.flags & (kIsDrop | kIsPlayerShot)) && EnemyOwnedHere(m.enemyId)) return;   // ownership moved to us: our copy spawns its own
    S().inbox.push_back(std::move(m));
}

void Tick(float) {
    auto& s = S();
    SDK::UWorld* w = ue::World();
    if (w != s.world) {
        s.world = w;
        s.knownDrops.clear();
        s.pending.clear();
        s.disableAutoFireBits.clear();
        s.weakPtrs.clear();
        s.layouts.clear();
    }
    if (!coop::InSession()) {
        s.pending.clear();
        s.outbox.clear();
        s.inbox.clear();
        s.rolls.clear();
        return;
    }
    const double now = util::NowSec();
    if (!s.rolls.empty()) {
        ScanDrops(now);
    } else if (now >= s.nextPrune) {
        s.nextPrune = now + 2.0;
        PruneKnownDrops();
    }
    DrainPending(now);
    if (!s.outbox.empty()) {
        std::vector<net::MsgHazard> out;
        out.swap(s.outbox);
        for (const net::MsgHazard& m : out) {
            coop::Broadcast(net::Channel::Reliable, net::Encode(m));
            if (++s.sent <= 20 || s.sent % 100 == 0) QD_INFO(kTag, "sent {} (#{})", m.classPath, s.sent);
        }
    }
    if (!s.inbox.empty()) {
        std::vector<net::MsgHazard> in;
        in.swap(s.inbox);
        for (const net::MsgHazard& m : in) {
            const int before = s.spawned;
            SpawnRemote(m);
            if (s.spawned != before && (s.spawned <= 20 || s.spawned % 100 == 0))
                QD_INFO(kTag, "spawned {} from slot {} (#{})", m.classPath, m.ownerSlot, s.spawned);
        }
    }
}

}  // namespace

void HazardIgnoreActor(const void* actor) {
    if (actor) S().knownDrops.insert(actor);
}

void HazardSyncInit() {
    auto& s = S();
    if (s.inited) return;
    s.inited = true;
    coop::On(net::MsgType::Hazard, &OnHazard);
    // Loot: the enemy's owner rolls it. Others skip their own roll and get the owner's drop through OnSpawned.
    s.hookIds.push_back(hooks::AddPre(kTrySpawningItem, [](hooks::CallInfo& ci) {
        auto& st = S();
        if (!coop::InSession() || !ci.params) return false;
        SDK::AActor* dropper = *reinterpret_cast<SDK::AActor**>(static_cast<uint8_t*>(ci.params) + kDropperOffset);
        const bool valid = dropper && ue::IsValid(dropper);
        const uint64_t id = valid ? EnemyIdOfActor(dropper) : 0;
        static int logged = 0;
        if (logged++ < 40)
            QD_INFO(kTag, "loot roll by {} (enemy {:016X}, {})", valid ? ue::ClassName(dropper) : std::string("none"), id,
                    id != 0 && !EnemyOwnedHere(id)                                  ? "skipped: the enemy's owner sends it"
                    : WorldSyncReplaying() || (valid && WorldSyncReplayedRecently(dropper, 15.0)) ? "skipped: broken by another player, who sends it"
                                                                                                   : "rolled here and sent");
        // an enemy someone else runs: that machine rolls and sends it. Anything else (chests, pots ...) only rolls on
        // the machine where it was opened, and is sent from there.
        if (id != 0 && !EnemyOwnedHere(id)) return true;
        // a pot broken on another machine: its drop comes from there (the roll comes at the end of the break
        // animation, after the replay itself)
        if (WorldSyncReplaying() || (valid && WorldSyncReplayedRecently(dropper, 15.0))) return true;
        const auto* loc = reinterpret_cast<const SDK::FVector*>(static_cast<uint8_t*>(ci.params) + kLocationOffset);
        st.rolls.push_back({util::NowSec(), id, *loc});
        // pickups that exist before the roll are not its loot (coins and pot loot are not flagged as saved drops,
        // so "new since the roll" is what tells them apart)
        if (!ue::IsValid(st.pickupCls)) st.pickupCls = ue::FindClass(kPickupClass);
        if (st.pickupCls) {
            PruneKnownDrops();
            std::vector<SDK::AActor*> existing;
            ActorsOfClass(st.pickupCls, existing);
            for (SDK::AActor* a : existing) st.knownDrops.insert(a);
        }
        return false;
    }));
    if (!hooks::AddNativePost("/Script/Engine.GameplayStatics:FinishSpawningActor", &OnSpawned))
        QD_WARN(kTag, "FinishSpawningActor not hooked: enemy projectiles stay local");
    s.ticker = gamethread::AddTicker("hazardsync", [](float dt) { Tick(dt); });
    QD_INFO(kTag, "initialized");
}

void HazardSyncShutdown() {
    auto& s = S();
    if (!s.inited) return;
    for (hooks::HookId id : s.hookIds) hooks::Remove(id);
    s.hookIds.clear();
    if (s.ticker) {
        gamethread::RemoveTicker(s.ticker);
        s.ticker = 0;
    }
    s.pending.clear();
    s.outbox.clear();
    s.inbox.clear();
    s.rolls.clear();
    s.knownDrops.clear();
    s.disableAutoFireBits.clear();
    s.weakPtrs.clear();
    s.layouts.clear();
    s.world = nullptr;
    s.inited = false;
}

}  // namespace qd::sync
