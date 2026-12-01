// QD Coop — enemy sync: owners: take / hand over control, player candidates, the host's ownership evaluation. See EnemySync.h / EnemyInternal.h.
#include "qdcoop/sync/EnemyInternal.h"

namespace qd::sync::enemy {

// ------------------------------------------------------------------ control (follower: AI off / simulator: AI on)

void ReleaseControl(Entry& e) {
    SDK::AEnemyBase_C* en = e.controlledEnemy;
    if (Valid(en) && !en->bDead) {
        // 1.0.5: the game itself keeps dormant enemies (kneeling Grave Guardian, bone piles, petrified statues, the
        // meditating Whaleking) with their AI disabled. Handing such an enemy back with the AI switched on made it
        // walk and attack in its dormant pose, without ever playing its rise. It gets back exactly what it had,
        // unless it really rose while we followed it.
        // 1.0.6: "AI disabled when we started following it" alone is not proof of a dormant enemy, and an enemy
        // left with its AI off ignores all damage. Dormant now means: has not risen here, and either still in trap
        // mode, or a boss that waits with its AI off (meditating Whaleking) whose fight has not begun on its owner.
        bool ownerFighting = false;
        if (!e.snaps.Empty()) ownerFighting = (e.snaps.Back().s.flags & (4 | 32 | 64)) != 0;
        const bool waitingBoss = e.savedAiDisabled && IsBossLike(e, en) && !e.bossBar && !ownerFighting;
        const bool dormant = e.wokenFor != en && (en->InTrapMode || waitingBoss);
        en->bIsAIDisabled = dormant;
        if (!dormant && e.savedAiDisabled) {
            // dormant when we took it, risen since: start its AI the way the game does
            S().wakingLocal = true;
            uint8_t none[16]{};
            Call(en, "ActivateEnemyAI", none);
            S().wakingLocal = false;
            en->bIsAIDisabled = false;
        }
        if (SDK::UCharacterMovementComponent* cm = en->CharacterMovement; Valid(cm)) {
            SDK::EMovementMode m = e.savedMoveMode;
            // MOVE_None when we took it: a dormant enemy that rose since needs to walk, and so does one we have seen
            // moving. One that has never moved by itself stays as it was (Walking made the laser flower fall).
            if (!dormant && m == SDK::EMovementMode::MOVE_None && (e.savedAiDisabled || e.mobileFor == en))
                m = SDK::EMovementMode::MOVE_Walking;
            cm->SetMovementMode(m, 0);
        }
    }
    e.controlled = false;
    e.controlledEnemy = nullptr;
}

void TakeControl(Entry& e, SDK::AEnemyBase_C* en) {
    if (e.controlled && e.controlledEnemy != en) ReleaseControl(e);
    SDK::UCharacterMovementComponent* cm = en->CharacterMovement;
    if (!Valid(cm)) cm = nullptr;
    if (!e.controlled) {
        e.controlled = true;
        e.controlledEnemy = en;
        e.savedMoveMode = cm ? cm->MovementMode : SDK::EMovementMode::MOVE_Walking;
        e.savedAiDisabled = en->bIsAIDisabled;
        QD_DEBUG(kTag, "follow {:016X} ({}), AI off", e.id, ue::Name(en));
    }
    en->bIsAIDisabled = true;   // re-asserted every frame: the enemy BP may clear it
    if (cm && cm->MovementMode != SDK::EMovementMode::MOVE_None) cm->DisableMovement();
}

// Takeover: this machine becomes the simulator. Align to the freshest data we have (last snapshot from the
// previous owner, else the host's EnemyOwner values), then let the AI run.
void BecomeSimulator(Entry& e, const net::MsgEnemyOwner* hint, bool align, double now) {
    SDK::AEnemyBase_C* en = Valid(e.enemy) ? e.enemy : nullptr;
    if (en && !en->bDead && align) {
        bool have = false;
        net::Vec3f pos{};
        float yaw = 0, hp = 0, mx = 0;
        if (!e.snaps.Empty() && now - e.snaps.Back().t < kAlignFreshSec) {
            const net::EnemyState& st = e.snaps.Back().s;
            pos = st.pos;
            yaw = st.yaw;
            hp = st.hp;
            mx = st.maxHp;
            have = true;
            // the hit that caused this hand-over was settled on the host after that snapshot; the host's hint
            // already contains it. Take the lower HP so the hit is not lost.
            if (hint && hint->hp > 0 && hint->maxHp > 0 && mx > 0) hp = std::min(hp, hint->hp / hint->maxHp * mx);
        } else if (hint) {
            pos = hint->pos;
            yaw = hint->yaw;
            hp = hint->hp;
            mx = hint->maxHp;
            have = true;
        }
        if (have) {
            SDK::FHitResult hit{};
            en->K2_SetActorLocationAndRotation(ToFVector(pos), SDK::FRotator(0.0f, yaw, 0.0f), false, &hit, true);
            if (hp > 0) {
                const float localMax = QueryMaxHp(en);
                if (mx > 0 && localMax > 0 && std::fabs(localMax - mx) > 0.005f * mx) hp = hp / mx * localMax;
                en->HP = hp;
            }
        }
    }
    if (en) {
        if (en->bDead) e.diedSentFor = en;   // it died while we were not simulating it: never report that as a kill
        e.prevStaggered = en->bIsStaggered;
        if (SDK::UCharacterMovementComponent* cm = en->CharacterMovement; Valid(cm)) cm->Velocity = SDK::FVector(0, 0, 0);
    }
    if (e.controlled) ReleaseControl(e);
    e.snaps.Clear();
    e.ownerAliveSince = e.ownerDeadSince = -1;
}

// Hand-over: drop the old buffer, wait for the new owner's snapshots. If we were simulating, freeze the
// enemy right away (the new owner aligned to our last snapshot, so "stay here" is the right pose meanwhile).
void BecomeFollower(Entry& e, bool wasSimulator) {
    e.snaps.Clear();
    e.ownerAliveSince = e.ownerDeadSince = -1;
    SDK::AEnemyBase_C* en = Valid(e.enemy) ? e.enemy : nullptr;
    if (wasSimulator && en && !en->bDead) {
        TakeControl(e, en);
        if (SDK::UCharacterMovementComponent* cm = en->CharacterMovement; Valid(cm)) cm->Velocity = SDK::FVector(0, 0, 0);
    }
}

// Records a new owner locally and switches this machine's role for that enemy. False if nothing changed.
bool SetOwnerLocal(uint64_t id, uint8_t newOwner, const char* reason, const net::MsgEnemyOwner* hint, bool align) {
    auto& s = S();
    if (newOwner >= net::kMaxPlayers) return false;
    const double now = util::NowSec();
    OwnerRec& rec = s.owners[id];
    const uint8_t old = rec.slot;
    if (old == newOwner) return false;
    rec.prev = old;
    rec.slot = newOwner;
    rec.changedAt = now;
    LogOwner(id, old, newOwner, reason);
    if (auto it = s.entries.find(id); it != s.entries.end()) {
        Entry& e = it->second;
        e.seenAt = -100;
        if (newOwner == s.localSlot)
            BecomeSimulator(e, hint, align, now);
        else
            BecomeFollower(e, old == s.localSlot);
    }
    return true;
}

void FillOwnerMsg(net::MsgEnemyOwner& m) {
    auto& s = S();
    auto it = s.entries.find(m.enemyId);
    if (it == s.entries.end()) return;
    Entry& e = it->second;
    if (SDK::AEnemyBase_C* en = Valid(e.enemy) ? e.enemy : nullptr) {
        m.pos = ToVec(en->K2_GetActorLocation());
        m.yaw = NormalizeAxis(en->K2_GetActorRotation().Yaw);
        m.hp = std::max(0.0f, en->HP);
        m.maxHp = std::max(0.0f, CachedMaxHp(e, en, util::NowSec()));
    } else if (Valid(e.spawner)) {
        m.pos = ToVec(e.spawner->K2_GetActorLocation());
    }
    if (!std::isfinite(m.hp)) m.hp = 0;   // the codec rejects NaN/inf
    if (!std::isfinite(m.maxHp)) m.maxHp = 0;
}

// Host: the only place owners are decided. Applies locally, then tells every client.
void HostSetOwner(uint64_t id, uint8_t newOwner, const char* reason, bool align) {
    if (!SetOwnerLocal(id, newOwner, reason, nullptr, align)) return;
    net::MsgEnemyOwner m;
    m.enemyId = id;
    m.ownerSlot = newOwner;
    FillOwnerMsg(m);   // after SetOwnerLocal: a host takeover has just aligned its copy
    coop::Broadcast(net::Channel::Reliable, net::Encode(m));
}

// ------------------------------------------------------------------ players (relevance / nearest)


void NoteSettled(const Cand& c, double now) {
    auto& s = S();
    if (c.slot >= net::kMaxPlayers) return;
    if (!s.hasCandPos[c.slot] || Dist(c.pos, s.lastCandPos[c.slot]) > kArriveJumpCm) s.settledSince[c.slot] = now;
    s.lastCandPos[c.slot] = c.pos;
    s.hasCandPos[c.slot] = true;
}

// A remote player's latest PlayerState through PlayerSync (which drops stale and out-of-order ones): false when this
// slot has sent nothing for kRemoteStaleSec. dead = dead or downed on their machine (actionId 3).
bool RemoteFresh(uint8_t slot, double now, bool& dead, uint16_t& area) {
    net::MsgPlayerState st;
    double at = 0;
    if (!playersync::LatestState(slot, st, at) || now - at > kRemoteStaleSec) return false;
    dead = st.actionId == 3;
    area = st.areaId;
    return true;
}

void BuildCandidates(double now) {
    auto& s = S();
    for (bool& h : s.hasCandPos) h = false;   // a player missing from this build arrives again when back
    for (const Cand& c : s.cands)
        if (c.slot < net::kMaxPlayers) s.hasCandPos[c.slot] = true;
    s.cands.clear();
    SDK::ACharacter* ch = ue::LocalCharacter();
    if (Valid(ch)) s.cands.push_back({s.localSlot, ch->K2_GetActorLocation(), !LocalDead(ch)});
    if (!s.active) return;

    const uint16_t area = LocalAreaId();
    const auto& members = coop::Members();
    for (uint8_t slot = 0; slot < net::kMaxPlayers; ++slot) {
        const coop::Member& m = members[slot];
        if (!m.present || m.isLocal || slot == s.localSlot) continue;
        bool dead = false;
        uint16_t theirArea = 0;
        if (!RemoteFresh(slot, now, dead, theirArea) || theirArea != area) continue;   // same area only
        net::Vec3f feet{};
        float yaw = 0;
        if (!playersync::RemotePose(slot, feet, yaw)) continue;
        // 1.6.5: a downed teammate is not a target either (before, only the downed player's own machine knew it, so the
        // host left their enemies with them and those stood still until the revive)
        s.cands.push_back({slot, SDK::FVector(feet.x, feet.y, feet.z + kFeetToCenter), !dead && !PartySlotDowned(slot)});
    }
    for (const Cand& c : s.cands) NoteSettled(c, now);
}

bool NearAnyPlayer(const SDK::FVector& p, float range) {
    for (const Cand& c : S().cands)
        if (Dist(p, c.pos) <= range) return true;
    return false;
}

const Cand* CandOf(uint8_t slot) {
    for (const Cand& c : S().cands)
        if (c.slot == slot) return &c;
    return nullptr;
}

bool CandAlive(uint8_t slot) {
    const Cand* c = CandOf(slot);
    return c && c->alive;
}

// A living player other than `excludeSlot` within `range` of `pos` (the first one listed), or nullptr.
const Cand* PlayerNear(const SDK::FVector& pos, float range, uint8_t excludeSlot) {
    for (const Cand& c : S().cands)
        if (c.alive && c.slot != excludeSlot && Dist(pos, c.pos) <= range) return &c;
    return nullptr;
}

// Player `slot` is listed (and alive, when asked) within `range` of `pos`.
bool SlotNear(uint8_t slot, const SDK::FVector& pos, float range, bool alive) {
    for (const Cand& c : S().cands)
        if (c.slot == slot && (!alive || c.alive) && Dist(pos, c.pos) <= range) return true;
    return false;
}

// ------------------------------------------------------------------ host: ownership evaluation

// Rule 2 input: is the enemy fighting its current owner? Live fields when we simulate it, else the owner's snapshot.
bool Engaged(const Entry& e, SDK::AEnemyBase_C* en, uint8_t owner, double now) {
    if (owner == S().localSlot) return EngagedLive(en);
    return !e.snaps.Empty() && now - e.seenAt < kOwnerSilentSec && (e.snaps.Back().s.flags & 4) != 0;
}

const Cand* NearestCand(const SDK::FVector& pos, const Entry& e, double now) {
    const Cand* best = nullptr;
    float bestD = 0;
    for (const Cand& c : S().cands) {
        if (!c.alive) continue;
        if (c.slot == e.excludeSlot && now < e.excludeUntil) continue;
        const float d = Dist(pos, c.pos);
        if (!best || d < bestD) {
            best = &c;
            bestD = d;
        }
    }
    return best;
}

// 1.0.6: bosses that fight as a pair (their spawners list each other in PairedBossSpawners) reference each other in
// their Blueprints: intro, "partner dead", shared phases. When the two were run by different machines (one went to
// the player who talked to it, the other to the host) neither copy saw its partner act: invulnerable bosses, one of
// them missing or frozen in its intro. The pair now has one leader (lowest id); the others take its owner and lock.
void HostLinkBossPairs() {
    auto& s = S();
    for (auto& [id, e] : s.entries) e.pairLeader = 0;
    std::vector<uint64_t> group;
    for (auto& [id, e] : s.entries) {
        if (e.pairLeader || !Valid(e.spawner)) continue;
        auto* sp = static_cast<SDK::AEnemySpawner_C*>(e.spawner);
        const auto& paired = sp->PairedBossSpawners;
        const int n = paired.Num();
        if (n <= 0 || n > 8) continue;
        group.clear();
        group.push_back(id);
        for (int i = 0; i < n; ++i) {
            SDK::AEnemySpawner_C* other = paired[i];
            if (!Valid(other)) continue;
            if (auto it = s.spawnerIds.find(other); it != s.spawnerIds.end() && s.entries.contains(it->second))
                group.push_back(it->second);
        }
        if (group.size() < 2) continue;
        // Leader: the lowest id among the members that are alive, so a pair whose leader dies carries on under the
        // survivor (which keeps its owner and its lock).
        uint64_t leader = 0;
        for (uint64_t g : group) {
            const Entry& ge = s.entries[g];
            if (Valid(ge.enemy) && !ge.enemy->bDead && (!leader || g < leader)) leader = g;
        }
        if (!leader) continue;
        for (uint64_t g : group) s.entries[g].pairLeader = leader;
    }
}

// Rule 2a: the player an ordinary enemy should go to for balance, or 0xFF to leave it (see kBalanceNearCm). The pick
// is the settled living player with the fewest enemies among those about as close to it as the nearest one.
uint8_t BalancePick(const SDK::FVector& pos, Entry& e, uint8_t cur, const int* load, double now) {
    auto& s = S();
    if (e.hostRun || cur >= net::kMaxPlayers || !CandAlive(cur)) return 0xFF;
    const bool fighting = Engaged(e, e.enemy, cur, now);
    if (fighting && now - e.hitAt[cur] < kHitAggroSec) return 0xFF;   // its player is fighting back: keep
    const Cand* nearest = NearestCand(pos, e, now);
    if (!nearest) return 0xFF;
    const float dN = Dist(pos, nearest->pos);
    if (dN > (fighting ? kNearAssignRange : kBalanceNearCm)) return 0xFF;   // far and idle: not anyone's yet
    const Cand* owner = CandOf(cur);
    if (Dist(pos, owner->pos) > dN + kBalanceBandCm) return 0xFF;   // rule 3 handles a far owner
    const Cand* best = nullptr;
    for (const Cand& c : s.cands) {
        if (!c.alive || c.slot >= net::kMaxPlayers || c.slot == cur) continue;
        if (c.slot == e.excludeSlot && now < e.excludeUntil) continue;
        if (now - s.settledSince[c.slot] < kBalanceSettleSec) continue;   // just arrived: no copies yet
        const float d = Dist(pos, c.pos);
        if (d > kNearAssignRange || d > dN + kBalanceBandCm) continue;
        if (!best || load[c.slot] < load[best->slot] ||
            (load[c.slot] == load[best->slot] && d < Dist(pos, best->pos)))
            best = &c;
    }
    if (!best || load[cur] - load[best->slot] < kBalanceMinGap) return 0xFF;
    return best->slot;
}

void HostEvaluateOwners(double now) {
    auto& s = S();
    std::vector<OwnerChange> changes;
    HostLinkBossPairs();

    // Owners that cannot simulate any more: left, silent, or the enemy is dead / gone on the host (the host's
    // spawners are the only authority on death and respawn, so a dead enemy always belongs to the host).
    for (auto& [id, rec] : s.owners) {
        if (rec.slot == 0) continue;
        if (!MemberPresent(rec.slot)) {
            changes.push_back({id, 0, "离开", true});
            continue;
        }
        auto it = s.entries.find(id);
        if (it == s.entries.end()) {
            changes.push_back({id, 0, "消失", false});
            continue;
        }
        Entry& e = it->second;
        if (!Valid(e.enemy) || e.enemy->bDead) {
            changes.push_back({id, 0, "死亡", false});
            continue;
        }
        if (now - rec.changedAt > kOwnerStaleSec && now - e.seenAt > kOwnerStaleSec) {
            // Owners only report enemies within 60 m of some player. Far from everyone: just take it back. Near
            // someone but silent (owner lacks the enemy, is loading, ...): take it back and skip that owner for a while.
            if (!NearAnyPlayer(e.enemy->K2_GetActorLocation(), kRelevantRange)) {
                changes.push_back({id, 0, "远离", true});
            } else {
                e.excludeSlot = rec.slot;
                e.excludeUntil = now + kStaleExcludeSec;
                changes.push_back({id, 0, "失联", true});
            }
        }
    }
    for (const OwnerChange& c : changes) HostSetOwner(c.id, c.slot, c.reason, c.align);
    changes.clear();

    // Balance input: ordinary enemies on each player (run by their machine and fighting them or within 15 m), kept up to date
    // as this pass moves enemies so one pass does not hand a whole group to the same player.
    int load[net::kMaxPlayers] = {0, 0, 0, 0};
    for (auto& [id, e] : s.entries) {
        SDK::AEnemyBase_C* en = Valid(e.enemy) ? e.enemy : nullptr;
        if (!en || en->bDead || IsBossLike(e, en) || e.hostRun) continue;
        const uint8_t o = OwnerOf(id).slot;
        const Cand* oc = CandOf(o);
        if (o < net::kMaxPlayers && oc && oc->alive &&
            (Dist(en->K2_GetActorLocation(), oc->pos) <= kBalanceNearCm || Engaged(e, en, o, now)))
            ++load[o];
    }

    for (auto& [id, e] : s.entries) {
        SDK::AEnemyBase_C* en = Valid(e.enemy) ? e.enemy : nullptr;
        if (!en || en->bDead) continue;
        const SDK::FVector pos = en->K2_GetActorLocation();
        if (!NearAnyPlayer(pos, kRelevantRange)) continue;   // only enemies within 60 m of someone take part
        const OwnerRec& rec = OwnerOf(id);
        const uint8_t cur = rec.slot;
        if (e.pairLeader && e.pairLeader != id) {
            // paired boss: same owner and lock as its leader; none of the rules below apply to it
            const uint8_t want = OwnerOf(e.pairLeader).slot;
            if (auto le = s.entries.find(e.pairLeader); le != s.entries.end()) {
                e.bossLockSlot = le->second.bossLockSlot;
                // someone talked to this one: the leader inherits it, so the pair goes to that player
                if (e.interactSlot < net::kMaxPlayers && now - e.interactAt < kBossInteractSec &&
                    e.interactAt > le->second.interactAt) {
                    le->second.interactSlot = e.interactSlot;
                    le->second.interactAt = e.interactAt;
                }
                if (e.lastHitAt > le->second.lastHitAt) {
                    le->second.lastHitSlot = e.lastHitSlot;
                    le->second.lastHitAt = e.lastHitAt;
                }
                for (int k = 0; k < net::kMaxPlayers; ++k) le->second.hitAt[k] = std::max(le->second.hitAt[k], e.hitAt[k]);
            }
            if (want != OwnerOf(id).slot && MemberPresent(want)) changes.push_back({id, want, "成对", true});
            continue;
        }
        // (1.4.3 kept a downed owner's enemies with it; on its own game they then kept attacking the downed player. The
        // Looker that sank on a hand-over is fixed at its cause in ReleaseControl (mobileFor), so a downed player's enemies
        // go to a teammate who stands again, like a dead one's.)
        // 1.0.6: bosses and every enemy that starts dormant (its spawner's behaviour mode is not the plain one) are
        // run by the host. A dormant enemy is woken, kept awake, made damageable and reset by game logic that only
        // looks at the machine it runs on - arena triggers, "damage off until triggered", "player left the arena" -
        // and a client's spawners are held back by us, so on a client that logic was unreliable in every one of those
        // steps (tests: a Whaleking run by the client took no damage even when awake). The host's is intact. It
        // still fights whoever attacks it: see ChooseBossTarget. Only when the host's own player is dead or far
        // outside the enemy's spawner range (its game would remove the enemy) do the ordinary rules apply.
        // 1.6.16: every enemy near the host is run by the host, like bosses and dormant enemies before. Moving an
        // enemy to another machine to change whom it fights (nearest, balance, hits, a downed owner) lost enemies on
        // the way (play test: the host went down, a Mossy Golem moved to the friend, a game over followed and the
        // golem never came back). The host's copy fights whoever it should through ChooseBossTarget (threat: the
        // hitter takes it, a downed or dead player loses it), so it changes target, not machine. An enemy only
        // changes machine when the host's player is far from it (its game would not run it) or dead for real.
        {
            bool special = IsBossLike(e, en);
            if (Valid(e.spawner))
                special = special || static_cast<int>(static_cast<SDK::AEnemySpawner_C*>(e.spawner)->BehaviourMode) != 0;
            // "There" = near enough for the host's game to run it: the boss range for bosses and dormant enemies
            // (farther away the host's game barely updates them: a Whaleking 100 m from the host woke up but did not
            // attack), the sync range for the rest; a quarter more while it already runs there, so it does not go
            // back and forth at the edge. Down counts as there; dead for real does not.
            const bool hostUp = CandAlive(0) || PartyLocalDowned();
            const float range = (special ? kBossLockRange : kRelevantRange) * (e.hostRun ? 1.25f : 1.0f);
            bool hostThere = hostUp && SlotNear(0, pos, range, false);
            // Lane B3: the host's own entry drops out of the list for a moment while its player is moved (a
            // teleport, `kd egoto`). Without a grace period a client's hit took the boss in that gap and the host took
            // it back a moment later, eight times in one fight (Cocker), until the host's copy stood frozen.
            if (hostThere) e.hostThereAt = now;
            else if (hostUp && now - e.hostThereAt < kHostThereGraceSec) hostThere = true;
            e.hostRun = hostThere;
            if (e.hostRun) {
                e.bossLockSlot = 0xFF;
                if (cur != 0) changes.push_back({id, 0, "房主专管", true});
                continue;
            }
        }
        const bool boss = IsBossLike(e, en);
        const bool ownerNear = boss && CandAlive(cur) && SlotNear(cur, pos, kBossLockRange, true);
        // 1.0.4 boss lock: taken when the boss is fighting on its owner's machine, released when that player is dead,
        // gone or out of the arena.
        if (e.bossLockSlot != 0xFF && (e.bossLockSlot != cur || !ownerNear)) {
            QD_INFO(kTag, "{:016X} ({}): boss lock released (P{})", id, ue::Name(en), e.bossLockSlot + 1);
            e.bossLockSlot = 0xFF;
        }
        const bool talked = boss && e.interactSlot < net::kMaxPlayers && now - e.interactAt < kBossInteractSec &&
                            CandAlive(e.interactSlot);
        if (boss && e.bossLockSlot == 0xFF && talked && e.interactSlot != cur) {
            // 0. talk-to-start bosses: the fight starts in the copy of the player who talked, so that copy must be the
            //    one that runs.
            changes.push_back({id, e.interactSlot, "对话", true});
            continue;
        }
        bool pairEngaged = false;
        if (e.pairLeader == id)
            for (auto& [mid, me] : s.entries)
                if (mid != id && me.pairLeader == id && Valid(me.enemy) && !me.enemy->bDead &&
                    Engaged(me, me.enemy, OwnerOf(mid).slot, now))
                    pairEngaged = true;
        if (boss && e.bossLockSlot == 0xFF && ownerNear && (talked || pairEngaged || Engaged(e, en, cur, now))) {
            e.bossLockSlot = cur;
            QD_INFO(kTag, "{:016X} ({}): boss lock -> P{}", id, ue::Name(en), cur + 1);
        }
        if (boss && e.bossLockSlot != 0xFF && e.lastHitSlot < net::kMaxPlayers && e.lastHitSlot != cur &&
            now - e.lastHitAt < kHitAggroSec && CandAlive(e.lastHitSlot) && now - rec.changedAt >= kHitSwitchMinSec &&
            (cur >= net::kMaxPlayers || now - e.hitAt[cur] >= kBossLockIdleSec)) {
            // the lock holder stopped fighting it (no hit of their own for a while) and another player is hitting it:
            // the boss turns to them (Cocker: the client woke it and stood back, the host hit it and was ignored)
            QD_INFO(kTag, "{:016X} ({}): boss lock P{} -> P{} (the holder stopped fighting)", id, ue::Name(en), cur + 1,
                    e.lastHitSlot + 1);
            e.bossLockSlot = 0xFF;
            changes.push_back({id, e.lastHitSlot, "命中", true});
        } else if (boss && e.bossLockSlot != 0xFF) {
            // locked: hits and proximity never move it
        } else if (e.lastHitSlot < net::kMaxPlayers && now - e.lastHitAt < kHitAggroSec && CandAlive(e.lastHitSlot)) {
            // 1. aggro: the last hitter, unless the current owner is fighting it (1.0.5: engaged, within 25 m and
            //    with a hit of their own in the last 6 s). Repeat hits by the current owner change nothing.
            if (e.lastHitSlot != cur && now - rec.changedAt >= kHitSwitchMinSec) {
                const bool ownerFights = CandAlive(cur) && cur < net::kMaxPlayers && now - e.hitAt[cur] < kOwnerFightHitSec &&
                                         Engaged(e, en, cur, now) && SlotNear(cur, pos, kOwnerFightRange, true);
                if (!ownerFights) changes.push_back({id, e.lastHitSlot, "命中", true});
            }
        } else if (const uint8_t to = boss ? 0xFF : BalancePick(pos, e, cur, load, now);
                   to != 0xFF && now - rec.changedAt >= kHitSwitchMinSec) {
            // 2a. balance (see kBalanceNearCm): near or fighting, and its player is not fighting back
            --load[cur];
            ++load[to];
            changes.push_back({id, to, "分担", true});
        } else if (CandAlive(cur) && Engaged(e, en, cur, now)) {
            // 2. chasing / attacking its owner: keep
        } else if (now - rec.changedAt >= kOwnerSwitchSec || !CandAlive(cur)) {
            // 3. nearest living player (at once when its player is down or dead: it must not stand by them) in the host's area (4. at most one change per 3 s)
            const Cand* c = NearestCand(pos, e, now);
            if (c && c->slot != cur) {
                const float dNew = Dist(pos, c->pos);
                const Cand* owner = nullptr;
                for (const Cand& k : s.cands)
                    if (k.slot == cur && k.alive) owner = &k;
                const float dCur = owner ? Dist(pos, owner->pos) : 1e9f;
                const bool clearlyCloser = dNew <= kNearAssignRange && dNew + kNearMarginCm <= dCur && dNew <= dCur * kNearMarginRatio;
                if (clearlyCloser || !owner) changes.push_back({id, c->slot, "最近", true});
            }
        }
    }
    for (const OwnerChange& c : changes) HostSetOwner(c.id, c.slot, c.reason, c.align);
}

// Host: a newcomer gets every non-host owner (it already knows "everything else is the host's").
void HostSendOwnerTable(uint8_t slot) {
    auto& s = S();
    int sent = 0;
    for (const auto& [id, rec] : s.owners) {
        if (rec.slot == 0) continue;
        net::MsgEnemyOwner m;
        m.enemyId = id;
        m.ownerSlot = rec.slot;
        FillOwnerMsg(m);
        coop::SendToSlot(slot, net::Channel::Reliable, net::Encode(m));
        ++sent;
    }
    QD_INFO(kTag, "owner table -> slot {}: {} enemies owned by clients", slot, sent);
}

void OnEnemyOwner(uint8_t, const uint8_t* data, size_t size) {
    auto& s = S();
    if (!s.active || s.isHost) return;   // only the host assigns owners
    net::MsgEnemyOwner m;
    if (!net::Decode(data, size, m)) return;
    SetOwnerLocal(m.enemyId, m.ownerSlot, "房主指定", &m, true);
}

}  // namespace qd::sync::enemy
