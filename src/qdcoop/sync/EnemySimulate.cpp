// QD Coop — enemy sync: the owner's side: snapshots and events of the enemies this machine runs. See EnemySync.h / EnemyInternal.h.
#include "qdcoop/sync/EnemyInternal.h"

namespace qd::sync::enemy {

// ------------------------------------------------------------------ montage mirror (owner side; see MirrorMontage)
// Owner side, at the snapshot rate: report the montage our copy plays whenever it changes ("" when it stops).
// When periodic is true (dead boss-like enemies), also resend a live looping montage every kDeadStateInterval so
// late-arriving followers still receive the defeated pose.
void ReportMontage(Entry& e, SDK::AEnemyBase_C* en, double now, bool periodic) {
    SDK::UAnimMontage* m = en->GetCurrentMontage();
    if (!Valid(m)) m = nullptr;
    const bool changed = (m != e.lastMontage);
    const bool resend = periodic && m != nullptr && (now - e.lastMontageAt >= kDeadStateInterval);
    if (!changed && !resend) return;
    e.lastMontage = m;
    e.lastMontageAt = now;
    net::MsgEnemyMontage msg;
    msg.enemyId = e.id;
    msg.ownerSlot = S().localSlot;
    if (m) msg.path = ue::PathName(m);
    if (msg.path.size() > net::kMaxMontagePathBytes) return;
    coop::Broadcast(net::Channel::Reliable, net::Encode(msg));
}

// ------------------------------------------------------------------ simulator: events / snapshots

// Simulator only. Host: to all clients; client: to the host, which relays it.
void SendEvent(uint64_t id, net::EnemyEventType type, int32_t arg, uint32_t seed) {
    net::MsgEnemyEvent ev;
    ev.enemyId = id;
    ev.type = type;
    ev.arg = arg;
    ev.seed = seed;
    ev.ownerSlot = S().localSlot;
    coop::Broadcast(net::Channel::Reliable, net::Encode(ev));
    LogEvent(std::format("发送 {} {:04X} arg={}", EventName(type), ShortId(id), arg));
}

// What a follower would notice changed since the state we sent last, the most important first. Flags / Hp go out on the
// next tick whatever the enemy does; a move or turn alone is throttled while it is not engaged.
Change StateChange(const net::EnemyState& a, const net::EnemyState& b) {
    if (a.flags != b.flags || a.stateIndex != b.stateIndex || a.subState != b.subState || a.targetSlot != b.targetSlot)
        return Change::Flags;
    if (std::fabs(a.hp - b.hp) > 0.01f || std::fabs(a.maxHp - b.maxHp) > 0.01f) return Change::Hp;
    if (std::fabs(NormalizeAxis(a.yaw - b.yaw)) > 1.0f) return Change::Yaw;
    const float dx = a.pos.x - b.pos.x, dy = a.pos.y - b.pos.y, dz = a.pos.z - b.pos.z;
    return dx * dx + dy * dy + dz * dz > 4.0f ? Change::Pos : Change::None;   // 2 cm
}

// Every machine, for the enemies it owns: Died / Staggered edges + EnemyStates (20 Hz when changing, 2 Hz when idle).
void SimTick(double now, float dt) {
    auto& s = S();
    s.stateAccum += dt;
    if (s.sendNow) s.stateAccum = std::max(s.stateAccum, kStateInterval);   // an engagement edge: no waiting
    s.sendNow = false;
    if (s.stateAccum < kStateInterval) return;
    s.stateAccum = std::fmod(s.stateAccum, kStateInterval);

    net::MsgEnemyStates msg;
    msg.seq = ++s.seq;
    msg.ownerSlot = s.localSlot;
    int live = 0;
    for (auto& [id, e] : s.entries) {
        if (IsMine(id) && Valid(e.enemy) && !e.enemy->bDead && (e.hostRun || IsBossLike(e, e.enemy)) && EngagedLive(e.enemy))
            ChooseBossTarget(e, e.enemy, now);
        if (IsMine(id)) e.followTarget = 0xFF;
        if (!IsMine(id)) {
            e.targetSlot = 0xFF;   // a later takeover starts with a fresh choice
            e.relevant = false;
            continue;
        }
        SDK::AEnemyBase_C* en = Valid(e.enemy) ? e.enemy : nullptr;
        if (en) {   // edge events (the Died hook usually got there first)
            if (en->bDead && e.diedSentFor != en) {
                e.diedSentFor = en;
                SendEvent(id, net::EnemyEventType::Died, 0);
            }
            const bool stag = en->bIsStaggered;
            if (stag && !e.prevStaggered && !en->bDead) SendEvent(id, net::EnemyEventType::Staggered, 0);
            e.prevStaggered = stag;
        }

        // The host also reports dead / not-spawned enemies (its spawners decide life and death); a client simulator
        // only ever reports live ones (its Died event covers the death).
        SDK::FVector pos;
        if (en && (s.isHost || !en->bDead)) pos = en->K2_GetActorLocation();
        else if (s.isHost && Valid(e.spawner)) pos = e.spawner->K2_GetActorLocation();
        else {
            // A client-owned DeathIsSuspended boss (e.g. Whaleking) may start its looping collapsed montage right as it
            // dies before the host reclaims it; report that montage so the host and followers mirror the defeated pose.
            if (en && en->bDead && IsBossLike(e, en)) ReportMontage(e, en, now);
            e.relevant = false;
            continue;
        }
        e.relevant = NearAnyPlayer(pos, kRelevantRange);
        if (!e.relevant) continue;

        net::EnemyState st;
        st.enemyId = id;
        st.pos = ToVec(pos);
        if (en) {
            st.yaw = NormalizeAxis(en->K2_GetActorRotation().Yaw);
            st.hp = std::max(0.0f, en->HP);
            st.maxHp = CachedMaxHp(e, en, now);
            if (!std::isfinite(st.hp)) st.hp = 0;
            if (!std::isfinite(st.maxHp)) st.maxHp = 0;
            st.stateIndex = static_cast<uint8_t>(std::clamp(en->CurrentStateIndex, 0, 255));
            st.subState = static_cast<uint8_t>(std::clamp(en->CurrentSubState, 0, 255));
            const bool engaged = EngagedLive(en);
            uint8_t f = 0;
            if (en->bDead) f |= 1;
            if (en->bIsStaggered) f |= 2;
            if (engaged) f |= 4;
            if (IsBoss(e, en)) f |= 8;
            if (en->InTrapMode) f |= 16;
            if (e.wokenFor == en) f |= 32;
            if (e.bossBar) f |= 64;
            st.flags = f;
            // on the simulator, player 0 (= us) is the target
            st.targetSlot = engaged && !en->bDead ? s.localSlot : static_cast<uint8_t>(0xFF);
            if (!en->bDead) ++live;
            // Bosses with DeathIsSuspended (e.g. Whaleking) hold their collapsed pose via a looping killed montage
            // after bDead is set; keep mirroring boss montages so followers do not stay upright in idle.
            if (!en->bDead || IsBossLike(e, en)) ReportMontage(e, en, now, en->bDead);
        } else {
            st.flags = 1;   // spawner without a live enemy: dead / not spawned on the host
        }
        const Change change = e.sentHave ? StateChange(e.sentState, st) : Change::Flags;
        if (e.sentHave && change != Change::Flags && change != Change::Hp) {
            double gap = 0.0;   // engaged and moving: every tick
            if (change == Change::None) gap = (st.flags & 1) ? kDeadStateInterval : kIdleStateInterval;
            else if ((st.flags & 4) == 0) gap = kWanderStateInterval;
            if (now - e.sentAt < gap) continue;
        }
#if QD_DEV
        {   // dev: why are states being sent? (10 s summary)
            static int cnt[6] = {};
            static double last = 0;
            // first, flags, hp, yaw, pos, periodic
            const int r = !e.sentHave ? 0 : change == Change::None ? 5 : static_cast<int>(change);
            ++cnt[r];
            if (now - last > 10.0) {
                QD_INFO(kTag, "sent states / 10 s: first {} flags {} hp {} yaw {} pos {} periodic {}", cnt[0], cnt[1], cnt[2], cnt[3], cnt[4], cnt[5]);
                for (int& c : cnt) c = 0;
                last = now;
            }
        }
#endif
        e.sentState = st;
        e.sentHave = true;
        e.sentAt = now;
        msg.enemies.push_back(st);
    }
    s.simulated = live;
    if (msg.enemies.empty()) return;
    for (const auto& chunk : net::EncodeSplit(msg)) coop::Broadcast(net::Channel::Unreliable, chunk);
}

uint32_t NextSeed() {
    static std::mt19937 rng{std::random_device{}()};
    return static_cast<uint32_t>(rng());
}

// True if the enemy is one of the classes whose attacks go through kCustomAttacks (computed once per instance).
bool HasCustomAttacks(Entry& e, SDK::AEnemyBase_C* en) {
    if (!en) return e.customAttacks;
    if (e.customCheckedFor == en) return e.customAttacks;
    e.customCheckedFor = en;
    e.customAttacks = false;
    for (const auto& ca : kCustomAttacks) {
        const std::string_view path(ca.path);
        const auto colon = path.find(':');
        if (colon == std::string_view::npos) continue;
        SDK::UClass* cls = ue::FindClass(path.substr(0, colon));
        if (cls && en->IsA(cls)) {
            e.customAttacks = true;
            break;
        }
    }
    return e.customAttacks;
}

// ---- simulator hooks

// 1.0.6: an attack event carries, above its index, the slot of the player being attacked (+1; 0 = the owner), so the
// other machines can aim their copy's attack at that player instead of at their own.
int32_t PackAttack(int32_t index, const Entry& e) {
    auto& s = S();
    const uint8_t target = e.targetSlot < net::kMaxPlayers ? e.targetSlot : s.localSlot;
    return (index & 0x00FFFFFF) | (static_cast<int32_t>(target + 1) << 24);
}

int32_t AttackIndex(int32_t arg) { return arg & 0x00FFFFFF; }

uint8_t AttackTarget(int32_t arg, uint8_t ownerSlot) {
    const int t = (arg >> 24) & 0x0F;
    return t >= 1 && t <= net::kMaxPlayers ? static_cast<uint8_t>(t - 1) : ownerSlot;
}

bool OnStartAttackPre(hooks::CallInfo& ci) {
    auto& s = S();
    if (!s.active || !ci.object || !ci.params) return false;
    Entry* ep = EntryOf(ci.object);
    if (!ep || !IsMine(ep->id) || !ep->relevant) return false;
    Entry& e = *ep;
    auto* en = static_cast<SDK::AEnemyBase_C*>(ci.object);
    if (s.customDepth > 0 || HasCustomAttacks(e, en)) return false;   // CustomAttack covers it
    const int32_t idx = static_cast<SDK::Params::FS_EnemyCharacterBase_BP_StartAttackState*>(ci.params)->AttackState;
    const double now = util::NowSec();
    if (now - e.attemptAt < kAttackDedupSec) return false;   // part of an AttemptAttack already sent
    if (idx == e.lastAttackIdx && now - e.lastAttackAt < kAttackDedupSec) return false;
    e.lastAttackIdx = idx;
    e.lastAttackAt = now;
    // The attack's Blueprint runs right after this hook: seed the game's rand() so a follower replaying it (elite / boss,
    // see ReplayAttack) rolls the same random choices.
    const uint32_t seed = NextSeed();
    ue::SeedGameRand(seed);
    SendEvent(e.id, net::EnemyEventType::AttackStart, PackAttack(idx, e), seed);
    return false;
}

// Ordinary enemies attack through EnemyBase's AttemptAttack: the game's own montage node there binds the notifies that
// switch the hitboxes on. A follower that only got the montage (mirror) swung with no hitbox and never hurt anyone
// (lab: a host-run rat hit the client 0 times in 25 s), so the attack is replayed through AttemptAttack itself.
bool OnAttemptAttackPre(hooks::CallInfo& ci) {
    auto& s = S();
    if (!s.active || !ci.object || !ci.params || s.replayingCustom) return false;
    Entry* ep = EntryOf(ci.object);
    if (!ep || !IsMine(ep->id) || !ep->relevant) return false;
    Entry& e = *ep;
    auto* en = static_cast<SDK::AEnemyBase_C*>(ci.object);
    if (s.customDepth > 0 || HasCustomAttacks(e, en)) return false;
    const auto* p = static_cast<SDK::Params::EnemyBase_C_AttemptAttack*>(ci.params);
    if (!p->KeyForChosenAttack.IsNone() || p->AutoChosenAttack < 0) return false;   // a scripted attack by key
    const double now = util::NowSec();
    if (p->AutoChosenAttack == e.lastAttackIdx && now - e.lastAttackAt < kAttackDedupSec) return false;
    e.lastAttackIdx = p->AutoChosenAttack;
    e.lastAttackAt = e.attemptAt = now;
    const uint32_t seed = NextSeed();
    ue::SeedGameRand(seed);
    SendEvent(e.id, net::EnemyEventType::AttackStart, PackAttack(p->AutoChosenAttack, e) | kAttackViaAttempt, seed);
    return false;
}

bool OnCustomAttackPre(hooks::CallInfo& ci, int index) {
    auto& s = S();
    const bool outermost = s.customDepth++ == 0;
    if (!s.active || !ci.object || !outermost || s.replayingCustom) return false;
    Entry* ep = EntryOf(ci.object);
    if (!ep) return false;
    Entry& e = *ep;
    e.customAttacks = true;
    if (!IsMine(e.id) || !e.relevant) return false;
    // its Blueprint picks a swing at random (the Grave Guardian's DoNormalAttack picks one of three montages): seed
    // the game's rand() here and on every follower, so the replayed swing is the owner's
    const uint32_t seed = NextSeed();
    ue::SeedGameRand(seed);
    SendEvent(e.id, net::EnemyEventType::CustomAttack, PackAttack(index, e), seed);
    return false;
}

// Any machine: the local player started an interaction with an enemy (talk-to-start bosses). The others get a notice.
void OnEnemyInteractPost(hooks::CallInfo& ci) {
    auto& s = S();
    if (!s.active || !ci.object) return;
    Entry* ep = EntryOf(ci.object);
    if (!ep) return;
    Entry& e = *ep;
    // the Interact of a defeated boss is the talk that hands out its reward (Grave Guardian, Necronomicon, Whaleking,
    // Bridge Lord ...): every player does that on their own copy, it does not start anything
    if (auto* en = static_cast<SDK::AEnemyBase_C*>(ci.object); en->bDead) return;
    const double now = util::NowSec();
    if (now - e.interactSentAt < kInteractNoticeSec) return;
    e.interactSentAt = now;
    QD_INFO(kTag, "{:016X} ({}): local interaction, telling the others", e.id, ue::Name(ci.object));
    if (s.isHost) {
        e.interactSlot = s.localSlot;
        e.interactAt = now;
    }
    SendEvent(e.id, net::EnemyEventType::Interacted, 0);
}

void OnCustomAttackPost(hooks::CallInfo&) {
    auto& s = S();
    if (s.customDepth > 0) --s.customDepth;
}

// StartStagger has run Stagger and read bIsStaggered by the time it returns: the owner reports the edge now rather
// than at its next snapshot poll (which sees prevStaggered set and stays quiet).
void OnStartStaggerPost(hooks::CallInfo& ci) {
    auto& s = S();
    if (!s.active || !ci.object) return;
    Entry* e = EntryOf(ci.object);
    auto* en = static_cast<SDK::AEnemyBase_C*>(ci.object);
    if (!e || e->enemy != en || !IsMine(e->id) || !e->relevant || en->bDead) return;
    if (en->bIsStaggered && !e->prevStaggered) SendEvent(e->id, net::EnemyEventType::Staggered, 0);
    e->prevStaggered = en->bIsStaggered;
}

// An enemy we run started or stopped fighting: its next state goes out on this frame's tick, not up to 1 s later.
void OnAggroPost(hooks::CallInfo& ci) {
    auto& s = S();
    if (!s.active || !ci.object) return;
    if (const Entry* e = EntryOf(ci.object); e && IsMine(e->id) && e->relevant) s.sendNow = true;
}

void OnManagedDiedPost(hooks::CallInfo& ci) {
    auto& s = S();
    if (!s.active || !ci.params) return;
    auto* p = static_cast<SDK::Params::EnemySpawner_C_ManagedEnemyDied*>(ci.params);
    const void* en = p->EnemyThatDied;
    uint64_t id = 0;
    if (auto it = s.byEnemy.find(en); it != s.byEnemy.end()) id = it->second;
    else if (auto it2 = s.spawnerIds.find(ci.object); it2 != s.spawnerIds.end()) id = it2->second;
    if (!id || !IsMine(id)) return;   // followers killed their copy because of the owner's Died: nothing to report
    auto ei = s.entries.find(id);
    if (ei == s.entries.end() || ei->second.diedSentFor == en) return;
    ei->second.diedSentFor = en;
    SendEvent(id, net::EnemyEventType::Died, p->NoReward ? 1 : 0);   // arg 1 = no rewards (despawn-style death)
}

}  // namespace qd::sync::enemy
