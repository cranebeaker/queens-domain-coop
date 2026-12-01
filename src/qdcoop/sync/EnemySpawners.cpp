// QD Coop — enemy sync: spawners: clients wait for the host, boss resets held while another player fights, respawns. See EnemySync.h / EnemyInternal.h.
#include "qdcoop/sync/EnemyInternal.h"

namespace qd::sync::enemy {

// ------------------------------------------------------------------ spawners

// Lane B: a boss fight another living player is still in. The spawner's boss is alive and a remote player stands
// within kBossLockRange of it (or of the spawner, before the boss has moved). Every reset path of a boss spawner
// runs on one machine for that machine's own player only: the host resting, teleporting or dying (PlayerTeleported ->
// PlayerTeleportedOutOfBossArena), or its heartbeat finding the host far away (Reset). Each of those destroyed the
// boss and spawned it again at full health while the other player was fighting it.
bool OtherPlayerInBossFight(const SDK::UObject* spawner, const char** why) {
    auto& s = S();
    auto no = [&](const char* w) { if (why) *why = w; return false; };
    if (!s.active || !spawner) return no("no session");
    auto si = s.spawnerIds.find(spawner);
    if (si == s.spawnerIds.end()) return no("spawner not known");
    auto ei = s.entries.find(si->second);
    if (ei == s.entries.end()) return no("no entry");
    Entry& e = ei->second;
    SDK::AEnemyBase_C* en = Valid(e.enemy) ? e.enemy : nullptr;
    // just after a reset the spawner holds a new boss before our entry is attached to it: ask the spawner
    if (!en) {
        SDK::AEnemyBase_C* m = static_cast<const SDK::AEnemySpawner_C*>(spawner)->CurrentManagedEnemy;
        if (Valid(m)) en = m;
    }
    if (!en) return no("no boss");
    if (en->bDead) return no("boss dead");
    if (!IsBossLike(e, en)) return no("not a boss");
    const SDK::FVector at = en->K2_GetActorLocation();
    const SDK::FVector home = static_cast<const SDK::AActor*>(spawner)->K2_GetActorLocation();
    if (PlayerNear(at, kBossLockRange, s.localSlot) || PlayerNear(home, kBossLockRange, s.localSlot)) return true;
    // Lane B5: a remote player missing from the list right now is still in the fight (see UnlistedFighter). A fresh
    // position far away still allows the reset.
    if (UnlistedFighter(e) != 0xFF) return true;
    return no("no other player near");
}

void LogBossResetKept(const SDK::UObject* spawner, const char* what) {
    double& lastAt = S().bossResetLogAt;
    const double now = util::NowSec();
    if (now - lastAt < 5.0) return;
    lastAt = now;
    QD_INFO(kTag, "{} on {} not run: another player is still fighting its boss", what, ue::Name(spawner));
}

// The King of Stone (Whaleking_SZ) heals to full and gives up the fight when "the player" leaves its arena, and only
// the local player's overlap counts. On its owner: not while another living player is near it. On a follower: never
// (its copy follows the owner's).
bool OnBossLeftArenaPre(hooks::CallInfo& ci) {
    auto& s = S();
    if (!s.active || !ci.object) return false;
    auto bi = s.byEnemy.find(ci.object);
    // a client's copy can get it while it spawns, before we know it: it opens the heal gate, and that copy then sits
    // at full health whatever the owner sends. The host runs the boss, so only the host's copy may take it then.
    if (bi == s.byEnemy.end()) return !s.isHost;
    if (!IsMine(bi->second)) return true;
    auto* en = static_cast<SDK::AEnemyBase_C*>(ci.object);
    if (PlayerNear(en->K2_GetActorLocation(), kBossLockRange, s.localSlot)) {
        LogBossResetKept(ci.object, "PlayerLeftArena");
        return true;
    }
    return false;
}

// Any machine: the local player teleported (rest, death, teleporter, fast travel). The spawner then resets a boss
// whose fight it thinks this player has left.
bool OnSpawnerTeleportedPre(hooks::CallInfo& ci) {
    const char* why = "";
    if (!OtherPlayerInBossFight(ci.object, &why)) {
        if (S().active && S().spawnerIds.contains(ci.object))
            QD_INFO(kTag, "PlayerTeleported on {} runs: {}", ue::Name(ci.object), why);
        return false;
    }
    LogBossResetKept(ci.object, "PlayerTeleported");
    return true;
}

// Client: the host decides when spawners (re)spawn. Host: never blocks; a rest / reset on the
// host takes back the enemies of that spawner (handled in Tick, see HostTakeBackResets), except a boss spawner whose
// fight another player is still in (Lane B).
bool OnSpawnerPre(hooks::CallInfo& ci) {
    auto& s = S();
    if (!s.active || !ci.object) return false;
    if (s.isHost) {
        if (ci.function && s.hostSpawnerResets.size() < 1024) {
            const std::string fn = ue::Name(ci.function);
            if (fn == "PlayerRested" || fn == "Reset") {
                if (OtherPlayerInBossFight(ci.object)) {
                    LogBossResetKept(ci.object, fn.c_str());
                    return true;
                }
                s.hostSpawnerResets.push_back(ci.object);
            }
        }
        return false;
    }
    if (auto it = s.spawnerAllowUntil.find(ci.object); it != s.spawnerAllowUntil.end() && util::NowSec() < it->second) return false;
    if (s.blockedLogs < 20) {
        ++s.blockedLogs;
        QD_DEBUG(kTag, "client: blocked {} on {}", ci.function ? ue::Name(ci.function) : std::string("?"), ue::Name(ci.object));
    }
    return true;   // the host decides when this spawner (re)spawns
}

void HostTakeBackResets() {
    auto& s = S();
    if (s.hostSpawnerResets.empty()) return;
    std::vector<const void*> resets;
    resets.swap(s.hostSpawnerResets);
    std::sort(resets.begin(), resets.end());
    resets.erase(std::unique(resets.begin(), resets.end()), resets.end());
    for (const void* sp : resets) {
        auto it = s.spawnerIds.find(sp);
        if (it == s.spawnerIds.end()) continue;
        if (OwnerOf(it->second).slot != 0) HostSetOwner(it->second, 0, "重置", false);   // keep the host's reset pose
    }
}

// A living enemy of this spawner that this entry does not point at: the one the spawner manages (the id map may not
// have caught up with it yet), or one another entry holds.
SDK::AEnemyBase_C* LivingEnemyOf(const Entry& self, SDK::AEnemySpawner_C* spawner) {
    auto alive = [&](SDK::AEnemyBase_C* en) {
        return en != self.enemy && Valid(en) && !en->bDead && !IsPreview(en) && en->OwningSpawner == spawner;
    };
    if (alive(spawner->CurrentManagedEnemy)) return spawner->CurrentManagedEnemy;
    for (auto& [id, e] : S().entries)
        if (alive(e.enemy)) return e.enemy;
    return nullptr;
}

void ForceRespawn(Entry& e) {
    auto& s = S();
    if (!Valid(e.spawner)) return;
    const double now = util::NowSec();
    // Lane B3: a copy lying "dead" in a suspended death is still there (Josami Des knights in blood-pool mode revive;
    // bosses kneel until their reward talk). A respawn put a second copy next to it.
    if (Valid(e.enemy) && e.enemy->DeathIsSuspended) return;
    // 1.0.5. On a client the spawner's own (re)spawn functions are blocked (the host decides), so a missing copy only
    // appears when we let it. Two things went wrong before:
    //  - it was forced even when the local player was far outside the spawner's range, where the game keeps no enemy;
    //  - "Force Respawn" opened the 6 s window in which the spawner's own queued spawn attempt also went through:
    //    two enemies on one spot, one of them a copy nobody synced (it could not be damaged). Star Lizards spawned
    //    again and again this way left extra loot sacks.
    // Now: out of range -> nothing. Spawner already trying -> only open the window and let that one attempt spawn.
    // Otherwise (or if its attempt has not produced anything for kNativeSpawnWaitSec) -> Force Respawn.
    auto* sp = static_cast<SDK::AEnemySpawner_C*>(e.spawner);
    SDK::ACharacter* ch = ue::LocalCharacter();
    if (!ch) return;
    const float dist = Dist(ch->K2_GetActorLocation(), sp->K2_GetActorLocation());
    float range = sp->MaxSpawnDistance > 0 ? sp->MaxSpawnDistance : kRelevantRange;
    if (sp->PlayerDistanceDespawnCheck > 0 && sp->PlayerDistanceDespawnCheck < range) range = sp->PlayerDistanceDespawnCheck;
    if (dist > range * 0.8f) {
        if (now - e.respawnSkipLogAt > 30.0) {
            e.respawnSkipLogAt = now;
            QD_INFO(kTag, "{:016X}: owner has it alive, we are out of its spawner's range ({}; {:.0f} m, range {:.0f} m)", e.id,
                    ue::Name(e.spawner), dist / 100.0f, range / 100.0f);
        }
        return;
    }
    // 1.0.5: the spawner may already have a living enemy that this entry does not point at. Respawning then put a
    // second enemy on the same spot (one of them a copy nobody syncs). Use the one that is there.
    if (SDK::AEnemyBase_C* have = LivingEnemyOf(e, sp)) {
        QD_INFO(kTag, "{:016X}: owner has it alive, {} is already here - no respawn", e.id, ue::Name(have));
        if (auto bi = s.byEnemy.find(have); bi == s.byEnemy.end() || bi->second == e.id) {
            AttachEnemy(e, have);
            s.byEnemy[have] = e.id;
        }
        return;
    }
    if (e.missingSince < 0 || now - e.missingSeenAt > 2.0 * kRespawnRetrySec) e.missingSince = now;
    e.missingSeenAt = now;
    if (sp->InSpawnAttemptLoop && now - e.missingSince < kNativeSpawnWaitSec) {
        s.spawnerAllowUntil[e.spawner] = now + kSpawnerAllowSec;
        QD_INFO(kTag, "{:016X}: owner has it alive, letting the spawner's own attempt through ({}; {:.0f} m)", e.id,
                ue::Name(e.spawner), dist / 100.0f);
        return;
    }
    e.forcedAt = now;
    QD_INFO(kTag, "{:016X}: owner has it alive, ours is gone - respawning it ({}; {:.0f} m, range {:.0f} m{})", e.id,
            ue::Name(e.spawner), dist / 100.0f, range / 100.0f, sp->InSpawnAttemptLoop ? ", its own attempt gave nothing" : "");
    s.spawnerAllowUntil[e.spawner] = util::NowSec() + kSpawnerAllowSec;
    uint8_t noParams[16]{};
    if (Call(e.spawner, "Force Respawn", noParams))
        LogEvent(std::format("对齐：刷出 {:04X}", ShortId(e.id)));
}

}  // namespace qd::sync::enemy
