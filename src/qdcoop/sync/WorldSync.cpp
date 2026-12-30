// Knights' Domain: shared world state. See WorldSync.h.
//
// The game keeps every persistent world change in the active save slot:
//   SavableActorStates  GUID -> int   chests, doors, levers, lifts, secret walls, barricades, pickups, quest managers
//   NamedSaveData       name -> int   story counters and flags
//   SavePointsVisited / UnlockedTeleporters / LastTouchedCheckpoint / SavePointID
// This module mirrors those between the players. It compares the local save with what the session already agreed on
// ("known") and sends the entries that changed here; received entries are written to the local save through the game's
// own Blueprint functions and the live actor is told to restore itself from them.
// When it compares: the game writes an actor's state only through SavableActor "Save Data Index to World Save" (key
// holders, lifts and spawners override it; the hook sees the overrides too), story flags through SaveFunctions
// SaveNamedData, and loot drops through the pickup's SaveDropData / DeleteDropData. Hooks on those mark the save as
// changed and the next frame compares. A slow full compare (every few seconds) catches what is written elsewhere
// (a save loaded or migrated, checkpoints, teleporters, key holders' items). The GUID -> live actor index follows
// SavableActor BeginPlay / EndPlay instead of scanning every object. Without the Blueprint-to-Blueprint hooks (an exe
// this mod does not know) the hooks miss most writes, so it falls back to comparing four times a second.
//
// Wire: MsgWorldFlags. FlagValue::name is a one-letter kind followed by the key:
//   g<32 hex>  savable actor state        n<name>  named save data        v<path>  save point visited
//   t<path>    teleporter unlocked        c<path>  last touched checkpoint (value unused)   s<path>  save point id
//   i<32 hex><item path>  1.6.25: what a key holder holds (SavableActorItems: trident pedestals, book slots); an
//               empty path is an empty holder. Sent before the holder's own state (g).
//   x<32 hex>  a loot drop was picked up (its ItemDrops entry went away): everyone removes it
//   e<n>:<path> event, not state: Blueprint function kMirrored[n] ran on that level object here; every other machine
//               runs it on its own copy (cutscenes, activation triggers). Never remembered or resent.
// Loot drops themselves are spawned by HazardSync (the enemy's owner rolls them once).
// Joining: the host sends its whole state (full = true). A client keeps quiet until that arrived, takes it, and then
// sends only what the host does not have, so a client's older save never overwrites the host's world.
// Host relays every client change to the other clients. Last writer wins.
//
// Include order: SDK headers FIRST (see GameQueries.cpp for why).
#include "SDK/Engine_classes.hpp"
#include "SDK/Engine_parameters.hpp"
#include "SDK/QueensDomain_classes.hpp"
#include "SDK/FS_SaveSlot_classes.hpp"
#include "SDK/SavableActor_classes.hpp"
#include "SDK/SavableActor_parameters.hpp"
#include "SDK/SavableActorState_structs.hpp"
#include "SDK/ItemPickup_Base_classes.hpp"
#include "SDK/SaveFunctions_classes.hpp"
#include "SDK/SaveFunctions_parameters.hpp"
#include "SDK/Elevator_Base_classes.hpp"
#include "SDK/FS_ItemData_classes.hpp"

#include "qdcoop/sync/WorldSync.h"
#include "qdcoop/sync/Party.h"

