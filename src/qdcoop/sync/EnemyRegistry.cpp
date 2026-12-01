// QD Coop — enemy sync: enemy ids and the id map (spawners, placed enemies, boss adds), reflection helpers, queries. See EnemySync.h / EnemyInternal.h.
#include "qdcoop/sync/EnemyInternal.h"

namespace qd::sync::enemy {

// ------------------------------------------------------------------ reflection helpers

SDK::UFunction* Fn(SDK::UObject* obj, const char* name) {
    if (!Valid(obj) || !obj->Class) return nullptr;
    auto& cache = S().fnCache;
    const FnKey key{obj->Class, name};
    if (auto it = cache.find(key); it != cache.end()) {
        if (!it->second || Valid(it->second)) return it->second;
    }
    SDK::UFunction* f = ue::FindFunction(obj, name);
    if (!f) QD_WARN(kTag, "function '{}' not found on {}", name, ue::ClassName(obj));
    cache[key] = f;
    return f;
}

void RefreshClasses() {
    auto& c = S().cls;
    if (!Valid(c.enemyBase)) c.enemyBase = ue::FindClass(kEnemyBaseClass);
    if (!Valid(c.spawner)) c.spawner = ue::FindClass(kSpawnerClass);
}

bool LocalDead(SDK::ACharacter* ch) {
    return IsFsPlayer(ch) && (static_cast<SDK::AFS_PlayerChar_C*>(ch)->IsDead || PartyLocalDowned());
}

float QueryMaxHp(SDK::AEnemyBase_C* en) {
    SDK::Params::EnemyBase_C_GetMaxHP p{};
    if (!Call(en, "GetMaxHP", p)) return 0;
    return std::isfinite(p.HP_0) ? p.HP_0 : 0;
}

// Local GetMaxHP, refreshed at most once a second.
float CachedMaxHp(Entry& e, SDK::AEnemyBase_C* en, double now) {
    if (now - e.maxHpAt > kMaxHpRefreshSec) {
        e.maxHpAt = now;
        e.maxHp = QueryMaxHp(en);
    }
    return e.maxHp;
}

void WatchBars() { S().barWatchUntil = util::NowSec() + kBarWatchSec; }

void KillEnemy(SDK::AEnemyBase_C* en, bool noRewards, bool suppressSound) {
    if (!Valid(en) || en->bDead) return;
    WatchBars();   // its small health bar may stay up (TickEnemyBars)
    SDK::Params::EnemyBase_C_Kill p{};
    p.NoRewards = noRewards;
    p.SupressDeathSound = suppressSound;
    Call(en, "Kill", p);
}

bool IsPreview(const SDK::AEnemyBase_C* en) {
    return en->bSpawnerPreviewInstance || en->BestiaryInstance || en->TempEnemyInstance;
}

// Ownership rule 2 on a live, locally simulated enemy (SDK: AFS_EnemyCharacterBase).
bool EngagedLive(const SDK::AEnemyBase_C* en) { return en->bAggrod || en->bIsChasing || en->bIsAttacking; }

// ------------------------------------------------------------------ ids / map

uint64_t SpawnerId(SDK::AEnemySpawner_C* sp) {
    auto& s = S();
    if (auto it = s.spawnerIds.find(sp); it != s.spawnerIds.end()) return it->second;
    uint64_t id = 0;
    SDK::Params::EnemySpawner_C_GetSaveGUID p{};
    if (Call(sp, "GetSaveGUID", p)) {
        const SDK::FGuid& g = p.Output;
        if (g.A | g.B | g.C | g.D) id = ue::Fnv1a64(std::string_view(reinterpret_cast<const char*>(&g), sizeof(g)));
    }
    if (!id) id = ue::Fnv1a64(ue::PathName(sp));
    if (auto o = s.idOwner.find(id); o != s.idOwner.end() && o->second != sp &&
                                     Valid(static_cast<const SDK::UObject*>(o->second))) {
        const uint64_t alt = ue::Fnv1a64(ue::PathName(sp));
        QD_WARN(kTag, "duplicate spawner GUID id {:016X} ({}), using its path hash {:016X}", id, ue::Name(sp), alt);
        id = alt;
    }
    s.idOwner[id] = sp;
    s.spawnerIds[sp] = id;
    return id;
}

// Id of a second same-class enemy of one spawner: the same on every machine.
uint64_t TwinId(uint64_t spawnerId) {
    const uint64_t v[2] = {spawnerId, 0x7477696E7477696EULL};
    return ue::Fnv1a64(std::string_view(reinterpret_cast<const char*>(v), sizeof(v)));
}

// True when the entry now points at a different enemy actor than before (respawn / first sight).
bool AttachEnemy(Entry& e, SDK::AEnemyBase_C* en) {
    bool changed = false;
    if (e.enemy != en) {
        if (e.controlled) ReleaseControl(e);
        e.enemy = en;
        e.prevStaggered = false;
        e.maxHp = 0;
        e.maxHpAt = -100;
        e.clientMaxAt = -100;
        e.lastAttackIdx = -1;
        if (en->bDead) e.diedSentFor = en;   // already dead when we first saw it: never report it as a fresh kill
        changed = true;
    }
    e.seenEnemy = true;
    return changed;
}

// The path-hash id of a placed enemy. Hashing its path name costs a string per actor per rebuild, so the id is kept
// for as long as the same actor is seen.
uint64_t PlacedId(SDK::AEnemyBase_C* en) {
    auto& ids = S().pathIds;
    if (auto it = ids.find(en); it != ids.end() && it->second.index == en->Index && it->second.name == en->Name)
        return it->second.id;
    const uint64_t id = ue::Fnv1a64(ue::PathName(en));
    ids[en] = PathId{en->Index, en->Name, id};
    return id;
}

void Rebuild(double now) {
    auto& s = S();
    RefreshClasses();
    auto& spawners = s.scratchSpawners;
    auto& enemies = s.scratchEnemies;
    spawners.clear();
    enemies.clear();
    if (s.cls.spawner) ActorsOfClass(s.cls.spawner, spawners);
    if (s.cls.enemyBase) ActorsOfClass(s.cls.enemyBase, enemies);

    for (auto& [id, e] : s.entries) e.seenSpawner = e.seenEnemy = false;
    std::unordered_map<const void*, uint64_t> byEnemy, bySpawner;
    std::vector<uint64_t> newActors;   // host: an owned-by-a-client entry got a new enemy actor (respawn on the host)

    for (SDK::AActor* a : spawners) {
        auto* sp = static_cast<SDK::AEnemySpawner_C*>(a);
        if (!Valid(sp)) continue;
        const uint64_t id = SpawnerId(sp);
        Entry& e = s.entries[id];
        e.id = id;
        e.spawner = sp;
        e.seenSpawner = true;
        bySpawner[sp] = id;
        SDK::AEnemyBase_C* m = sp->CurrentManagedEnemy;
        if (Valid(m) && !IsPreview(m) && !byEnemy.contains(m)) {
            if (AttachEnemy(e, m)) newActors.push_back(id);
            byEnemy[m] = id;
        }
    }
    for (SDK::AActor* a : enemies) {
        auto* en = static_cast<SDK::AEnemyBase_C*>(a);
        // 1.6.11: a dead enemy keeps its id while its actor is there. Its loot is rolled at the end of its death, and
        // an enemy that is not a spawner's (Star Lizards) had left this map by then: the roll counted as "not an
        // enemy" and every machine rolled its own loot sack (play test: one sack on the host, two on the friend).
        if (Valid(en) && en->bDead && !byEnemy.contains(en))
            if (auto old = s.byEnemy.find(en); old != s.byEnemy.end()) {
                byEnemy[en] = old->second;
                continue;
            }
        if (!Valid(en) || IsPreview(en) || en->bDead || byEnemy.contains(en)) continue;
        uint64_t id = 0;
        if (Valid(en->OwningSpawner)) {
            if (auto it = bySpawner.find(en->OwningSpawner); it != bySpawner.end()) {
                const Entry& owner = s.entries[it->second];
                if (!owner.seenEnemy) id = it->second;   // spawner already holds another enemy -> separate id
                else if (s.active && !s.isHost && now - owner.forcedAt < kDupCleanSec && Valid(owner.enemy) &&
                         !owner.enemy->bDead) {
                    // 1.0.5: our forced respawn and the spawner's own attempt both produced an enemy. The spawner
                    // manages one; the other would be a copy nobody syncs.
                    QD_INFO(kTag, "{:016X}: second copy {} after a forced respawn, removed", it->second, ue::Name(en));
                    en->K2_DestroyActor();
                    continue;
                } else if (Valid(owner.enemy) && owner.enemy->Class == en->Class) {
                    // a second enemy of the spawner's class (a spawn-on-Activate spawner that had also been told to
                    // respawn): an id derived from the spawner's, not from the actor's runtime name, which differs
                    // per machine
                    const uint64_t twin = TwinId(it->second);
                    auto tw = s.entries.find(twin);
                    if (tw == s.entries.end() || !Valid(tw->second.enemy) || tw->second.enemy == en ||
                        tw->second.enemy->bDead || !byEnemy.contains(tw->second.enemy))
                        id = twin;
                }
            }
        }
        if (!id) {
            // placed enemies: path names match across machines; a boss's add copied from its owner: the owner's id
            auto al = s.aliases.find(en);
            id = al != s.aliases.end() ? al->second : PlacedId(en);
        }
        Entry& e = s.entries[id];
        e.id = id;
        if (AttachEnemy(e, en)) newActors.push_back(id);
        byEnemy[en] = id;
    }

    for (auto it = s.entries.begin(); it != s.entries.end();) {
        Entry& e = it->second;
        if (!e.seenSpawner) e.spawner = nullptr;
        if (!e.seenEnemy) {
            if (e.controlled) ReleaseControl(e);
            e.enemy = nullptr;
        }
        if (Valid(e.enemy) && !e.controlled && e.mobileFor != e.enemy)
            if (SDK::UCharacterMovementComponent* cm = e.enemy->CharacterMovement;
                Valid(cm) && cm->MovementMode != SDK::EMovementMode::MOVE_None)
                e.mobileFor = e.enemy;
        if (!e.spawner && !e.enemy && now - e.seenAt > kEntryStaleSec) {
            it = s.entries.erase(it);
            continue;
        }
        ++it;
    }
    s.byEnemy.swap(byEnemy);
    for (auto it = s.pathIds.begin(); it != s.pathIds.end();)
        it = s.byEnemy.contains(it->first) ? std::next(it) : s.pathIds.erase(it);
    s.whalekingHere = false;
    for (const auto& [en, id] : s.byEnemy)
        if (IsWhaleking(static_cast<SDK::AEnemyBase_C*>(const_cast<void*>(en)))) s.whalekingHere = true;

    for (auto it = s.spawnerIds.begin(); it != s.spawnerIds.end();)
        it = Valid(static_cast<const SDK::UObject*>(it->first)) ? std::next(it) : s.spawnerIds.erase(it);
    for (auto it = s.spawnerAllowUntil.begin(); it != s.spawnerAllowUntil.end();)
        it = now < it->second ? std::next(it) : s.spawnerAllowUntil.erase(it);

    if (s.active) {
        bool changed = false;
        for (auto& [id, e] : s.entries)
            if (Valid(e.enemy) && !e.enemy->bDead) changed |= NoteEnemyTier(e.enemy, e.bossBar);
        if (changed) ApplyScaling("new enemy data");
    }

    // Host: a fresh actor on the host (respawn, rest, host reload) restarts that enemy under the host. No alignment:
    // the old owner's last snapshot describes the previous life of the enemy.
    if (s.active && s.isHost)
        for (uint64_t id : newActors)
            if (OwnerOf(id).slot != 0) HostSetOwner(id, 0, "刷新", false);
}

bool IsWhaleking(SDK::AEnemyBase_C* en) {
    auto& cache = S().whaleClass;
    const void* cls = en->Class;
    if (auto it = cache.find(cls); it != cache.end()) return it->second;
    std::string n = ue::ClassName(en);
    for (char& c : n) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    const bool whale = n.find("whaleking") != std::string::npos;
    if (cache.size() > 256) cache.clear();
    cache[cls] = whale;
    return whale;
}

}  // namespace qd::sync::enemy

