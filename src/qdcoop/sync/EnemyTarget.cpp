// QD Coop — enemy sync: boss targets: threat, the stand-ins of remote players, the hooks that hand them to boss scripts. See EnemySync.h / EnemyInternal.h.
#include "qdcoop/sync/EnemyInternal.h"

namespace qd::sync::enemy {

void FadeThreat(Entry& e, double now) {
    if (e.threatAt > 0 && now > e.threatAt) {
        const float k = static_cast<float>(std::pow(0.5, (now - e.threatAt) / kThreatHalfLife));
        for (float& t : e.threat) t *= k;
    }
    e.threatAt = now;
}

void AddThreat(Entry& e, uint8_t slot, float damage) {
    if (slot >= net::kMaxPlayers || !std::isfinite(damage) || damage <= 0) return;
    const double now = util::NowSec();
    FadeThreat(e, now);
    e.threat[slot] += std::min(damage, kMaxDamage);
    e.threatHitAt = now;
}

// 1.6.16 put every enemy near the host on the host, so the owner rules that turned an ordinary enemy to whoever was
// hitting it (1.6.5) and shared a group out between the players stopped applying: with no damage yet the "most
// threat" pick was simply the first player, the host, and the client was never attacked (lab: enemy_split, B took
// 0 hits; aggro_to_hitter). For a host-run ordinary enemy the same rules now pick whom it fights. 0xFF = no change.
uint8_t OrdinaryPick(Entry& e, const SDK::FVector& pos, double now) {
    auto& s = S();
    const uint8_t cur = e.targetSlot;
    auto usable = [&](const Cand& c) {
        return c.alive && c.slot < net::kMaxPlayers && (c.slot == s.localSlot || TargetProxy(c.slot, true));
    };
    bool curThere = false;
    for (const Cand& c : s.cands) curThere |= usable(c) && c.slot == cur;
    // a teammate hitting it while the player it fights has not hit it for kOwnerFightHitSec: it turns to the hitter
    uint8_t hitter = 0xFF;
    for (const Cand& c : s.cands)
        if (usable(c) && now - e.hitAt[c.slot] < kOwnerFightHitSec && (hitter == 0xFF || e.hitAt[c.slot] > e.hitAt[hitter]))
            hitter = c.slot;
    if (hitter != 0xFF && hitter != cur && (!curThere || now - e.hitAt[cur] >= kOwnerFightHitSec)) return hitter;
    if (curThere && (now - e.hitAt[cur] < kHitAggroSec || now - e.targetSince < kOwnerSwitchSec)) return 0xFF;
    // a fresh or idle enemy: the player with the fewest ordinary enemies on them among those about as close as the
    // nearest one (kBalanceBandCm), the nearer one on a tie
    int load[net::kMaxPlayers] = {0, 0, 0, 0};
    for (const auto& [oid, o] : s.entries)
        if (&o != &e && o.targetSlot < net::kMaxPlayers && IsMine(oid) && Valid(o.enemy) && !o.enemy->bDead &&
            !IsBossLike(o, o.enemy) && EngagedLive(o.enemy))
            ++load[o.targetSlot];
    const Cand* nearest = nullptr;
    for (const Cand& c : s.cands)
        if (usable(c) && (!nearest || Dist(pos, c.pos) < Dist(pos, nearest->pos))) nearest = &c;
    if (!nearest) return 0xFF;
    const float dN = Dist(pos, nearest->pos);
    const Cand* pick = nearest;
    if (dN <= kBalanceNearCm)
        for (const Cand& c : s.cands)
            if (usable(c) && Dist(pos, c.pos) <= dN + kBalanceBandCm &&
                (load[c.slot] < load[pick->slot] ||
                 (load[c.slot] == load[pick->slot] && Dist(pos, c.pos) < Dist(pos, pick->pos))))
                pick = &c;
    if (!curThere) return pick->slot;
    return load[cur] - load[pick->slot] >= kBalanceMinGap ? pick->slot : 0xFF;
}

// Owner of a boss (or of any enemy the host runs): which player it fights. Candidates are the living players within
// the boss's arena range.
void ChooseBossTarget(Entry& e, SDK::AEnemyBase_C* en, double now) {
    auto& s = S();
    FadeThreat(e, now);
    if (e.hostRun && !IsBossLike(e, en)) {
        const uint8_t pick = OrdinaryPick(e, en->K2_GetActorLocation(), now);
        if (pick == 0xFF || pick == e.targetSlot) return;
        e.targetSlot = pick;
        e.targetSince = now;
        QD_INFO(kTag, "{:016X} ({}): target -> P{}{}", e.id, ue::Name(en), pick + 1, pick == s.localSlot ? " (here)" : "");
        return;
    }
    const SDK::FVector pos = en->K2_GetActorLocation();
    const Cand* best = nullptr;
    const Cand* current = nullptr;
    const Cand* nearest = nullptr;
    float nearestD = 0;
    for (const Cand& c : s.cands) {
        if (!c.alive || c.slot >= net::kMaxPlayers) continue;
        const float d = Dist(pos, c.pos);
        if (d > kBossLockRange) continue;
        if (c.slot != s.localSlot && !TargetProxy(c.slot, true)) continue;   // nothing to hand to the game
        if (c.slot == e.targetSlot) current = &c;
        if (!best || e.threat[c.slot] > e.threat[best->slot]) best = &c;
        if (!nearest || d < nearestD) {
            nearest = &c;
            nearestD = d;
        }
    }
    uint8_t pick = e.targetSlot;
    if (!current) {
        pick = best ? best->slot : 0xFF;   // target gone (dead, left the arena): whoever is there
    } else if (now - e.targetSince >= kTargetMinSec) {
        if (now - e.threatHitAt > kTargetIdleSec) {
            if (nearest) pick = nearest->slot;
        } else if (best && best->slot != e.targetSlot &&
                   e.threat[best->slot] > e.threat[e.targetSlot] * kTargetSwitchRatio + 1.0f) {
            pick = best->slot;
        }
    }
    if (pick == e.targetSlot) return;
    e.targetSlot = pick;
    e.targetSince = now;
    if (pick < net::kMaxPlayers)
        QD_INFO(kTag, "{:016X} ({}): target -> P{}{}", e.id, ue::Name(en), pick + 1, pick == s.localSlot ? " (here)" : "");
}

// ---- target stand-ins
// Boss Blueprints get "the player" in two ways: the enemy's own GetTargetPlayer (returns an actor), and the engine's
// GetPlayerCharacter / GetPlayerPawn (return a character / pawn), which several of them call directly (turning
// towards the player, the Whaleking's own GetTarget, ...). An avatar is a skeletal mesh actor and must never be handed
// out where a character is expected, so every remote player gets an invisible, collision-free engine Character that
// is kept on that player's position. It is a real Character (capsule, movement component), so anything a Blueprint
// reads from it is valid; casts to the game's player class fail cleanly, which is what "cannot be hurt here" means.
constexpr float kProxyHalfHeight = 88.0f;

SDK::ACharacter* TargetProxy(uint8_t slot, bool create) {
    auto& s = S();
    if (slot >= net::kMaxPlayers) return nullptr;
    if (Valid(s.proxy[slot])) return s.proxy[slot];
    s.proxy[slot] = nullptr;
    if (!create) return nullptr;
    net::Vec3f feet{};
    float yaw = 0;
    if (!playersync::RemotePose(slot, feet, yaw)) return nullptr;
    SDK::AActor* a = ue::SpawnActor(SDK::ACharacter::StaticClass(), SDK::FVector(feet.x, feet.y, feet.z + kProxyHalfHeight),
                                    SDK::FRotator(0.0f, yaw, 0.0f));
    if (!Valid(a) || !a->IsA(SDK::ACharacter::StaticClass())) return nullptr;
    auto* ch = static_cast<SDK::ACharacter*>(a);
    ch->SetActorEnableCollision(false);
    ch->SetActorHiddenInGame(true);
    if (SDK::UCharacterMovementComponent* cm = ch->CharacterMovement; Valid(cm)) {
        cm->GravityScale = 0.0f;
        cm->DisableMovement();
    }
    s.proxy[slot] = ch;
    QD_INFO(kTag, "target stand-in for P{} created ({})", slot + 1, ue::Name(ch));
    return ch;
}

void UpdateTargetProxies() {
    auto& s = S();
    int alive = 0;
    for (SDK::ACharacter* ch : s.proxy) alive += Valid(ch) ? 1 : 0;
    s.remoteTargets = alive;   // the hooks have nothing to do while no stand-in exists
    for (uint8_t slot = 0; slot < net::kMaxPlayers; ++slot) {
        SDK::ACharacter* ch = s.proxy[slot];
        if (!ch) continue;
        if (!Valid(ch)) {
            s.proxy[slot] = nullptr;
            continue;
        }
        net::Vec3f feet{};
        float yaw = 0;
        if (!playersync::RemotePose(slot, feet, yaw)) continue;
        SDK::FHitResult hit{};
        ch->K2_SetActorLocationAndRotation(SDK::FVector(feet.x, feet.y, feet.z + kProxyHalfHeight),
                                           SDK::FRotator(0.0f, yaw, 0.0f), false, &hit, true);
    }
}

void DestroyTargetProxies() {
    auto& s = S();
    for (SDK::ACharacter*& ch : s.proxy) {
        if (Valid(ch)) ch->K2_DestroyActor();
        ch = nullptr;
    }
    s.remoteTargets = 0;
}

// The stand-in of the player this boss fights, when that is not the local player. nullptr = leave the game's answer.
SDK::ACharacter* RemoteTargetOf(SDK::UObject* enemy) {
    auto& s = S();
    if (!s.active || s.remoteTargets <= 0 || !enemy) return nullptr;
    Entry* ep = EntryOf(enemy);
    if (!ep) return nullptr;
    Entry& e = *ep;
    auto* en = static_cast<SDK::AEnemyBase_C*>(enemy);
    if (en->bDead) return nullptr;
    if (!IsMine(e.id)) {
        // A copy we follow: its attacks are replayed here and must aim at the player the owner's copy attacks. Only
        // while we hold it (AI off), so nothing else it does is affected.
        if (!e.controlled) return nullptr;
        const uint8_t slot = e.followTarget < net::kMaxPlayers ? e.followTarget : OwnerOf(e.id).slot;
        if (slot >= net::kMaxPlayers || slot == s.localSlot) return nullptr;
        return TargetProxy(slot, false);
    }
    if (e.targetSlot >= net::kMaxPlayers || e.targetSlot == s.localSlot) return nullptr;
    if (!e.hostRun && !IsBossLike(e, en)) return nullptr;
    return TargetProxy(e.targetSlot, false);
}

// Script functions in which "the player" must stay the local player: the damage path (the applier's stats, hit
// reactions), anything that throws or grabs the player, interaction.
bool KeepsLocalPlayer(SDK::UFunction* fn) {
    auto& cache = S().keepsLocal;
    if (!fn) return true;
    if (auto it = cache.find(fn); it != cache.end()) return it->second;
    const std::string n = ue::Name(fn);
    static constexpr const char* kKeep[] = {"TryApplyDamage", "ApplyDamage", "LaunchPlayer", "Interact", "Kill",
                                            "ReceiveBeginPlay", "BossHPBar", "Dialog", "Cutscene", "Reward"};
    bool keep = false;
    for (const char* k : kKeep)
        if (n.find(k) != std::string::npos) keep = true;
    if (cache.size() > 4096) cache.clear();
    cache[fn] = keep;
    return keep;
}

// GameplayStatics::GetPlayerCharacter / GetPlayerPawn called from a boss's own Blueprint.
void OnNativeGetPlayer(SDK::UObject* caller, SDK::UFunction* callerFn, void* result) {
    auto& s = S();
    if (s.remoteTargets <= 0 || !s.shield.empty() || s.applyingRemote) return;   // not inside a damage call
    // Lane B4: the script may belong to something the boss owns rather than the boss itself (Sipeha's laser-sweep
    // action, an anim instance): use the enemy it belongs to
    SDK::UObject* who = caller;
    for (int depth = 0; who && depth < 4 && !s.byEnemy.contains(who); ++depth) who = who->Outer;
    SDK::ACharacter* proxy = RemoteTargetOf(who ? who : caller);
    if (!proxy || KeepsLocalPlayer(callerFn)) return;
    SDK::AActor** out = static_cast<SDK::AActor**>(result);
    if (*out && *out == static_cast<SDK::AActor*>(ue::LocalCharacter())) *out = proxy;   // player index 0 only
}

// Lane B: many boss Blueprints never ask GetTargetPlayer; they read their TargetPlayer variable (always the local
// player) and take its location or their distance to it: K2_GetActorLocation (facing dot, look-at, projectile aim),
// GetHorizontalDistanceTo / GetDistanceTo (attack range). While such a boss fights a remote player, its range and
// facing checks then measured to the local player standing elsewhere, so it chased the remote player and never
// attacked. These answer with the stand-in instead, only inside that boss's own scripts.
SDK::ACharacter* ProxyForScript(SDK::UObject* caller, SDK::UFunction* callerFn) {
    auto& s = S();
    if (s.remoteTargets <= 0 || !s.shield.empty() || s.applyingRemote || !caller) return nullptr;
    SDK::UObject* who = caller;
    for (int depth = 0; who && depth < 4 && !s.byEnemy.contains(who); ++depth) who = who->Outer;
    if (!who) return nullptr;
    SDK::ACharacter* proxy = RemoteTargetOf(who);
    if (!proxy || KeepsLocalPlayer(callerFn)) return nullptr;
    return proxy;
}

void OnNativeGetActorLocation(SDK::UObject* caller, SDK::UFunction* callerFn, void* result) {
    auto& s = S();
    if (s.remoteTargets <= 0) return;   // the common case, kept cheap: this runs for every script location read
    SDK::UObject* ctx = hooks::NativeContext();
    if (!ctx || ctx != static_cast<SDK::UObject*>(ue::LocalCharacter())) return;
    SDK::ACharacter* proxy = ProxyForScript(caller, callerFn);
    if (!proxy) return;
    SDK::FVector p = proxy->K2_GetActorLocation();
    *static_cast<SDK::FVector*>(result) = p;
}

// Distance between the boss and "the other actor". The other actor's argument is gone once the call returned, so
// it counts as the local player when the result equals the boss-to-local-player distance.
template <bool kHorizontal>
void OnNativeDistanceTo(SDK::UObject* caller, SDK::UFunction* callerFn, void* result) {
    auto& s = S();
    if (s.remoteTargets <= 0) return;
    SDK::UObject* ctx = hooks::NativeContext();
    auto* local = static_cast<SDK::AActor*>(ue::LocalCharacter());
    if (!ctx || !Valid(local) || !static_cast<SDK::UObject*>(ctx)->IsA(SDK::AActor::StaticClass())) return;
    SDK::ACharacter* proxy = ProxyForScript(caller, callerFn);
    if (!proxy) return;
    auto* from = static_cast<SDK::AActor*>(ctx);
    if (from == local) from = static_cast<SDK::AActor*>(caller);   // the player's distance to the boss
    if (!Valid(from) || !static_cast<SDK::UObject*>(from)->IsA(SDK::AActor::StaticClass())) return;
    auto measure = [](const SDK::FVector& a, const SDK::FVector& b) {
        const float dx = a.X - b.X, dy = a.Y - b.Y, dz = kHorizontal ? 0.0f : a.Z - b.Z;
        return std::sqrt(dx * dx + dy * dy + dz * dz);
    };
    const SDK::FVector f = from->K2_GetActorLocation();
    float& out = *static_cast<float*>(result);
    if (std::fabs(out - measure(f, local->K2_GetActorLocation())) > 1.0f) return;   // measured to something else
    out = measure(f, proxy->K2_GetActorLocation());
}

// The game asks an enemy for its target player. For a boss this machine runs, answer with the chosen player's
// avatar when that is not the local player. The function returns a plain actor, and everything that needs more
// than its position (damage, player state) casts first, so an avatar is simply "a target that cannot be hurt
// here" - the hit lands on that player's own machine, where the attack is mirrored.
void OnGetTargetPlayerPost(hooks::CallInfo& ci) {
    auto& s = S();
    if (!s.active || !ci.object || !ci.result) return;
    auto bi = s.byEnemy.find(ci.object);
    if (bi == s.byEnemy.end() || !IsMine(bi->second)) return;
    if (SDK::ACharacter* proxy = RemoteTargetOf(ci.object)) *static_cast<SDK::AActor**>(ci.result) = proxy;
}

// The boss walked (AI MoveTo) to the local player while its range and facing checks measured to the stand-in: with
// the client fighting and the host's player elsewhere on the navmesh, it left the client, never attacked, and ended
// pinned at the arena edge nearest the host's player.

bool OnGetChaseTargetPre(hooks::CallInfo& ci) {
    auto& swap = S().chaseSwap;
    swap = {};
    SDK::ACharacter* proxy = ci.object ? RemoteTargetOf(ci.object) : nullptr;   // owner side: boss fighting a remote player
    if (!proxy) return false;
    auto* en = static_cast<SDK::AEnemyBase_C*>(ci.object);
    swap = {en, en->TargetPlayer};
    en->TargetPlayer = reinterpret_cast<SDK::AFS_PlayerChar_C*>(proxy);   // read once, as a plain actor
    return false;
}

void OnGetChaseTargetPost(hooks::CallInfo& ci) {
    auto& swap = S().chaseSwap;
    if (swap.enemy && swap.enemy == ci.object) swap.enemy->TargetPlayer = swap.saved;
    swap = {};
}

// The boss's sight flags come from a native component that traces to the local player. With the host's player far
// off (or behind a wall) while the boss fights the client, it "lost sight of the player" and CheckLOSFlagsForAttack
// held every attack: the Grave Guardian swung at the client for a few seconds and then only stood there, so whether
// the client got hit depended on where the host stood. While it fights a remote player it sees that player.
void OnUpdateCanSeePlayerPost(hooks::CallInfo& ci) {
    SDK::ACharacter* proxy = ci.object ? RemoteTargetOf(ci.object) : nullptr;
    if (!proxy) return;
    auto bi = S().byEnemy.find(ci.object);
    if (bi == S().byEnemy.end() || !IsMine(bi->second)) return;   // the owner's copy decides its attacks
    auto* en = static_cast<SDK::AEnemyBase_C*>(ci.object);
    const SDK::FVector a = en->K2_GetActorLocation(), b = proxy->K2_GetActorLocation();
    en->HasPlayerlos = true;
    en->bPlayerIsSeen = true;
    en->SeenPlayerRange = std::sqrt((a.X - b.X) * (a.X - b.X) + (a.Y - b.Y) * (a.Y - b.Y) + (a.Z - b.Z) * (a.Z - b.Z));
}

// FB_BPHelpers::ActorQuickLoc(TargetPlayer): the game's own location shortcut, used where boss Blueprints aim or turn
// an attack (Grave Guardian, dragons, robots, fishers). Like K2_GetActorLocation above; the argument is gone once
// the call returned, so the local player is recognised by its location.
void OnNativeActorQuickLoc(SDK::UObject* caller, SDK::UFunction* callerFn, void* result) {
    auto& s = S();
    if (s.remoteTargets <= 0 || !result) return;
    auto* local = static_cast<SDK::AActor*>(ue::LocalCharacter());
    if (!Valid(local)) return;
    SDK::FVector& out = *static_cast<SDK::FVector*>(result);
    const SDK::FVector l = local->K2_GetActorLocation();
    if (std::fabs(out.X - l.X) > 1.0f || std::fabs(out.Y - l.Y) > 1.0f || std::fabs(out.Z - l.Z) > 1.0f) return;
    if (SDK::ACharacter* proxy = ProxyForScript(caller, callerFn)) out = proxy->K2_GetActorLocation();
}

template void OnNativeDistanceTo<true>(SDK::UObject*, SDK::UFunction*, void*);
template void OnNativeDistanceTo<false>(SDK::UObject*, SDK::UFunction*, void*);

}  // namespace qd::sync::enemy

namespace qd::sync {

SDK::AActor* EnemyTargetProxy(uint8_t slot) { return enemy::TargetProxy(slot, false); }

}  // namespace qd::sync