#include "qdcoop/core/Core.h"
#include "qdcoop/core/Hooks.h"
#include "qdcoop/core/Log.h"
#include "qdcoop/core/Unreal.h"
#include "qdcoop/core/Util.h"
#include "qdcoop/sync/Coop.h"
#include "qdcoop/sync/GameQueries.h"
#include "qdcoop/sync/Reflection.h"

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstring>
#include <map>
#include <set>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace qd::sync {
namespace {

constexpr const char* kTag = "worldsync";
constexpr float  kPollSec = 0.25f;       // reload check (and, without script hooks, the full compare)
constexpr float  kSafetySec = 3.0f;      // full compare + re-assert for writes the hooks do not see
constexpr float  kIndexSec = 1.0f;       // without script hooks: how often the index is rebuilt from GObjects
constexpr float  kRescanSec = 30.0f;     // with them: in case an actor began play unseen (a cheap insurance)
constexpr size_t kFlagsPerMsg = 300;     // ~40 bytes each; the reliable channel carries 64 KiB

// The game's own writers, hooked to notice local changes at once (see the top of the file).
constexpr const char* kFnSaveIndex = "/Game/Blueprints/SaveSystem/SavableActor.SavableActor_C:Save Data Index to World Save";
constexpr const char* kFnBeginPlay = "/Game/Blueprints/SaveSystem/SavableActor.SavableActor_C:ReceiveBeginPlay";
constexpr const char* kFnEndPlay = "/Game/Blueprints/SaveSystem/SavableActor.SavableActor_C:ReceiveEndPlay";
constexpr const char* kFnSaveNamed = "/Game/Blueprints/SaveSystem/SaveFunctions.SaveFunctions_C:SaveNamedData";
constexpr const char* kFnSaveDrop = "/Game/Blueprints/ItemPickup_Base.ItemPickup_Base_C:SaveDropData";
constexpr const char* kFnDeleteDrop = "/Game/Blueprints/ItemPickup_Base.ItemPickup_Base_C:DeleteDropData";

using Guid = std::array<uint32_t, 4>;

struct Snapshot {
    std::map<Guid, int32_t>        states;
    std::map<std::string, int32_t> named;
    std::set<std::string>          visited, teleporters;
    std::string                    lastCheckpoint, savePoint;
    std::set<Guid>                 drops;   // ItemDrops keys (loot on the ground that the save remembers)
    std::map<Guid, std::string>    items;   // SavableActorItems: what a key holder holds ("" = nothing)
};

struct LiveRef { SDK::ASavableActor_C* actor = nullptr; int index = 0; };

struct State {
    bool inited = false;
    gamethread::TickerId ticker = 0;
    std::vector<hooks::HookId> hookIds;
    uint64_t tickNo = 0;
    bool     inSession = false;
    bool     haveFull = false;           // client: the host's full state has arrived
    Snapshot known;                      // what the session agrees on (as far as this machine knows)
    SDK::UObject* lastSave = nullptr;    // save object the last poll looked at (a reload replaces it)
    SDK::UWorld*  lastWorld = nullptr;
    float    pollIn = 0, periodicIn = 0, rescanIn = 0;
    // the index: savable actors that began play (kept by the BeginPlay / EndPlay hooks) and GUID -> those actors
    std::unordered_set<SDK::ASavableActor_C*> actors;
    SDK::UWorld* indexWorld = nullptr;   // world the actor set was last seeded from GObjects for
    bool     indexDirty = true;          // `live` must be rebuilt from `actors` before use
    bool     rescanDue = true;           // `actors` must be seeded from GObjects again
    uint64_t indexBuiltTick = ~0ull;
    bool     takenCheckDue = false;      // the index changed: a pickup someone already took may have appeared
    bool     trimDue = false;            // restores ran: trim what they appended to MySaveData
    std::map<Guid, std::vector<LiveRef>> live;
    bool     localDirty = true;          // a hooked writer ran here: compare at the next tick
    int      applying = 0;               // inside our own writes: the writer hooks are ours, not the player's
    bool     pending = false;            // a received entry could not be written yet
    std::set<Guid> taken;                // loot drops picked up by anyone this session
    std::set<Guid> dropsSeen;            // ItemDrops keys at the last poll (same save object)
    std::vector<std::string> eventsOut;  // mirrored events that ran here, sent by the ticker
    std::string pendingChefEvent;        // ChefCrowEventScript:SetUpEvent deferred until 100_GR streams in & begins play
    double   quietUntil = 0;             // no mirrored events before this (a save or world is being restored)
    bool replaying = false;              // inside a mirrored event received from another machine
    bool replayingChef = false;          // inside a replayed ChefCrowEventScript Activate / EndEvent (anti-echo)
    std::vector<SDK::ASavableActor_C*> heldRestores;   // lifts mid-ride: their restore waits until they stop
    // game over: the whole party went down. The next reload is the host's save for everyone, not the shared world.
    bool   wiped = false;
    double wipedAt = 0;
    // 1.6.7 (client): the host's world replaces this machine's on a join or after a game over. What the local save
    // holds beyond it then is this player's old progress, not something just done: it is kept here, never sent
    // (play test: a friend's character file still had a Star Lizard killed before a game over, sent it on every
    // join, and the lizard never came back to the host's world).
    double fullAt = -1e9;
    double adoptUntil = 0;
    std::unordered_map<const void*, double> replayed;   // objects a received event ran on, and when
    // Read() caches: asset paths (save points, item data) and story flag names do not change, so they are turned into
    // text once instead of on every compare
    std::unordered_map<const SDK::UObject*, std::string> paths;
    std::unordered_map<uint64_t, std::string> names;
};
State& S() {
    static State s;
    return s;
}

// Our own writes into the save: the writer hooks fire for them too and must not count as local changes.
struct ApplyScope {
    ApplyScope() { ++S().applying; }
    ~ApplyScope() { --S().applying; }
    ApplyScope(const ApplyScope&) = delete;
    ApplyScope& operator=(const ApplyScope&) = delete;
};

// The SDK's TArray keeps its fields protected; same layout.
struct RawArray { void* data; int32_t num; int32_t max; };
RawArray* Guids(SDK::ASavableActor_C* a) { return reinterpret_cast<RawArray*>(&a->GUIDs); }
RawArray* SaveData(SDK::ASavableActor_C* a) { return reinterpret_cast<RawArray*>(&a->MySaveData); }

// A restore run again on a loaded actor (the game's quest refresh after a story counter changes, or ours after a shared
// change) appends to MySaveData instead of replacing it. Entries past GUIDs have no save slot and are never read by the
// game; keep the list as a level load leaves it.
void TrimSaveData(SDK::ASavableActor_C* a) {
    RawArray* guids = Guids(a);
    RawArray* data = SaveData(a);
    if (guids->num >= 0 && data->num > guids->num) data->num = guids->num;
}

// ------------------------------------------------------------------ keys

Guid ToGuid(const SDK::FGuid& g) {
    return {static_cast<uint32_t>(g.A), static_cast<uint32_t>(g.B), static_cast<uint32_t>(g.C), static_cast<uint32_t>(g.D)};
}
SDK::FGuid FromGuid(const Guid& g) {
    SDK::FGuid o{};
    o.A = g[0]; o.B = g[1]; o.C = g[2]; o.D = g[3];
    return o;
}
std::string GuidKey(const Guid& g, char kind = 'g') {
    char b[40];
    std::snprintf(b, sizeof b, "%c%08X%08X%08X%08X", kind, g[0], g[1], g[2], g[3]);
    return b;
}
bool ParseGuid(const std::string& hex, Guid& out) {
    if (hex.size() != 32) return false;
    for (int i = 0; i < 4; ++i) {
        unsigned v = 0;
        if (std::sscanf(hex.substr(i * 8, 8).c_str(), "%8X", &v) != 1) return false;
        out[i] = v;
    }
    return true;
}

// ------------------------------------------------------------------ game access

// Path of an asset the save points at (save point, teleporter, held item), "" for none. Cached per object.
const std::string& PathOf(const SDK::UObject* o) {
    static const std::string none;
    if (!o || !ue::IsValid(o)) return none;
    auto& c = S().paths;
    if (auto it = c.find(o); it != c.end()) return it->second;
    if (c.size() > 4096) c.clear();
    return c.emplace(o, ue::PathName(o)).first->second;
}

// A story flag's name as text. FName indexes stay the same for the whole run.
const std::string& NameText(const SDK::FName& n) {
    const uint64_t key = (static_cast<uint64_t>(static_cast<uint32_t>(n.ComparisonIndex)) << 32) | n.Number;
    auto& c = S().names;
    if (auto it = c.find(key); it != c.end()) return it->second;
    if (c.size() > 16384) c.clear();
    return c.emplace(key, ue::ToString(n)).first->second;
}

SDK::UFS_LocationData* FindLoc(const std::string& path) {
    if (path.empty()) return nullptr;
    SDK::UObject* o = ue::FindObject(path);
    if (!o) o = ue::LoadObject(path);
    if (!o || !o->IsA(SDK::UFS_LocationData::StaticClass())) return nullptr;
    return static_cast<SDK::UFS_LocationData*>(o);
}

// Named save data that belongs to one player. A boss's reward NPC (NPC_MultiReward_Base) hands out the reward at
// index <counter> and adds one: with the counter shared, the second player to talk to the boss was past the end of
// the list and got nothing (no Stone Duck key from the Grave Guardian, no acid vial from the Necronomicon).
constexpr const char* kPerPlayerNamed[] = {
    "ShrineBossRewardCount", "NecronomiconRewardCount", "WhaleKingRewardCount", "WhaleKingSGRewardCount",
    "FishwifeEvilRewardCount", "ROSDragonRewardCount", "DesJosamiRewardCount", "Sipeha_RewardCount",
    "LargeRustyRobotRewardCount", "WitchBonerRewardCount",
};
bool PerPlayerNamed(const std::string& n) {
    for (const char* k : kPerPlayerNamed)
        if (n == k) return true;
    return false;
}

Snapshot Read(SDK::UFS_SaveSlot_C* s) {
    Snapshot o;
    for (auto& kv : s->SavableActorStates) o.states[ToGuid(kv.Key())] = kv.Value();
    for (auto& kv : s->NamedSaveData)
        if (const std::string& n = NameText(kv.Key()); !PerPlayerNamed(n)) o.named[n] = kv.Value();
    for (SDK::UFS_LocationData* l : s->SavePointsVisited)
        if (const std::string& p = PathOf(l); !p.empty()) o.visited.insert(p);
    for (SDK::UFS_LocationData* l : s->UnlockedTeleporters)
        if (const std::string& p = PathOf(l); !p.empty()) o.teleporters.insert(p);
    for (auto& kv : s->ItemDrops) o.drops.insert(ToGuid(kv.Key()));
    for (auto& kv : s->SavableActorItems) o.items[ToGuid(kv.Key())] = PathOf(kv.Value());
    o.lastCheckpoint = PathOf(s->LastTouchedCheckpoint);
    o.savePoint = PathOf(s->SavePointID);
    return o;
}

// Savable actors of the current world, by a scan of every object. Seeds the actor set (after a world change, or
// periodically when the BeginPlay hook cannot be trusted).
void SeedActors(SDK::UWorld* w, SDK::UClass* cls) {
    auto& s = S();
    s.actors.clear();
    auto& objs = SDK::UObject::GObjects;
    for (int i = 0; i < objs->Num(); ++i) {
        SDK::UObject* o = objs->GetByIndex(i);
        if (!o || o->IsDefaultObject() || !o->IsA(cls)) continue;
        s.actors.insert(static_cast<SDK::ASavableActor_C*>(o));
    }
    s.indexWorld = w;
    s.rescanDue = false;
}

// GUID -> loaded actors that own it. Actors of streamed-out sublevels are not in the world's levels.
void RebuildIndex() {
    auto& s = S();
    s.live.clear();
    s.indexDirty = false;
    s.indexBuiltTick = s.tickNo;
    s.takenCheckDue = true;
    SDK::UWorld* w = ue::World();
    SDK::UClass* cls = SDK::ASavableActor_C::StaticClass();
    if (!w || !cls) return;
    if (s.rescanDue || w != s.indexWorld) SeedActors(w, cls);
    for (auto it = s.actors.begin(); it != s.actors.end();) {
        SDK::ASavableActor_C* a = *it;
        if (!ue::IsValid(a)) {
            it = s.actors.erase(it);
            continue;
        }
        ++it;
        if (a->bActorIsBeingDestroyed || !a->RootComponent) continue;
        SDK::UObject* outer = a->Outer;
        if (!outer || !outer->IsA(SDK::ULevel::StaticClass()) || static_cast<SDK::ULevel*>(outer)->OwningWorld != w) continue;
        int idx = 0;
        for (const SDK::FGuid& g : a->GUIDs) s.live[ToGuid(g)].push_back({a, idx++});
        TrimSaveData(a);
    }
}

// The index as it is now: rebuilt when actors came or went since the last use.
void EnsureIndex() {
    if (S().indexDirty || S().rescanDue) RebuildIndex();
}

// A Blueprint function resolved once per class. FindFunction returns the most-derived override (Josami's spawner has
// its own RestoreFromSave), so one cached function for every class ran one class's code on another's actors.
using FunctionCache = std::unordered_map<const SDK::UClass*, SDK::UFunction*>;
SDK::UFunction* ClassFunction(FunctionCache& cache, SDK::UObject* o, const char* name, const char* alt = nullptr) {
    if (auto it = cache.find(o->Class); it != cache.end() && ue::IsValid(it->second)) return it->second;
    SDK::UFunction* fn = ue::FindFunction(o, name);
    if (!fn && alt) fn = ue::FindFunction(o, alt);
    cache[o->Class] = fn;
    return fn;
}

// The game's own writer: SavableActor.Save_Data_Index_to_World_Save(Index, Data) stores Data under GUIDs[Index] in the
// active save and in the actor's MySaveData.
bool CallSaveIndex(SDK::ASavableActor_C* a, int index, int32_t value) {
    static FunctionCache cache;
    SDK::UFunction* fn = ClassFunction(cache, a, "Save Data Index to World Save", "Save_Data_Index_to_World_Save");
    if (!fn) return false;
    SDK::Params::SavableActor_C_Save_Data_Index_to_World_Save p{};
    p.Index_0 = index;
    p.Data = value;
    ApplyScope scope;
    ue::CallFunction(a, fn, &p);
    return true;
}

// The game's own path, as on a level load: RestoreFromSave reads the actor's GUIDs from the active save and runs
// "Restore State From Save Data" with a fresh array. (Handing it MySaveData itself made it append to the array it was
// reading: the client's chest ended up with two entries.) MySaveData never has more entries than GUIDs.
void CallRestore(SDK::ASavableActor_C* a) {
    static FunctionCache cache;
    if (SDK::UFunction* fn = ClassFunction(cache, a, "RestoreFromSave")) {
        alignas(16) uint8_t parms[64] = {};
        ApplyScope scope;
        ue::CallFunction(a, fn, parms);
    }
    TrimSaveData(a);
}

// Runs `write` on a loaded actor while its first GUID is `g` (an actor whose owner is not loaded here is written
// through any loaded one: the game's writers only exist on actors). GUIDs[0] and MySaveData[0] are put back afterwards.
template <class Fn>
bool WithBorrowedGuid(SDK::ASavableActor_C* a, const Guid& g, Fn&& write) {
    RawArray* guids = Guids(a);
    if (guids->num < 1) return false;
    const SDK::FGuid keepGuid = static_cast<SDK::FGuid*>(guids->data)[0];
    RawArray* data = SaveData(a);
    const bool hadState = data->num >= 1;
    const SDK::FSavableActorState keepState = hadState ? static_cast<SDK::FSavableActorState*>(data->data)[0] : SDK::FSavableActorState{};
    static_cast<SDK::FGuid*>(guids->data)[0] = FromGuid(g);
    const bool ok = write();
    // the writer may have grown the arrays: read them again
    guids = Guids(a);
    if (guids->num >= 1) static_cast<SDK::FGuid*>(guids->data)[0] = keepGuid;
    data = SaveData(a);
    if (hadState && data->num >= 1) static_cast<SDK::FSavableActorState*>(data->data)[0] = keepState;
    return ok;
}

// The first loaded actor (index 0 of its GUIDs) that `accept` takes, or nullptr.
template <class Pred>
SDK::ASavableActor_C* AnyLoaded(Pred&& accept) {
    for (auto& [guid, refs] : S().live)
        for (const LiveRef& r : refs)
            if (r.index == 0 && ue::IsValid(r.actor) && accept(r.actor)) return r.actor;
    return nullptr;
}

// ------------------------------------------------------------------ key holders
// A savable actor that holds an item: its class has an object variable ContainedKey (AQR_KeyRecepticle_BP, the
// library's book slots, the memento altar). Its own "Save Data Index to World Save" also writes
// SavableActorItems[GUID] = ContainedKey, and its restore reads it back. Offset of ContainedKey, or -1.
int ContainedKeyOffset(SDK::UClass* cls) {
    static std::unordered_map<const SDK::UClass*, int> cache;
    if (!cls) return -1;
    if (auto it = cache.find(cls); it != cache.end()) return it->second;
    int off = -1;
    for (SDK::UStruct* st = cls; st && off < 0; st = st->SuperStruct)
        for (SDK::FField* f = st->ChildProperties; f; f = f->Next)
            if (f->ClassPrivate && ue::ToString(f->ClassPrivate->Name) == "ObjectProperty" && ue::ToString(f->Name) == "ContainedKey") {
                off = static_cast<SDK::FProperty*>(f)->Offset;
                break;
            }
    cache[cls] = off;
    return off;
}
SDK::UObject*& ContainedKey(SDK::ASavableActor_C* a, int off) {
    return *reinterpret_cast<SDK::UObject**>(reinterpret_cast<uint8_t*>(a) + off);
}

// The holder's own writer stores what it holds only while it holds something: an emptied holder kept its old item in
// the save, and its restore put it back (and it was sent back to everyone). The entry is overwritten here.
void SetSavedItem(SDK::UFS_SaveSlot_C* save, const Guid& g, SDK::UObject* item) {
    if (!save) return;
    for (auto& kv : save->SavableActorItems)
        if (ToGuid(kv.Key()) == g) kv.Value() = static_cast<SDK::UFS_ItemData_C*>(item);
}

// Writes what a key holder holds into the local save and shows it on the loaded holder. Never through the holder's
// RemoveKey / TryUseKey: those take the item from or give it to this player's inventory (the player who did it has
// already got or given theirs, and that travels as a shared pickup / a used key). False = try again later.
bool ApplyHeld(SDK::UFS_SaveSlot_C* save, const Guid& g, const std::string& path) {
    auto& s = S();
    SDK::UObject* item = nullptr;
    if (!path.empty()) {
        item = ue::LoadObject(path);
        if (!item || !item->IsA(SDK::UFS_ItemData_C::StaticClass())) {
            QD_WARN(kTag, "held item {} not found", path);
            return true;
        }
    }
    // a holder's state is "holds something" (1) or not (0), as its own insert and removal write it: the state entry
    // (g) that follows says the same
    const int32_t value = item ? 1 : 0;
    if (auto it = s.live.find(g); it != s.live.end()) {
        // every loaded copy: a second one still holding the old item writes it back with the next state it saves
        bool any = false;
        for (const LiveRef& r : it->second) {
            if (r.index != 0 || !ue::IsValid(r.actor)) continue;
            const int off = ContainedKeyOffset(r.actor->Class);
            if (off < 0) continue;
            any = true;
            SDK::UObject*& held = ContainedKey(r.actor, off);
            if (held == item) continue;
            held = item;
            if (!CallSaveIndex(r.actor, 0, value)) return false;
            SetSavedItem(save, g, item);
            CallRestore(r.actor);
            QD_INFO(kTag, "{} now holds {}", ue::Name(r.actor), path.empty() ? std::string("nothing") : path);
        }
        if (any) return true;
    }
    // the holder is not loaded here: a loaded holder of any kind writes the entry under this GUID (its writer stores
    // its own ContainedKey, so that is swapped for the moment too)
    SDK::ASavableActor_C* via = AnyLoaded([](SDK::ASavableActor_C* a) {
        return ContainedKeyOffset(a->Class) >= 0 && Guids(a)->num >= 1 && SaveData(a)->num >= 1;
    });
    if (!via) return false;
    SDK::UObject*& held = ContainedKey(via, ContainedKeyOffset(via->Class));
    SDK::UObject* keepHeld = held;
    held = item;
    const bool ok = WithBorrowedGuid(via, g, [&] { return CallSaveIndex(via, 0, value); });
    if (ok) SetSavedItem(save, g, item);
    held = keepHeld;
    return ok;
}

// Writes one savable state into the local save and shows it on the loaded actor(s). False = try again later.
bool ApplyState(const Guid& g, int32_t value) {
    auto& s = S();
    auto it = s.live.find(g);
    if (it != s.live.end() && !it->second.empty()) {
        bool ok = false;
        for (const LiveRef& r : it->second) {
            if (!ue::IsValid(r.actor)) continue;
            RawArray* raw = SaveData(r.actor);
            const bool had = r.index < raw->num;
            SDK::FSavableActorState before{};
            if (had) before = static_cast<SDK::FSavableActorState*>(raw->data)[r.index];
            if (!CallSaveIndex(r.actor, r.index, value)) continue;
            ok = true;
            raw = SaveData(r.actor);
            if (r.index < raw->num) {
                auto& slot = static_cast<SDK::FSavableActorState*>(raw->data)[r.index];
                slot.IsSet_1_52B3D8FF4C3CC8B0DAAD90BE9BA2A2B7 = true;
                slot.Value_4_81204DA949BB8DCF4D35D4B4419EC024 = value;
            }
            const bool same = had && before.IsSet_1_52B3D8FF4C3CC8B0DAAD90BE9BA2A2B7 &&
                              before.Value_4_81204DA949BB8DCF4D35D4B4419EC024 == value;
            if (!same) {
                // 1.6.5: a lift a teammate's lever started is riding here too (the pull is mirrored); restoring it
                // now would snap the platform to the end, so that waits until the ride is over
                auto* el = r.actor->IsA(SDK::AElevator_Base_C::StaticClass()) ? static_cast<SDK::AElevator_Base_C*>(r.actor) : nullptr;
                if (el && (el->Running || el->ActivelyMoving)) {
                    if (std::find(s.heldRestores.begin(), s.heldRestores.end(), r.actor) == s.heldRestores.end())
                        s.heldRestores.push_back(r.actor);
                    QD_INFO(kTag, "lift {} is riding: its saved state waits for the ride to end", ue::Name(r.actor));
                } else {
                    CallRestore(r.actor);
                }
            }
        }
        if (ok) return true;
    }
    // The owner is not loaded here: borrow any loaded savable actor to run the game's writer under this GUID.
    // 1.6.25: never a key holder: its writer also stores what it holds under the borrowed GUID
    SDK::ASavableActor_C* via = AnyLoaded([](SDK::ASavableActor_C* a) {
        return ContainedKeyOffset(a->Class) < 0 && Guids(a)->num >= 1 && SaveData(a)->num >= 1;
    });
    return via && WithBorrowedGuid(via, g, [&] { return CallSaveIndex(via, 0, value); });
}

bool ApplyNamed(const std::string& name, int32_t value) {
    SDK::UObject* cdo = SaveFunctions();
    SDK::UWorld* w = ue::World();
    if (!cdo || !w) return false;
    SDK::Params::SaveFunctions_C_SaveNamedData p{};
    p.Name_0 = ue::MakeName(name);
    p.Data = value;
    p.RefreshQuestStates = true;
    p.__WorldContext = w;
    ApplyScope scope;
    return ue::Call(cdo, "SaveNamedData", p);
}

// Appends to a TArray<UFS_LocationData*> of the save. Growing needs memory from the engine's allocator, so the new
// buffer is one the engine itself handed out: the result array of GetAllActorsOfClass (same element size).
bool AppendLoc(SDK::TArray<SDK::UFS_LocationData*>& arr, SDK::UFS_LocationData* loc) {
    auto* raw = reinterpret_cast<RawArray*>(&arr);
    auto** items = static_cast<SDK::UFS_LocationData**>(raw->data);
    for (int i = 0; i < raw->num; ++i)
        if (items[i] == loc) return true;
    if (raw->num < raw->max) {
        items[raw->num++] = loc;
        return true;
    }
    SDK::UWorld* w = ue::World();
    SDK::UObject* cdo = SDK::UGameplayStatics::GetDefaultObj();
    static SDK::UFunction* fn = nullptr;
    if (!ue::IsValid(fn)) fn = ue::FindFunction(cdo, "GetAllActorsOfClass");
    if (!w || !cdo || !fn) return false;
    SDK::Params::GameplayStatics_GetAllActorsOfClass p{};
    p.WorldContextObject = w;
    p.ActorClass = SDK::AActor::StaticClass();
    ue::CallFunction(cdo, fn, &p);
    auto* got = reinterpret_cast<RawArray*>(&p.OutActors);
    if (!got->data || got->max <= raw->num) return false;
    auto** fresh = static_cast<SDK::UFS_LocationData**>(got->data);
    for (int i = 0; i < raw->num; ++i) fresh[i] = items[i];
    fresh[raw->num] = loc;
    const int n = raw->num + 1;
    // the old (small) buffer stays allocated: nothing here can hand it back to the engine
    raw->data = fresh;
    raw->num = n;
    raw->max = got->max;
    return true;
}

bool IsPickup(SDK::ASavableActor_C* a) {
    SDK::UClass* pick = SDK::AItemPickup_Base_C::StaticClass();
    return pick && a->IsA(pick);
}

// A pickup someone else took: it forgets its save entry and goes away. The local player picking it up right now keeps
// it until the animation ends (it goes away by itself then; destroying it first leaves the player with no controls).
void RemovePickup(SDK::ASavableActor_C* a) {
    ApplyScope scope;
    ue::CallNoParams(a, "DeleteDropData");
    if (!PartyPickingUp(a)) a->K2_DestroyActor();
}

// A loot drop someone picked up: the loaded pickup with that GUID forgets its save entry and goes away. Not loaded
// here: any loaded pickup runs the game's DeleteDropData under that GUID, so the save forgets it too.
bool ApplyTaken(SDK::UFS_SaveSlot_C* save, const Guid& g) {
    auto& s = S();
    bool inSave = false;
    for (auto& kv : save->ItemDrops)
        if (ToGuid(kv.Key()) == g) inSave = true;
    bool removed = false;
    if (auto it = s.live.find(g); it != s.live.end()) {
        for (const LiveRef& r : it->second) {
            if (r.index != 0 || !ue::IsValid(r.actor) || !IsPickup(r.actor)) continue;
            RemovePickup(r.actor);
            removed = true;
        }
        if (removed) s.live.erase(it);
    }
    if (!removed && inSave) {
        SDK::ASavableActor_C* via = AnyLoaded([](SDK::ASavableActor_C* a) { return IsPickup(a) && Guids(a)->num >= 1; });
        if (!via) return false;   // nothing loaded to run it through: Reassert tries again
        WithBorrowedGuid(via, g, [&] {
            ApplyScope scope;
            return ue::CallNoParams(via, "DeleteDropData");
        });
    }
    return true;
}

// 1.6.11: a pickup someone already took is gone here too, also one that was not in the index when its "taken" arrived
// (a drop a few seconds old stayed on the ground, and picking it up again doubled it)
void RemoveTakenPickups() {
    auto& s = S();
    for (const Guid& g : s.taken) {
        auto it = s.live.find(g);
        if (it == s.live.end()) continue;
        for (const LiveRef& r : it->second) {
            if (r.index != 0 || !ue::IsValid(r.actor) || !IsPickup(r.actor) || PartyPickingUp(r.actor)) continue;
            QD_INFO(kTag, "{} was already picked up by someone: removed", ue::Name(r.actor));
            RemovePickup(r.actor);
        }
    }
}

// Applies one received entry. False = could not be written yet (nothing loaded to write through).
bool ApplyEntry(SDK::UFS_SaveSlot_C* save, const std::string& name, int32_t value) {
    if (name.size() < 2) return true;
    const std::string key = name.substr(1);
    ApplyScope scope;
    switch (name[0]) {
        case 'g': {
            Guid g{};
            if (!ParseGuid(key, g)) return true;
            return ApplyState(g, value);
        }
        case 'n': return PerPlayerNamed(key) || ApplyNamed(key, value);
        case 'i': {
            Guid g{};
            if (key.size() < 32 || !ParseGuid(key.substr(0, 32), g)) return true;
            return ApplyHeld(save, g, key.substr(32));
        }
        case 'x': {
            Guid g{};
            if (!ParseGuid(key, g)) return true;
            return ApplyTaken(save, g);
        }
        case 'v': if (auto* l = FindLoc(key)) return AppendLoc(save->SavePointsVisited, l); return true;
        case 't': if (auto* l = FindLoc(key)) return AppendLoc(save->UnlockedTeleporters, l); return true;
        case 'c': if (auto* l = FindLoc(key)) save->LastTouchedCheckpoint = l; return true;
        case 's': if (auto* l = FindLoc(key)) save->SavePointID = l; return true;
        default: return true;
    }
}

// ------------------------------------------------------------------ mirrored events
// Level objects placed in the map have the same path on every machine. These Blueprint functions only ever run on
// the machine whose player caused them ("player 0" walked into the trigger, the boss the host runs died, the player
// talked to an NPC); the others run them on their own copy. Their lasting results (one-shot flags, story counters)
// are save data and travel the normal way.
constexpr uint8_t kMirrorChefStart = 1 << 0;
constexpr uint8_t kMirrorChefEnd   = 1 << 1;

struct MirroredEvent {
    const char* path;
    uint8_t flags = 0;
};

constexpr MirroredEvent kMirrored[] = {
    // a trigger volume fires its targets: ambush spawners, gates, lifts, music, arena locks
    {"/Game/Blueprints/ActivationTrigger.ActivationTrigger_C:DoTrigger"},
    // a cutscene starts (ritual, Sipeha transition, the four endings): it plays for everyone
    {"/Game/Cutscenes/CutsceneManagerBase.CutsceneManagerBase_C:BeginCutscene"},
    // 1.6.5: a lift lever is pulled: the lift rides on every machine (only its saved end state was shared before, and
    // restoring that put the platform straight at the end for everyone but the player who pulled it)
    {"/Game/Blueprints/Elevator/ElevatorLever.ElevatorLever_C:TryPullLever"},
    // a pot breaks: pots are not saved (they come back after a rest), so the break itself is shared; its loot is
    // rolled where it was broken and arrives as a drop (HazardSync skips the roll during a replay)
    {"/Game/Props/Pots/Pot_Base.Pot_Base_C:Break"},
    // Chef Gagi's crow dropoff event in 100_GR: FirstTimeTrigger gates SetUpEvent on DidRecentlyTeleport(), so a
    // teammate who walked in or arrived outside the 2 s window would otherwise never see Chef Gagi and his bird.
    // FullyEndEventImmediately is omitted: one player teleporting away must not cancel the event for others.
    {"/Game/Blueprints/ChefCrowEvent/ChefCrowEventScript.ChefCrowEventScript_C:SetUpEvent", kMirrorChefStart},
    {"/Game/Blueprints/ChefCrowEvent/ChefCrowEventScript.ChefCrowEventScript_C:EndEvent", kMirrorChefEnd},
};
constexpr size_t kMirroredCount = sizeof(kMirrored) / sizeof(kMirrored[0]);

constexpr uint64_t CPF_Parm = 0x80, CPF_OutParm = 0x100, CPF_ReturnParm = 0x400;

bool ReadBoolProp(const SDK::UObject* obj, const refl::BoolBit& bit) {
    return (reinterpret_cast<const uint8_t*>(obj)[bit.offset] & bit.mask) != 0;
}
void WriteBoolProp(SDK::UObject* obj, const refl::BoolBit& bit, bool value) {
    uint8_t& b = reinterpret_cast<uint8_t*>(obj)[bit.offset];
    if (value) b |= bit.mask;
    else b &= static_cast<uint8_t>(~bit.mask);
}

SDK::UObject* ReadObjectProp(SDK::UObject* obj, std::string_view name) {
    if (!obj || !obj->Class) return nullptr;
    for (SDK::UStruct* st = obj->Class; st; st = st->SuperStruct)
        for (SDK::FField* f = st->ChildProperties; f; f = f->Next)
            if (refl::KindOf(f) == refl::Kind::Object && ue::ToString(f->Name) == name) {
                SDK::UObject* out = nullptr;
                std::memcpy(&out, reinterpret_cast<const uint8_t*>(obj) + static_cast<SDK::FProperty*>(f)->Offset, sizeof(out));
                return out;
            }
    return nullptr;
}

// True when the ChefCrowEventScript actor is loaded in a visible level of the current world (so RouteActorInitialize /
// ReceiveBeginPlay has already completed and won't later re-hide CrowNPC after Activate consumes DoOnce).
bool IsChefActorReady(SDK::UObject* obj) {
    if (!obj || !ue::IsValid(obj) || !obj->IsA(SDK::AActor::StaticClass())) return false;
    auto* a = static_cast<SDK::AActor*>(obj);
    if (a->bActorIsBeingDestroyed || !a->RootComponent || !ue::IsValid(a->RootComponent)) return false;
    SDK::UWorld* w = ue::World();
    SDK::UObject* outer = a->Outer;
    if (!w || !outer || !outer->IsA(SDK::ULevel::StaticClass())) return false;
    auto* level = static_cast<SDK::ULevel*>(outer);
    return level->OwningWorld == w && level->bIsVisible;
}

// Replays ChefCrowEventScript_C::Activate(false, StartTrigger) instead of raw SetUpEvent so its DoOnce gate and
// completion checks stay consistent. Returns false if the actor/player is not ready yet (caller should defer).
bool RunChefStart(SDK::UObject* obj) {
    if (!IsChefActorReady(obj)) return false;
    SDK::ACharacter* ch = ue::LocalCharacter();
    if (!ch || !ue::IsValid(ch)) return false;
    const refl::BoolBit evBit = refl::FindBool(obj->Class, "EventActive");
    if (evBit.offset >= 0 && ReadBoolProp(obj, evBit)) return true;
    SDK::UFunction* fn = ue::FindFunction(obj, "Activate");
    if (!fn) return true;
    SDK::UObject* startTrigger = ReadObjectProp(obj, "StartTrigger");
    if (!startTrigger || !ue::IsValid(startTrigger)) {
        QD_WARN(kTag, "ChefCrowEventScript {} has no valid StartTrigger; skipped", ue::PathName(obj));
        return true;
    }
    alignas(16) uint8_t parms[512] = {};
    bool foundTriggerParm = false;
    for (SDK::FField* f = fn->ChildProperties; f; f = f->Next) {
        auto* p = static_cast<SDK::FProperty*>(f);
        if (!(p->PropertyFlags & CPF_Parm) || (p->PropertyFlags & (CPF_OutParm | CPF_ReturnParm))) continue;
        if (p->Offset < 0 || static_cast<size_t>(p->Offset + p->ElementSize) > sizeof(parms)) continue;
        const std::string pname = ue::ToString(f->Name);
        if (refl::KindOf(f) == refl::Kind::Bool && (pname == "ActivateByLoad" || pname == "WasFromLoad")) {
            auto* b = static_cast<SDK::FBoolProperty*>(f);
            parms[p->Offset + b->ByteOffset] &= static_cast<uint8_t>(~b->ByteMask);
        } else if (refl::KindOf(f) == refl::Kind::Object && pname == "ActorThatTriggered") {
            std::memcpy(parms + p->Offset, &startTrigger, sizeof(startTrigger));
            foundTriggerParm = true;
        }
    }
    if (!foundTriggerParm) {
        QD_WARN(kTag, "ChefCrowEventScript:Activate missing ActorThatTriggered param; skipped");
        return true;
    }
    auto& s = S();
    const refl::BoolBit tpBit = refl::FindBool(ch->Class, "TeleportedRecently");
    const bool hadTp = tpBit.offset >= 0;
    const bool prevTp = hadTp ? ReadBoolProp(ch, tpBit) : false;
    if (hadTp) WriteBoolProp(ch, tpBit, true);

    const bool prevReplaying = s.replaying;
    const bool prevReplayingChef = s.replayingChef;
    s.replaying = true;
    s.replayingChef = true;
    s.replayed[obj] = util::NowSec();
    ue::CallFunction(obj, fn, parms);
    s.replayingChef = prevReplayingChef;
    s.replaying = prevReplaying;

    if (hadTp && ue::IsValid(ch)) WriteBoolProp(ch, tpBit, prevTp);
    return true;
}

std::string FunctionName(const char* path) {
    const char* c = std::strrchr(path, ':');
    return c ? std::string(c + 1) : std::string(path);
}

void QueueEvent(size_t index, SDK::UObject* obj) {
    auto& s = S();
    if (!coop::InSession() || !obj || !ue::IsValid(obj)) return;
    const uint8_t flags = kMirrored[index].flags;
    // Chef events may fire inside a replayed DoTrigger (when a non-flagged player walks into FirstTimeTrigger first
    // and the flagged peer runs SetUpEvent while replaying DoTrigger): guard them with replayingChef + dedupe instead.
    if (flags & (kMirrorChefStart | kMirrorChefEnd)) {
        if (s.replayingChef || WorldSyncReplayedRecently(obj, 3.0)) return;
    } else if (s.replaying) {
        return;
    }
    // while a save loads (death, joining) the game re-runs triggers to restore them: that is not a player's action
    if (util::NowSec() < s.quietUntil || !ActiveSave() || !ue::LocalCharacter()) return;
    const std::string path = ue::PathName(obj);
    if (path.empty() || path.size() > 400) return;
    s.eventsOut.push_back("e" + std::to_string(index) + ":" + path);
}

// Runs an event received from another machine on our copy of the object.
void RunEvent(const std::string& key) {
    auto& s = S();
    const size_t colon = key.find(':');
    if (key.size() < 4 || key[0] != 'e' || colon == std::string::npos) return;
    const size_t index = static_cast<size_t>(std::atoi(key.substr(1, colon - 1).c_str()));
    if (index >= kMirroredCount) return;
    const uint8_t flags = kMirrored[index].flags;
    const std::string path = key.substr(colon + 1);
    if (flags & kMirrorChefEnd) s.pendingChefEvent.clear();
    SDK::UObject* obj = ue::FindObject(path);
    if (flags & kMirrorChefStart) {
        if (!RunChefStart(obj)) {
            s.pendingChefEvent = path;
            QD_INFO(kTag, "event {} for {}: not ready here yet, deferred", FunctionName(kMirrored[index].path), path);
            return;
        }
        s.pendingChefEvent.clear();
        QD_INFO(kTag, "ran Activate(StartTrigger) on {}", path);
        return;
    }
    if (!obj || !ue::IsValid(obj)) {
        QD_INFO(kTag, "event {} for {}: not loaded here, skipped", FunctionName(kMirrored[index].path), path);
        return;
    }
    if (flags & kMirrorChefEnd) {
        const refl::BoolBit evBit = refl::FindBool(obj->Class, "EventActive");
        if (evBit.offset < 0 || !ReadBoolProp(obj, evBit)) {
            QD_INFO(kTag, "event EndEvent for {}: EventActive is false, skipped", path);
            return;
        }
    }
    SDK::UFunction* fn = ue::FindFunction(obj, FunctionName(kMirrored[index].path));
    if (!fn) return;
    alignas(16) uint8_t parms[512] = {};   // DoTrigger has none; BeginCutscene's "Ended" delegate stays unbound
    const bool prevReplaying = s.replaying;
    const bool prevReplayingChef = s.replayingChef;
    s.replaying = true;
    if (flags & kMirrorChefEnd) s.replayingChef = true;
    s.replayed[obj] = util::NowSec();
    ue::CallFunction(obj, fn, parms);
    s.replayingChef = prevReplayingChef;
    s.replaying = prevReplaying;
    QD_INFO(kTag, "ran {} on {}", FunctionName(kMirrored[index].path), path);
}

// ------------------------------------------------------------------ diff / send

void Flags(const Snapshot& from, const Snapshot* minus, std::vector<net::FlagValue>& out) {
    for (auto& [g, p] : from.items) {   // before the states: a holder's state restores with what it holds
        if (minus) {
            auto it = minus->items.find(g);
            if (it != minus->items.end() && it->second == p) continue;
        }
        out.push_back({GuidKey(g, 'i') + p, 0});
    }
    for (auto& [g, v] : from.states) {
        if (minus) {
            auto it = minus->states.find(g);
            if (it != minus->states.end() && it->second == v) continue;
        }
        out.push_back({GuidKey(g), v});
    }
    for (auto& [n, v] : from.named) {
        if (minus) {
            auto it = minus->named.find(n);
            if (it != minus->named.end() && it->second == v) continue;
        }
        out.push_back({"n" + n, v});
    }
    for (auto& p : from.visited)
        if (!minus || !minus->visited.count(p)) out.push_back({"v" + p, 1});
    for (auto& p : from.teleporters)
        if (!minus || !minus->teleporters.count(p)) out.push_back({"t" + p, 1});
    if (!from.lastCheckpoint.empty() && (!minus || minus->lastCheckpoint != from.lastCheckpoint))
        out.push_back({"c" + from.lastCheckpoint, 1});
    if (!from.savePoint.empty() && (!minus || minus->savePoint != from.savePoint))
        out.push_back({"s" + from.savePoint, 1});
}

void Remember(Snapshot& k, const std::string& name, int32_t value) {
    if (name.size() < 2) return;
    const std::string key = name.substr(1);
    switch (name[0]) {
        case 'g': { Guid g{}; if (ParseGuid(key, g)) k.states[g] = value; break; }
        case 'n': k.named[key] = value; break;
        case 'i': { Guid g{}; if (key.size() >= 32 && ParseGuid(key.substr(0, 32), g)) k.items[g] = key.substr(32); break; }
        case 'v': k.visited.insert(key); break;
        case 't': k.teleporters.insert(key); break;
        case 'c': k.lastCheckpoint = key; break;
        case 's': k.savePoint = key; break;
        case 'x': { Guid g{}; if (ParseGuid(key, g)) S().taken.insert(g); break; }
        default: break;
    }
}

constexpr const char* kRequestMarker = "q!";   // a client asks for the whole world again
constexpr const char* kResetMarker = "r!";   // first entry of a full state: replace, do not merge
constexpr double kWipeWaitSec = 40.0;
constexpr double kAdoptSec = 6.0;               // see adoptUntil
constexpr double kAdoptAfterReloadSec = 90.0;          // a client waits this long for the host's save after a game over

// The whole shared world as entries: everything known plus the pickups already taken. reset: the receiver replaces its
// shared world with this one (game over) instead of merging.
std::vector<net::FlagValue> FullState(bool reset) {
    auto& s = S();
    std::vector<net::FlagValue> all;
    if (reset) all.push_back({kResetMarker, 0});
    Flags(s.known, nullptr, all);
    for (const Guid& g : s.taken) all.push_back({GuidKey(g, 'x'), 0});
    return all;
}

// Sends entries in chunks: to one slot, or (kEveryone) to everyone (a client: to the host).
constexpr int kEveryone = -1;
void SendChunks(const std::vector<net::FlagValue>& flags, bool full, int toSlot) {
    size_t i = 0;
    do {
        net::MsgWorldFlags m;
        m.full = full && i == 0;
        const size_t end = (std::min)(flags.size(), i + kFlagsPerMsg);
        m.flags.assign(flags.begin() + i, flags.begin() + end);
        const auto bytes = net::Encode(m);
        if (toSlot == kEveryone) coop::Broadcast(net::Channel::Reliable, bytes);
        else coop::SendToSlot(static_cast<uint8_t>(toSlot), net::Channel::Reliable, bytes);
        i = end;
    } while (i < flags.size());
}

// Entries of `known` that the local save does not show (yet): received while nothing could write them, or lost when
// the game reloaded the save from disk (death). Known wins.
// onlyMissing: leave entries alone that exist locally with another value (that is a local change about to be sent).
void Reassert(SDK::UFS_SaveSlot_C* save, const Snapshot& cur, bool onlyMissing) {
    auto& s = S();
    std::vector<net::FlagValue> missing;
    Flags(s.known, &cur, missing);
    int applied = 0;
    for (auto& f : missing) {
        if (onlyMissing && f.name.size() > 1) {
            const std::string key = f.name.substr(1);
            Guid g{};
            if (f.name[0] == 'g' && ParseGuid(key, g) && cur.states.count(g)) continue;
            if (f.name[0] == 'n' && cur.named.count(key)) continue;
            if (f.name[0] == 'i' && key.size() >= 32 && ParseGuid(key.substr(0, 32), g) && cur.items.count(g)) continue;
            if (f.name[0] == 'c' || f.name[0] == 's') continue;
        }
        if (ApplyEntry(save, f.name, f.value)) ++applied;
    }
    for (const Guid& g : s.taken) {
        bool here = cur.drops.count(g) > 0;
        if (!here)
            if (auto it = s.live.find(g); it != s.live.end() && !it->second.empty()) here = true;
        if (here && ApplyTaken(save, g)) ++applied;
    }
    if (applied) {
        s.trimDue = true;
        QD_INFO(kTag, "re-applied {} shared entries to the local save", applied);
    }
}

bool SyncSessionFlag();

void OnWorldFlags(uint8_t fromSlot, const uint8_t* data, size_t size) {
    auto& s = S();
    net::MsgWorldFlags m;
    if (!net::Decode(data, size, m)) return;
    if (!coop::IsHost() && fromSlot != 0) return;
    SyncSessionFlag();
    const bool host = coop::IsHost();
    if (host && !m.flags.empty() && m.flags.front().name == kRequestMarker) {   // a client asks for everything again
        const auto all = FullState(false);
        SendChunks(all, true, fromSlot);
        QD_INFO(kTag, "slot {} asked for the whole world: sent {} entries", fromSlot, all.size());
        return;
    }
    if (m.full && !host) {
        s.haveFull = true;
        s.fullAt = util::NowSec();
        s.adoptUntil = util::NowSec() + kAdoptSec;
        s.localDirty = true;   // compare at once: what this save holds beyond the host's world is kept, not sent
    }
    SDK::UFS_SaveSlot_C* save = ActiveSave();
    if (save) {
        // without the BeginPlay hook the index is only as fresh as its last scan: once per frame at most
        if (!hooks::ScriptHooksComplete() && s.indexBuiltTick != s.tickNo) s.rescanDue = true;
        EnsureIndex();
    }
    int applied = 0;
    if (!host && !m.flags.empty() && m.flags.front().name == kResetMarker) {
        s.known = Snapshot{};
        s.taken.clear();
        s.pendingChefEvent.clear();
        s.wiped = false;
        QD_INFO(kTag, "game over: the world is the host's save again");
    }
    for (auto& f : m.flags) {
        if (f.name == kResetMarker) continue;
        if (!f.name.empty() && f.name[0] == 'e') {   // an event: run it once, never remembered
            RunEvent(f.name);
            continue;
        }
        Remember(s.known, f.name, f.value);   // even when it cannot be written now: Reassert catches up
        if (save && ApplyEntry(save, f.name, f.value)) ++applied;
        else s.pending = true;
    }
    if (save && applied) s.trimDue = true;   // trims what the restores appended (the ticker, once per frame)
    if (host) coop::RelayExcept(fromSlot, net::Channel::Reliable, net::Encode(m));
    QD_INFO(kTag, "{} entries from slot {}{} ({} applied)", m.flags.size(), fromSlot, m.full ? " (full state)" : "", applied);
}

// Session start / end. Called from the ticker and from the message handler: the host's full state can arrive before
// this machine's ticker has noticed the session, and must not be wiped by that notice afterwards.
bool SyncSessionFlag() {
    auto& s = S();
    const bool in = coop::InSession();
    if (in != s.inSession) {
        s.inSession = in;
        s.known = Snapshot{};
        s.haveFull = false;
        s.lastSave = nullptr;
        s.pending = false;
        s.taken.clear();
        s.dropsSeen.clear();
        s.pendingChefEvent.clear();
        s.pollIn = 0;
        s.periodicIn = 0;
        s.localDirty = true;
        if (in) QD_INFO(kTag, "session started as {}", coop::IsHost() ? "host" : "client");
    }
    return in;
}

void Tick(float dt) {
    auto& s = S();
    ++s.tickNo;
    if (!SyncSessionFlag()) {
        s.eventsOut.clear();
        return;
    }
    if (!s.eventsOut.empty()) {
        std::vector<net::FlagValue> ev;
        for (auto& e : s.eventsOut) ev.push_back({e, 0});
        s.eventsOut.clear();
        SendChunks(ev, false, kEveryone);
        QD_INFO(kTag, "sent {} event(s), first {}", ev.size(), ev.front().name);
    }
    if (!s.heldRestores.empty()) {
        std::erase_if(s.heldRestores, [](SDK::ASavableActor_C* a) {
            if (!ue::IsValid(a)) return true;
            auto* el = static_cast<SDK::AElevator_Base_C*>(a);
            if (el->Running || el->ActivelyMoving) return false;
            CallRestore(a);
            QD_INFO(kTag, "lift {} stopped: saved state restored", ue::Name(a));
            return true;
        });
    }
    if (s.trimDue) {
        s.trimDue = false;
        for (auto& [g, refs] : s.live)
            for (const LiveRef& r : refs)
                if (ue::IsValid(r.actor)) TrimSaveData(r.actor);
    }
    s.pollIn -= dt;
    s.periodicIn -= dt;
    s.rescanIn -= dt;
    // a hooked writer ran: compare now; otherwise only look at the save four times a second
    if (!s.localDirty && s.pollIn > 0) return;
    const bool cadence = s.pollIn <= 0;
    if (cadence) s.pollIn = kPollSec;
    const bool hooked = hooks::ScriptHooksComplete();

    SDK::UFS_SaveSlot_C* save = ActiveSave();
    if (!save || !ue::LocalCharacter()) {
        s.localDirty = false;
        return;
    }
    const bool host = coop::IsHost();
    SDK::UWorld* world = ue::World();
    const bool reloaded = save != s.lastSave || world != s.lastWorld;
    if (reloaded) {
        s.quietUntil = util::NowSec() + 5.0;
        if (world != s.lastWorld) s.paths.clear();
    }
    // a client's reload soon after the host's world arrived (a game over) brings back its own file: adopt again. Only
    // a reload from the file (a new save object) or a party wipe: a rest at a checkpoint reloads the level with the
    // same save, and adopting then kept the client's new checkpoint from the host (lab: client_checkpoint).
    if (reloaded && !host && (save != s.lastSave || s.wiped) && util::NowSec() - s.fullAt < kAdoptAfterReloadSec)
        s.adoptUntil = util::NowSec() + kAdoptSec;
    // the safety net: the hooks do not see every writer (and GUIDs set after BeginPlay need a fresh index)
    const bool periodic = reloaded || s.periodicIn <= 0;
    if (periodic) {
        s.periodicIn = hooked ? kSafetySec : kIndexSec;
        s.indexDirty = true;
        if (reloaded || !hooked || s.rescanIn <= 0) {
            s.rescanDue = true;
            s.rescanIn = kRescanSec;
        }
    }
    if (cadence || periodic) EnsureIndex();
    if (cadence && !s.pendingChefEvent.empty()) {
        auto doneIt = s.known.named.find("ChefCrowDropoffEventComplete");
        auto kitIt = s.known.named.find("PlayerReachedKitchen");
        if ((doneIt != s.known.named.end() && doneIt->second > 0) ||
            (kitIt != s.known.named.end() && kitIt->second > 0)) {
            s.pendingChefEvent.clear();
        } else if (SDK::UObject* obj = ue::FindObject(s.pendingChefEvent); RunChefStart(obj)) {
            QD_INFO(kTag, "ran deferred Activate(StartTrigger) on {}", s.pendingChefEvent);
            s.pendingChefEvent.clear();
        }
    }
    if (s.takenCheckDue) {
        s.takenCheckDue = false;
        if (!s.taken.empty()) RemoveTakenPickups();
    }
    // with the hooks a full read of the save is only needed when something can have changed
    const bool changed = s.localDirty || periodic || s.pending || !hooked;
    s.localDirty = false;
    if (!changed) return;
    Snapshot cur = Read(save);

    if (s.wiped && util::NowSec() - s.wipedAt > kWipeWaitSec) s.wiped = false;
    if (host && reloaded && s.wiped && s.lastSave != nullptr) {
        // game over: the reloaded save is the world again (a chest looted since the save is closed again)
        s.wiped = false;
        s.known = cur;
        s.taken.clear();
        s.pendingChefEvent.clear();
        s.dropsSeen = cur.drops;
        const auto all = FullState(true);
        SendChunks(all, true, kEveryone);
        QD_INFO(kTag, "game over: the reloaded save is the world for everyone ({} entries)", all.size());
        s.lastSave = save;
        s.lastWorld = world;
        return;
    }
    if (!host && s.wiped) {
        // game over on a client: its own reload must not bring back the old shared world, and it says nothing
        // until the host's save arrives
        s.lastSave = save;
        s.lastWorld = world;
        s.dropsSeen = cur.drops;
        return;
    }
    if (host && s.lastSave == nullptr) {
        s.known = cur;   // the host's world is the session's starting point
        // a new round (or the session's first look): everyone gets this world in full
        const auto all = FullState(false);
        SendChunks(all, true, kEveryone);
        QD_INFO(kTag, "sent the full world state ({} entries) to everyone", all.size());
    } else if (reloaded || s.pending || periodic) {
        // new save object (death reload), entries that arrived while nothing could write them, or a periodic check
        EnsureIndex();
        Reassert(save, cur, !(reloaded || s.pending));
        s.pending = false;
        cur = Read(save);
    }
    s.lastSave = save;
    s.lastWorld = world;
    if (!host && !s.haveFull) {   // a client says nothing before it has the host's world
        s.dropsSeen = cur.drops;
        return;
    }

    std::vector<net::FlagValue> diff;
    Flags(cur, &s.known, diff);
    // a drop whose save entry went away while the save stayed the same object was picked up here
    if (!reloaded)
        for (const Guid& g : s.dropsSeen)
            if (!cur.drops.count(g) && !s.taken.count(g)) {
                s.taken.insert(g);
                diff.push_back({GuidKey(g, 'x'), 0});
            }
    s.dropsSeen = cur.drops;
    if (diff.empty()) return;
    if (!host && util::NowSec() < s.adoptUntil) {
        for (auto& f : diff) Remember(s.known, f.name, f.value);
        QD_INFO(kTag, "kept {} entries of this player's own save out of the host's world (joined or game over)", diff.size());
        return;
    }
    // An entry that differs from `known` right after a reload is the reload, not a player's action: known wins and
    // Reassert has just rewritten it. What still differs now is local progress.
    for (auto& f : diff) Remember(s.known, f.name, f.value);
    SendChunks(diff, false, kEveryone);
    QD_INFO(kTag, "sent {} changed entries, first {}", diff.size(), diff.front().name);
}

void OnMember(const coop::Member& m, bool joined) {
    if (m.isLocal || !joined || !coop::IsHost()) return;
    auto& s = S();
    SyncSessionFlag();
    if (SDK::UFS_SaveSlot_C* save = ActiveSave(); save && s.lastSave == nullptr) {
        s.known = Read(save);
        s.lastSave = save;
        s.lastWorld = ue::World();
    }
    const auto all = FullState(false);
    SendChunks(all, true, m.slot);
    QD_INFO(kTag, "sent the full world state ({} entries) to slot {}", all.size(), m.slot);
}

// A hooked game writer ran: the save changed here (unless the write is one of ours).
void MarkLocalChange(hooks::CallInfo&) {
    auto& s = S();
    if (s.applying == 0) s.localDirty = true;
}

}  // namespace