namespace qd::sync {

using namespace enemy;

// ------------------------------------------------------------------ public

bool RemotePlayerInfo(uint8_t slot, bool& dead, bool& sameArea) {
    uint16_t area = 0;
    if (!RemoteFresh(slot, util::NowSec(), dead, area)) return false;
    sameArea = area == LocalAreaId();
    return true;
}

uint16_t LocalAreaId() { return AreaIdFor(ue::World()); }

bool EnemyWhalekingHere() { return S().whalekingHere; }

uint64_t EnemyIdOfActor(const SDK::AActor* actor) {
    auto& s = S();
    if (auto it = s.byEnemy.find(actor); it != s.byEnemy.end()) return it->second;
    if (auto it = s.spawnerIds.find(actor); it != s.spawnerIds.end()) return it->second;   // loot dropped by a spawner
    return 0;
}

SDK::AActor* EnemyActorOfId(uint64_t id) {
    auto& s = S();
    auto it = s.entries.find(id);
    if (it == s.entries.end() || !Valid(it->second.enemy)) return nullptr;
    return it->second.enemy;
}

bool EnemyOwnedHere(uint64_t id) { return IsMine(id); }

// 1.6.15: an enemy within `cm` of a player (any machine's) is chasing or attacking: a fight is going on (no autosave)
bool EnemySyncFightNear(float cm) {
    auto& s = S();
    if (!s.active) return false;
    std::vector<SDK::FVector> players;
    if (SDK::ACharacter* ch = ue::LocalCharacter(); ch && ue::IsValid(ch)) players.push_back(ch->K2_GetActorLocation());
    for (const Cand& c : s.cands) players.push_back(c.pos);
    for (const auto& [id, e] : s.entries) {
        SDK::AEnemyBase_C* en = Valid(e.enemy) ? e.enemy : nullptr;
        if (!en || en->bDead || !(en->bAggrod || en->bIsChasing || en->bIsAttacking)) continue;
        const SDK::FVector at = en->K2_GetActorLocation();
        for (const SDK::FVector& p : players)
            if (Dist(at, p) <= cm) return true;
    }
    return false;
}

uint64_t EnemyIdForNewActor(const SDK::AActor* actor) { return actor ? ue::Fnv1a64(ue::PathName(actor)) : 0; }

void EnemySyncAlias(const SDK::AActor* actor, uint64_t id) {
    auto& s = S();
    if (!actor || !id) return;
    if (s.aliases.size() > 512)
        for (auto it = s.aliases.begin(); it != s.aliases.end();)
            it = Valid(static_cast<const SDK::UObject*>(it->first)) ? std::next(it) : s.aliases.erase(it);
    s.aliases[actor] = id;
}

bool EnemyIsBossLike(uint64_t id) {
    auto& s = S();
    auto it = s.entries.find(id);
    if (it == s.entries.end() || !Valid(it->second.enemy)) return false;
    return IsBossLike(it->second, it->second.enemy);
}

void ActorsOfClass(SDK::UClass* cls, std::vector<SDK::AActor*>& out) {
    out.clear();
    SDK::UWorld* world = ue::World();
    if (!world || !Valid(cls)) return;
    // GetAllActorsOfClass does OutActors.Reset() + Add(): with spare capacity it never reallocates, so the engine
    // writes straight into this buffer and nothing engine-allocated is left behind per call.
    static SDK::AActor** buffer = static_cast<SDK::AActor**>(std::malloc(sizeof(SDK::AActor*) * kActorBufferCap));
    if (!buffer) return;
    SDK::UObject* lib = SDK::UGameplayStatics::GetDefaultObj();
    static SDK::UFunction* fn = nullptr;
    if (!Valid(fn)) fn = ue::FindFunction(lib, "GetAllActorsOfClass");
    if (!fn) return;
    SDK::Params::GameplayStatics_GetAllActorsOfClass p{};
    p.WorldContextObject = world;
    p.ActorClass = cls;
    p.OutActors = UC::TArray<SDK::AActor*>(buffer, 0, kActorBufferCap);
    ue::CallFunction(lib, fn, &p);
    if (p.OutActors.GetDataPtr() != buffer) {
        QD_ERROR(kTag, "GetAllActorsOfClass reallocated the output buffer ({} actors) — results dropped", p.OutActors.Num());
        return;
    }
    const int n = std::clamp(p.OutActors.Num(), 0, kActorBufferCap);
    out.assign(buffer, buffer + n);
}

}  // namespace qd::sync
