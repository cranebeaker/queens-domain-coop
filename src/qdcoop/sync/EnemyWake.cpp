// QD Coop — enemy sync: dormant enemies (trap mode, arena bosses): rises seen here and sent, remote wakes applied. See EnemySync.h / EnemyInternal.h.
#include "qdcoop/sync/EnemyInternal.h"

namespace qd::sync::enemy {

// Bridge Lord: one spawner can hold two enemies of one class - a dormant decoy and the one its Activate
// spawns. The machines need not agree which of the two carries the spawner's id, so a remote Woke for that id can
// name the decoy here. While this copy is still dormant and a same-class enemy of the same spawner has already
// risen here, the fight runs on that one: the decoy stays asleep.
bool RisenTwinHere(const SDK::AEnemyBase_C* en) {
    if (!en || !en->InTrapMode || !Valid(en->OwningSpawner)) return false;
    for (const auto& [id, o] : S().entries) {
        const SDK::AEnemyBase_C* t = Valid(o.enemy) ? o.enemy : nullptr;
        if (t && t != en && !t->bDead && t->Class == en->Class && t->OwningSpawner == en->OwningSpawner &&
            o.wokenFor == t)
            return true;
    }
    return false;
}

// Wakes this machine's copy (follower side, or the owner when another player's copy rose first). Once per instance.
void WakeLocal(Entry& e, SDK::AEnemyBase_C* en, bool damaged, const char* why) {
    if (!en || en->bDead || e.wokenFor == en) return;
    e.wokenFor = en;
    // No InTrapMode check: some bosses wait in their own dormant state with InTrapMode false (the Whaleking
    // meditates) and still start through ActivateTrap. wokenFor already tells us this copy has not been started.
    // 1.0.6: the game wakes a dormant enemy in two steps (traced on the Whaleking: PlayerEnteredArena ->
    // ActivateEnemyAI -> ActivateTrap -> DoIntro). Only the second was done here, so an enemy woken from another
    // machine played its rise and then stood there with its AI off - and an enemy with its AI off ignores damage.
    // While we merely follow it the AI stays ours to hold; it is switched on when the enemy is handed to us.
    auto& s = S();
    SDK::Params::EnemyBase_C_ActivateTrap p{};
    p.Damaged = damaged;
    s.wakingLocal = true;
    bool arena = false;
    if (!e.controlled && Fn(en, "PlayerEnteredArena")) {
        // arena bosses: the game's own entry point (AI on, rise, intro, damage on)
        uint8_t none[16]{};
        arena = Call(en, "PlayerEnteredArena", none);
    }
    if (!arena) {
        if (!e.controlled) {
            uint8_t none[16]{};
            Call(en, "ActivateEnemyAI", none);
        }
        Call(en, "ActivateTrap", p);
    }
    s.wakingLocal = false;
    if (!e.controlled && en->bIsAIDisabled) en->bIsAIDisabled = false;
    QD_INFO(kTag, "{:016X} ({}) woken: {}", e.id, ue::Name(en), why);
}

// Lane B3: a remote Woke is applied a moment later, not at once. When the other machine started the encounter, its
// start (StartFight, BeginFight) is replayed here too and raises the boss by the Blueprint's own path. Waking it a
// second time in the same frame (ActivateEnemyAI + ActivateTrap) broke that rise: the Royal Duo's Wheeler kept the
// collision-off, flying state of its bed, never moved and later fell through the floor. So while an encounter start
// ran here recently the wake waits for the Blueprint's rise and is only forced when that does not come.
constexpr double kRemoteWakeDelaySec = 0.5;    // a Woke and its encounter start arrive together; let both land

constexpr double kEncounterRiseSec   = 5.0;    // how long the Blueprint's own rise is waited for

void QueueRemoteWake(Entry& e, SDK::AEnemyBase_C* en, bool damaged) {
    for (PendingWake& w : S().pendingWakes)
        if (w.id == e.id && w.enemy == en) return;
    if (S().pendingWakes.size() >= 64) {   // never expected; wake at once rather than drop it
        WakeLocal(e, en, damaged, "remote Woke");
        return;
    }
    const double now = util::NowSec();
    S().pendingWakes.push_back({e.id, en, damaged, now + kRemoteWakeDelaySec, now + kEncounterRiseSec});
}

void PendingWakeTick(double now) {
    auto& s = S();
    for (size_t i = 0; i < s.pendingWakes.size();) {
        PendingWake& w = s.pendingWakes[i];
        bool done = true;
        auto it = s.entries.find(w.id);
        if (it != s.entries.end() && it->second.enemy == w.enemy && Valid(it->second.enemy) &&
            !it->second.enemy->bDead && it->second.wokenFor != w.enemy) {
            Entry& e = it->second;
            SDK::AEnemyBase_C* en = e.enemy;
            const bool encounter = BossSyncSinceEncounterReplay() < kEncounterRiseSec;
            const bool risen = !en->InTrapMode && (e.controlled || !en->bIsAIDisabled);
            if (now < w.due) {
                done = false;
            } else if (RisenTwinHere(en)) {
                QD_INFO(kTag, "{:016X} ({}): remote Woke not applied, a twin from its spawner has already risen here",
                        e.id, ue::Name(en));
            } else if (encounter && risen) {
                e.wokenFor = en;   // the replayed encounter start raised it here
                QD_INFO(kTag, "{:016X} ({}): remote Woke not applied, the encounter start raised it here", e.id,
                        ue::Name(en));
            } else if (encounter && now < w.giveUp) {
                done = false;      // its rise may still be on the way
            } else {
                WakeLocal(e, en, w.damaged, encounter ? "remote Woke (encounter start did not raise it)" : "remote Woke");
            }
        }
        if (done) {
            s.pendingWakes[i] = s.pendingWakes.back();
            s.pendingWakes.pop_back();
        } else {
            ++i;
        }
    }
}

// Any machine: its copy of an enemy left trap mode. Our own WakeLocal is not echoed.
// 1.0.5: the game calls ActivateTrap on plenty of enemies that are not dormant at all (robots, mecha knights: every
// few seconds), and the function returns without doing anything when its own conditions are not met. Every one of
// those calls used to be broadcast as "rose", and the other machines then forced their copies awake. Now the state
// before the call is compared with the state after it.

// 1.0.6: many ambush enemies and the Whaleking play their rise first and only change InTrapMode / the AI flag when
// it has finished, so comparing the state right after ActivateTrap missed them: the machine that ran the enemy never
// learnt that it had risen for another player, kept it dormant, and a dormant enemy ignores damage. A dormant enemy
// is therefore watched for a few seconds after the call: leaving trap mode, its AI coming on, or a new montage (the
// rise animation) counts.

void AnnounceRise(Entry& e, SDK::AEnemyBase_C* en, bool damaged, const char* how) {
    auto& s = S();
    if (e.wokenFor == en) return;
    e.wokenFor = en;
    if (!s.active || en->bDead) return;
    QD_INFO(kTag, "{:016X} ({}) rose here ({}), telling the others", e.id, ue::Name(en), how);
    SendEvent(e.id, net::EnemyEventType::Woke, damaged ? 1 : 0);
}

void RiseWatchTick(double now) {
    auto& s = S();
    for (size_t i = 0; i < s.riseWatch.size();) {
        RiseWatch& w = s.riseWatch[i];
        bool done = now > w.until;
        auto it = s.entries.find(w.id);
        if (it == s.entries.end() || it->second.enemy != w.enemy || !Valid(it->second.enemy) || it->second.enemy->bDead) {
            done = true;
        } else if (it->second.wokenFor == w.enemy) {
            done = true;
        } else {
            Entry& e = it->second;
            SDK::AEnemyBase_C* en = e.enemy;
            SDK::UAnimMontage* m = en->GetCurrentMontage();
            const char* how = nullptr;
            if (w.trap && !en->InTrapMode) how = "left trap mode";
            else if (!e.controlled && w.aiOff && !en->bIsAIDisabled) how = "AI came on";
            else if (Valid(m) && m != w.montage) how = "rise animation";
            if (how) {
                AnnounceRise(e, en, w.damaged, how);
                done = true;
            }
        }
        if (done) {
            s.riseWatch[i] = s.riseWatch.back();
            s.riseWatch.pop_back();
        } else {
            ++i;
        }
    }
}

// The first step of a wake (see WakeLocal). When the game runs it on a dormant enemy here - the local player entered
// the arena, stepped into the trigger - that enemy has risen on this machine, whatever ActivateTrap reports after it
// (by then the AI flag is already on, which is why 1.0.5 missed the Whaleking's rise).

// Issue 2 (the Whaleking kept falling from the sky on a client): the game's ActivateEnemyAI only does anything while
// the enemy's AI is off, and then starts it the dormant way (ActivateTrap -> the boss's intro). A copy we only follow
// keeps its AI off on purpose (its owner runs it), so every arena trigger it passed (the Whaleking's spawner calls
// ActivateEnemyAI whenever a player walks into its cylinder) restarted the intro mid fight here. Once this copy has
// risen, the game's own call is skipped while we follow it; our own wake and the hand-over (wakingLocal) still run.
bool SkipFollowedReactivate(SDK::AEnemyBase_C* en) {
    auto& s = S();
    if (s.wakingLocal || !s.active || !en || en->bDead) return false;
    const Entry* ep = EntryOf(en);
    if (!ep) return false;
    const Entry& e = *ep;
    if (EnemyOwnedHere(e.id) || e.wokenFor != en) return false;
    if (++s.reactivateLogged[en] <= 3)
        QD_INFO(kTag, "{:016X} ({}): the game asked to start its AI again; it has risen and runs on P{}, skipped", e.id,
                ue::Name(en), OwnerOf(e.id).slot + 1);
    return true;
}

// Pre hook: remember the enemy's state as the call begins.
void PushCall(std::vector<TrapCall>& calls, const SDK::UObject* obj) {
    if (!obj || calls.size() >= 64) return;
    auto* en = static_cast<const SDK::AEnemyBase_C*>(obj);
    calls.push_back({obj, en->InTrapMode, en->bIsAIDisabled});
}

// Post hook: the matching pre state (the innermost call on that object). False when there is none.
bool PopCall(std::vector<TrapCall>& calls, const SDK::UObject* obj, TrapCall& before) {
    bool have = false;
    for (size_t i = calls.size(); i-- > 0;) {
        if (calls[i].enemy != obj) continue;
        before = calls[i];
        have = true;
        calls.erase(calls.begin() + static_cast<std::ptrdiff_t>(i));
        break;
    }
    if (calls.size() > 32) calls.clear();   // a lost post must not grow this forever
    return have;
}

bool OnActivateAiPre(hooks::CallInfo& ci) {
    if (ci.object && SkipFollowedReactivate(static_cast<SDK::AEnemyBase_C*>(ci.object))) return true;
    PushCall(S().aiCalls, ci.object);
    return false;
}

void OnActivateAiPost(hooks::CallInfo& ci) {
    auto& s = S();
    if (!ci.object) return;
    TrapCall before{};
    const bool have = PopCall(s.aiCalls, ci.object, before);
    if (!have || s.wakingLocal) return;
    Entry* ep = EntryOf(ci.object);
    if (!ep) return;
    Entry& e = *ep;
    auto* en = static_cast<SDK::AEnemyBase_C*>(ci.object);
    const bool wasDormant = before.trap || (e.controlled ? e.savedAiDisabled : before.aiOff);
    if (wasDormant) AnnounceRise(e, en, false, "AI activated");
}

// Lane B: a remote player missing from the candidate list right now (no pose while a teleport moves them,
// state a moment old) is still in this boss's fight when they hit it recently or their state is fresh, alive and in our
// area. A listed player is judged by their position. Returns their slot, or 0xFF.
uint8_t UnlistedFighter(Entry& e) {
    auto& s = S();
    FadeThreat(e, util::NowSec());
    for (uint8_t slot = 0; slot < net::kMaxPlayers; ++slot) {
        if (slot == s.localSlot) continue;
        bool listed = false;
        for (const Cand& c : s.cands) listed = listed || c.slot == slot;
        if (listed) continue;
        bool dead = false, sameArea = false;
        const bool fresh = RemotePlayerInfo(slot, dead, sameArea);
        if (e.threat[slot] >= 1.0f || (fresh && !dead && sameArea)) return slot;
    }
    return 0xFF;
}

bool OnEnterTrapModePre(hooks::CallInfo& ci) {
    auto& s = S();
    s.trapModeSkipped = nullptr;
    if (!s.active || !ci.object) return false;
    Entry* ep = EntryOf(ci.object);
    if (!ep) return false;
    Entry& e = *ep;
    auto* en = static_cast<SDK::AEnemyBase_C*>(ci.object);
    if (e.wokenFor != en || en->bDead || !IsBossLike(e, en)) return false;   // not risen here: its spawn set-up
    bool keep = false;
    uint8_t who = 0xFF;
    if (IsMine(e.id)) {
        if (const Cand* c = PlayerNear(en->K2_GetActorLocation(), kBossLockRange, s.localSlot)) {
            keep = true;
            who = c->slot;
        }
        // the client was dropped from the list for a moment (its pose is missing while it teleports): the host's
        // copy went dormant alone and the client's copy, which only follows wakes, stayed up
        if (!keep && (who = UnlistedFighter(e)) != 0xFF) keep = true;
    } else if (e.controlled && !e.snaps.Empty() && util::NowSec() - e.seenAt < kOwnerSilentSec) {
        keep = (e.snaps.Back().s.flags & (1 | 32)) == 32;   // its owner's copy is up and alive
        who = OwnerOf(e.id).slot;
    }
    if (!keep) return false;
    const double now = util::NowSec();
    if (now - e.resetBlockLogAt > 10.0) {
        e.resetBlockLogAt = now;
        QD_INFO(kTag, "{:016X} ({}): reset to dormant not run, P{} is still in the fight", e.id, ue::Name(en), who + 1);
    }
    s.trapModeSkipped = ci.object;
    return true;
}

// An enemy that goes back to its dormant state (a boss whose fight is reset sits down again) can rise again later:
// forget that this copy has risen, on every machine that sees it happen.
void OnEnterTrapModePost(hooks::CallInfo& ci) {
    auto& s = S();
    if (!ci.object) return;
    if (s.trapModeSkipped == ci.object) {
        s.trapModeSkipped = nullptr;
        return;
    }
    Entry* ep = EntryOf(ci.object);
    if (!ep) return;
    Entry& e = *ep;
    if (e.wokenFor != ci.object) return;
    e.wokenFor = nullptr;
    QD_INFO(kTag, "{:016X} ({}) is dormant again", e.id, ue::Name(ci.object));
}

bool OnActivateTrapPre(hooks::CallInfo& ci) {
    PushCall(S().trapCalls, ci.object);
    return false;
}

void OnActivateTrapPost(hooks::CallInfo& ci) {
    auto& s = S();
    if (!ci.object) return;
    TrapCall before{};
    const bool haveBefore = PopCall(s.trapCalls, ci.object, before);
    Entry* ep = EntryOf(ci.object);
    if (!ep) return;
    Entry& e = *ep;
    auto* en = static_cast<SDK::AEnemyBase_C*>(ci.object);
    // Rose = left trap mode, or its AI was switched on by the call. While we follow an enemy we hold its AI off
    // ourselves, so there the AI flag only counts for a copy that has not risen here yet.
    bool rose = !haveBefore;
    if (haveBefore) {
        rose = before.trap && !en->InTrapMode;
        if (!rose && before.aiOff && !en->bIsAIDisabled) rose = !e.controlled || e.wokenFor != en;
    }
    if (!rose && !s.wakingLocal && haveBefore && e.wokenFor != en && !en->bDead) {
        // Not visibly risen yet. If it was dormant before the call, watch it (see RiseWatch). While we follow an
        // enemy its AI flag is ours, so there "dormant" is what it had when we started following it.
        const bool wasDormant = before.trap || (e.controlled ? e.savedAiDisabled : before.aiOff);
        if (wasDormant && s.riseWatch.size() < 64) {
            bool known = false;
            for (const RiseWatch& w : s.riseWatch) known |= w.enemy == ci.object;
            if (!known) {
                const bool dmg = ci.params && static_cast<SDK::Params::EnemyBase_C_ActivateTrap*>(ci.params)->Damaged;
                SDK::UAnimMontage* m = en->GetCurrentMontage();
                s.riseWatch.push_back({e.id, ci.object, Valid(m) ? static_cast<const void*>(m) : nullptr, before.trap,
                                       e.controlled ? e.savedAiDisabled : before.aiOff, dmg, util::NowSec() + kRiseWatchSec});
            }
        }
    }
    if (!rose && !s.wakingLocal) return;
    e.wokenFor = en;
    if (!s.active || s.wakingLocal || en->bDead) return;
    const bool damaged = ci.params && static_cast<SDK::Params::EnemyBase_C_ActivateTrap*>(ci.params)->Damaged;
    QD_INFO(kTag, "{:016X} ({}) rose here, telling the others", e.id, ue::Name(en));
    SendEvent(e.id, net::EnemyEventType::Woke, damaged ? 1 : 0);
}

// Simulator: the local player hit an enemy we own — the game settles it normally; tell the host who hit (aggro).
// 1.0.6 safety net. An enemy this machine runs that is still dormant while a player is hitting it has missed its
// wake (its trigger fired before the copy existed here - a teleport to the host, a late spawn - and nobody else
// triggered it). Dormant enemies ignore damage, so it would stay unkillable. The hit wakes it.
void WakeOnHit(Entry& e, SDK::AEnemyBase_C* en) {
    auto& s = S();
    if (!s.active || !en || en->bDead || e.wokenFor == en || e.controlled) return;
    if (!en->bIsAIDisabled && !en->InTrapMode) return;
    WakeLocal(e, en, true, "hit while dormant");
    SendEvent(e.id, net::EnemyEventType::Woke, 1);
}

}  // namespace qd::sync::enemy