bool WorldSyncReplaying() { return S().replaying; }

bool WorldSyncPickupTaken(const void* pickup) {
    auto& s = S();
    if (!pickup || s.taken.empty() || !ue::IsValid(static_cast<const SDK::UObject*>(pickup))) return false;
    auto* a = static_cast<const SDK::ASavableActor_C*>(pickup);
    if (!a->IsA(SDK::ASavableActor_C::StaticClass())) return false;
    for (const SDK::FGuid& g : a->GUIDs)
        if (s.taken.count(ToGuid(g))) return true;
    return false;
}

std::string WorldSyncPickupKey(const void* pickup) {
    if (!pickup || !ue::IsValid(static_cast<const SDK::UObject*>(pickup))) return {};
    auto* a = static_cast<const SDK::ASavableActor_C*>(pickup);
    if (!a->IsA(SDK::ASavableActor_C::StaticClass()) || a->GUIDs.Num() < 1) return {};
    return GuidKey(ToGuid(a->GUIDs[0]), 'p');
}

void WorldSyncRequestFull() {
    if (!coop::InSession() || coop::IsHost()) return;
    net::MsgWorldFlags m;
    m.flags.push_back({kRequestMarker, 0});
    coop::Broadcast(net::Channel::Reliable, net::Encode(m));
    QD_INFO(kTag, "asked the host for the whole world again");
}

void WorldSyncPartyWiped() {
    auto& s = S();
    if (!coop::InSession()) return;
    s.wiped = true;
    s.wipedAt = util::NowSec();
    QD_INFO(kTag, "game over for the party: the next reload is the host's save");
}

void WorldSyncNewRound() {
    auto& s = S();
    s.known = Snapshot{};
    s.haveFull = false;
    s.lastSave = nullptr;
    s.lastWorld = nullptr;
    s.pending = false;
    s.taken.clear();
    s.dropsSeen.clear();
    s.eventsOut.clear();
    s.pendingChefEvent.clear();
    s.pollIn = 0;
    s.periodicIn = 0;
    s.localDirty = true;
    QD_INFO(kTag, "new round: the last game's shared world is forgotten");
}

bool WorldSyncReplayedRecently(const void* obj, double seconds) {
    auto& s = S();
    const double now = util::NowSec();
    std::erase_if(s.replayed, [&](const auto& kv) { return now - kv.second > 60.0; });
    auto it = s.replayed.find(obj);
    return it != s.replayed.end() && now - it->second <= seconds;
}

void WorldSyncInit() {
    auto& s = S();
    if (s.inited) return;
    s.inited = true;
    coop::On(net::MsgType::WorldFlags, &OnWorldFlags);
    coop::AddMemberListener(&OnMember);
    auto& ids = s.hookIds;
    for (size_t i = 0; i < kMirroredCount; ++i)
        ids.push_back(hooks::AddPre(kMirrored[i].path, [i](hooks::CallInfo& ci) {
            QueueEvent(i, ci.object);
            return false;
        }));
    // local changes, the moment the game writes them
    for (const char* fn : {kFnSaveIndex, kFnSaveNamed, kFnSaveDrop, kFnDeleteDrop}) ids.push_back(hooks::AddPost(fn, &MarkLocalChange));
    // the index follows savable actors as they begin and end play (level streaming, spawned loot)
    ids.push_back(hooks::AddPost(kFnBeginPlay, [](hooks::CallInfo& ci) {
        if (!ci.object) return;
        auto& st = S();
        st.actors.insert(static_cast<SDK::ASavableActor_C*>(ci.object));
        st.indexDirty = true;
    }));
    ids.push_back(hooks::AddPre(kFnEndPlay, [](hooks::CallInfo& ci) {
        if (!ci.object) return false;
        auto& st = S();
        if (st.actors.erase(static_cast<SDK::ASavableActor_C*>(ci.object))) st.indexDirty = true;
        return false;
    }));
    s.ticker = gamethread::AddTicker("worldsync", [](float dt) { Tick(dt); });
    QD_INFO(kTag, "initialized");
}

void WorldSyncShutdown() {
    auto& s = S();
    if (!s.inited) return;
    for (hooks::HookId id : s.hookIds) hooks::Remove(id);
    s.hookIds.clear();
    if (s.ticker) {
        gamethread::RemoveTicker(s.ticker);
        s.ticker = 0;
    }
    s.inited = false;
}

}  // namespace qd::sync
