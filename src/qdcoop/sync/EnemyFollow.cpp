// QD Coop — enemy sync: the follower's side: snapshots, events and montages from an enemy's owner. See EnemySync.h / EnemyInternal.h.
#include "qdcoop/sync/EnemyInternal.h"

namespace qd::sync::enemy {

// Follower side: play the owner's montage on our copy unless it is already the one playing (the attack replay may
// have started the same asset a moment earlier).
void MirrorMontage(Entry& e, SDK::AEnemyBase_C* en, const std::string& path) {
    SDK::UAnimMontage* cur = en->GetCurrentMontage();
    if (!Valid(cur)) cur = nullptr;
    if (path.empty()) {
        // The owner's montage ended or was interrupted. Ours ends by itself; only cut one that is clearly a different
        // (longer / looping) animation the owner already left.
        return;
    }
    SDK::UObject* o = ue::FindObject(path);
    if (!o) o = ue::LoadObject(path);
    if (!o || !o->IsA(SDK::UAnimMontage::StaticClass())) {
        QD_DEBUG(kTag, "{:016X}: montage '{}' not found", e.id, path);
        return;
    }
    auto* montage = static_cast<SDK::UAnimMontage*>(o);
    if (cur == montage) return;
    en->PlayAnimMontage(montage, 1.0f, SDK::FName());
}

// Followers' HP is written straight into the enemy, so nothing tells the health-bar widgets (they listen to the
// enemy's TookDamage delegate): the boss bar stayed full until the local player landed a hit. Calls the widget
// listeners of that delegate only — gameplay listeners (boss scripts) must not see a hit that the owner already
// processed.
void NotifyHpWidgets(SDK::AEnemyBase_C* en, float damage) {
    static SDK::UClass* widgetCls = nullptr;
    if (!Valid(widgetCls)) widgetCls = ue::FindClass("/Script/UMG.UserWidget");
    if (!widgetCls) return;
    struct Listener { SDK::UObject* obj; SDK::FName fn; };
    Listener listeners[16];
    int n = 0;
    auto& list = en->TookDamage.InvocationList;
    for (int i = 0; i < list.Num() && n < 16; ++i) {
        SDK::UObject* o = list[i].Object.Get();
        if (!o || !Valid(o) || !o->IsA(widgetCls)) continue;
        listeners[n++] = {o, list[i].FunctionName};
    }
    for (int i = 0; i < n; ++i) {
        SDK::UFunction* fn = ue::FindFunction(listeners[i].obj, ue::ToString(listeners[i].fn));
        if (!fn) continue;
        // (AEnemyBase_C* Enemy, float Damage, FGameplayTagContainer Tags, TMap<FGameplayTag, float> DataTags):
        // 8 + 4 (+4) + 0x20 + 0x50 bytes; zeroed containers are valid empty ones.
        alignas(16) uint8_t parms[0x100] = {};
        std::memcpy(parms, &en, sizeof(en));
        std::memcpy(parms + 8, &damage, sizeof(damage));
        ue::CallFunction(listeners[i].obj, fn, parms);
    }
}

// ------------------------------------------------------------------ follower: events / snapshots

void PlayAttack(SDK::AEnemyBase_C* en, int32_t idx) {
    SDK::Params::FS_EnemyCharacterBase_GetAttackMontage_Base p{};
    p.Attack = idx;
    Call(en, "GetAttackMontage_Base", p);
    SDK::UAnimMontage* montage = Valid(p.ReturnValue) ? p.ReturnValue : nullptr;
    if (!montage && Valid(en->FallbackAttackAnim)) montage = en->FallbackAttackAnim;
    if (!montage) {
        QD_DEBUG(kTag, "no attack montage {} on {}", idx, ue::Name(en));
        return;
    }
    en->SelectedAttackConfig = idx;   // the montage's hitbox notifies look up damage/status by the selected attack
    en->PlayAnimMontage(montage, 1.0f, SDK::FName());
}

void ReplayAttack(Entry& e, SDK::AEnemyBase_C* en, int32_t arg, uint32_t seed) {
    auto& s = S();
    const int32_t idx = AttackIndex(arg);
    // 1.0.6: ordinary enemies used to get the bare attack animation here. Their projectiles, shock waves and area
    // effects are spawned by the attack Blueprint, so those existed only on the machine that ran the enemy: the
    // other players saw the swing and nothing else. Every tier now runs its attack Blueprint (seeded, so random
    // choices match), aimed at the player the owner's copy is attacking (see RemoteTargetOf).
    if (TierOf(en) >= kElite || e.bossBar) WakeLocal(e, en, false, "attack");
    // 1.0.5: the Whaleking's attack Blueprint starts with "phase change still due?". A follower's copy never ran the
    // phase change itself (its HP is written from the owner's), so in phase 2 every replayed attack became the
    // drop-into-the-arena slam with its arena-wide damage. Its attacks reach followers through the montage mirror.
    if (IsWhaleking(en)) return;
    ue::SeedGameRand(seed);
    s.replayingCustom = true;
    bool called;
    if (arg & kAttackViaAttempt) {   // see OnAttemptAttackPre
        SDK::Params::EnemyBase_C_AttemptAttack a{};
        a.AutoChosenAttack = idx;
        called = Call(en, "AttemptAttack", a);
    } else {
        SDK::Params::FS_EnemyCharacterBase_BP_StartAttackState p{};
        p.AttackState = idx;
        called = Call(en, "BP_StartAttackState", p);
    }
    s.replayingCustom = false;
    if (!called || !Valid(en->GetCurrentMontage())) {
        QD_DEBUG(kTag, "{:016X}: BP attack replay {} started no montage, playing the plain one", e.id, idx);
        PlayAttack(en, idx);
    }
}

// Snapshots are accepted only from the enemy's current owner.
void AcceptStates(const net::MsgEnemyStates& m) {
    auto& s = S();
    SeqTrack& sq = s.seqs[m.ownerSlot];
    if (sq.has && static_cast<int16_t>(static_cast<uint16_t>(m.seq - sq.last)) < 0) return;   // strictly older
    sq.has = true;
    sq.last = m.seq;
    const double now = util::NowSec();
    int rejected = 0;
    for (const net::EnemyState& st : m.enemies) {
        if (OwnerOf(st.enemyId).slot != m.ownerSlot) {
            ++rejected;
            continue;
        }
        Entry& e = s.entries[st.enemyId];
        e.id = st.enemyId;
        e.seenAt = now;
        if (st.flags & 1) {
            e.ownerAliveSince = -1;
            if (e.ownerDeadSince < 0) e.ownerDeadSince = now;
        } else {
            e.ownerDeadSince = -1;
                    if (e.ownerAliveSince < 0) e.ownerAliveSince = now;
        }
        // idle enemies only report every 0.5 s. Without an anchor, the first snapshot of a movement would be
        // interpolated against one that is half a second old and the enemy would seem to start early and slowly.
        // Repeat the old state just before the new one so the motion starts when it really did.
        if (!e.snaps.Empty() && now - e.snaps.Back().t > kGapAnchorSec) {
            const net::EnemyState held = e.snaps.Back().s;
            e.snaps.Push(now - kStateInterval, held);
        }
        e.snaps.Push(now, st);
    }
    if (rejected) QD_DEBUG(kTag, "{} snapshot(s) from P{} ignored (not the owner)", rejected, m.ownerSlot + 1);
}

void OnEnemyStates(uint8_t fromSlot, const uint8_t* data, size_t size) {
    auto& s = S();
    if (!s.active) return;
    net::MsgEnemyStates m;
    if (!net::Decode(data, size, m)) return;
    if (!coop::AcceptRelayed(fromSlot, m, &net::MsgEnemyStates::ownerSlot, net::Channel::Unreliable)) return;
    AcceptStates(m);
}

// Events: only from the current owner; a Died from the previous owner is still honoured for kOwnerGraceSec (the kill
// raced the hand-over).
bool AcceptEvent(const net::MsgEnemyEvent& ev) {
    const OwnerRec& rec = OwnerOf(ev.enemyId);
    if (ev.ownerSlot == rec.slot) return true;
    if (ev.type == net::EnemyEventType::Woke) return true;   // sticky: whoever saw it rise first
    if (ev.type == net::EnemyEventType::Interacted) return true;
    return ev.type == net::EnemyEventType::Died && ev.ownerSlot == rec.prev && util::NowSec() - rec.changedAt < kOwnerGraceSec;
}

void ApplyEvent(const net::MsgEnemyEvent& ev) {
    auto& s = S();
    LogEvent(std::format("收到 {} {:04X} arg={} (P{})", EventName(ev.type), ShortId(ev.enemyId), ev.arg, ev.ownerSlot + 1));
    auto it = s.entries.find(ev.enemyId);
    if (it == s.entries.end()) return;
    Entry& e = it->second;
    SDK::AEnemyBase_C* en = Valid(e.enemy) ? e.enemy : nullptr;
    const double now = util::NowSec();
    switch (ev.type) {
        case net::EnemyEventType::AttackStart:
            if (en && !en->bDead && !IsMine(ev.enemyId) && !HasCustomAttacks(e, en)) {
                TakeControl(e, en);
                e.followTarget = AttackTarget(ev.arg, ev.ownerSlot);
                if (e.followTarget != s.localSlot) TargetProxy(e.followTarget, true);
                ReplayAttack(e, en, ev.arg, ev.seed);
            }
            break;
        case net::EnemyEventType::Woke:
            if (RisenTwinHere(en)) {
                QD_INFO(kTag, "{:016X} ({}): remote Woke not applied, a twin from its spawner has already risen here",
                        e.id, ue::Name(en));
                break;
            }
            if (en && !en->bDead && e.wokenFor != en) QueueRemoteWake(e, en, ev.arg != 0);
            break;
        case net::EnemyEventType::Interacted: {
            if (s.isHost && ev.ownerSlot < net::kMaxPlayers) {
                e.interactSlot = ev.ownerSlot;
                e.interactAt = now;
            }
            std::string who;
            if (ev.ownerSlot < net::kMaxPlayers) who = coop::Members()[ev.ownerSlot].name;
            if (who.empty()) who = "P" + std::to_string(ev.ownerSlot + 1);
            ui::Toast(ui::TrF("toast.boss_talk", who), ui::ToastKind::Info, 6.0f);
            break;
        }
        case net::EnemyEventType::CustomAttack:
            if (const int32_t ca = AttackIndex(ev.arg);
                en && !en->bDead && !IsMine(ev.enemyId) && ca >= 0 && ca < kCustomAttackCount) {
                e.followTarget = AttackTarget(ev.arg, ev.ownerSlot);
                if (e.followTarget != s.localSlot) TargetProxy(e.followTarget, true);
                WakeLocal(e, en, false, "custom attack");
                TakeControl(e, en);
                e.customAttacks = true;
                alignas(16) uint8_t parms[64] = {};   // DoNormalAttack / DoBigAttack take no parameters
                if (ev.seed) ue::SeedGameRand(ev.seed);
                s.replayingCustom = true;
                Call(en, kCustomAttacks[ca].name, parms);
                s.replayingCustom = false;
            }
            break;
        case net::EnemyEventType::Staggered:
            if (en && !en->bDead && Valid(en->StaggerAnim)) en->PlayAnimMontage(en->StaggerAnim, 1.0f, SDK::FName());
            break;
        case net::EnemyEventType::Died:
            WatchBars();
            // Every non-owner — the host included — kills its own copy and rolls its own rewards. On the host this
            // Kill runs the spawner's normal ManagedEnemyDied flow, so respawning stays the host's decision.
            e.ownerAliveSince = -1;
            if (e.ownerDeadSince < 0) e.ownerDeadSince = now;
            if (en && !en->bDead) {
                e.diedSentFor = en;   // set first: Kill -> ManagedEnemyDied must not echo a Died of our own
                KillEnemy(en, ev.arg != 0, false);
                e.nextReconcileAt = now + kKillRetrySec + 1.0;
            }
            // 1.6.5: the copy's HP stays where the last snapshot left it (a teammate's killing blow lands on the
            // owner's copy only), and the game's health bars read HP: it showed health left on a dead enemy.
            if (en && en->HP > 0) en->HP = 0;
            // the boss died on another machine: its health bar goes now, not when this copy's death sequence ends
            if (en && e.bossBar) {
                CallBossBar(en, false);
                QD_INFO(kTag, "{:016X} ({}): died on P{}, boss bar off", e.id, ue::Name(en), ev.ownerSlot + 1);
            }
            break;
        case net::EnemyEventType::BossBarOn:
        case net::EnemyEventType::BossBarOff:
            if (en) {
                if (ev.type == net::EnemyEventType::BossBarOn && !e.bossBar) {
                    e.bossBar = true;
                    if (NoteEnemyTier(en, true)) ApplyScaling("boss bar (remote)");
                }
                CallBossBar(en, ev.type == net::EnemyEventType::BossBarOn);
            }
            break;
    }
}

void OnEnemyEvent(uint8_t fromSlot, const uint8_t* data, size_t size) {
    auto& s = S();
    if (!s.active) return;
    net::MsgEnemyEvent ev;
    if (!net::Decode(data, size, ev)) return;
    // relayed only once accepted: an event from a former owner goes nowhere
    if (!coop::AcceptRelayed(fromSlot, ev, &net::MsgEnemyEvent::ownerSlot, net::Channel::Reliable, false)) return;
    if (!AcceptEvent(ev)) {
        QD_DEBUG(kTag, "event {} for {:016X} from P{} ignored (owner P{})", static_cast<int>(ev.type), ev.enemyId,
                 ev.ownerSlot + 1, OwnerOf(ev.enemyId).slot + 1);
        return;
    }
    if (s.isHost) coop::RelayExcept(fromSlot, net::Channel::Reliable, net::Encode(ev));
    ApplyEvent(ev);
}

void OnEnemyMontage(uint8_t fromSlot, const uint8_t* data, size_t size) {
    auto& s = S();
    if (!s.active) return;
    net::MsgEnemyMontage m;
    if (!net::Decode(data, size, m)) return;
    if (!coop::AcceptRelayed(fromSlot, m, &net::MsgEnemyMontage::ownerSlot, net::Channel::Reliable)) return;
    const OwnerRec& rec = OwnerOf(m.enemyId);
    const bool fromOwner = (rec.slot == m.ownerSlot);
    const bool fromPrev = (!fromOwner && rec.prev == m.ownerSlot && util::NowSec() - rec.changedAt < kOwnerGraceSec);
    if (!fromOwner && !fromPrev) return;
    auto it = s.entries.find(m.enemyId);
    if (it == s.entries.end()) return;
    Entry& e = it->second;
    SDK::AEnemyBase_C* en = Valid(e.enemy) ? e.enemy : nullptr;
    if (!en) return;
    if (en->bDead) {
        // Mirror looping death/collapsed montages for DeathIsSuspended bosses (e.g. Whaleking) without re-taking AI.
        // Also accept a non-empty defeated montage from the previous owner right after reclaim (e.g. host reclaiming
        // a client-owned boss on death) so the new owner adopts and propagates the collapsed pose.
        if (!IsBossLike(e, en)) return;
        if (m.path.empty()) {
            if (!fromOwner || IsMine(m.enemyId)) return;
            if (e.mirroredDeadMontage) {
                SDK::UAnimMontage* cur = en->GetCurrentMontage();
                if (Valid(cur) && cur == e.mirroredDeadMontage) en->StopAnimMontage(cur);
                e.mirroredDeadMontage = nullptr;
            }
            return;
        }
        if (IsMine(m.enemyId) && !fromPrev) return;
        MirrorMontage(e, en, m.path);
        SDK::UAnimMontage* cur = en->GetCurrentMontage();
        e.mirroredDeadMontage = Valid(cur) ? cur : nullptr;
        return;
    }
    if (!fromOwner || IsMine(m.enemyId)) return;
    e.mirroredDeadMontage = nullptr;
    TakeControl(e, en);
    MirrorMontage(e, en, m.path);
}

// Followers: the ends of the buffer hold the owner's pose (no extrapolation: an enemy that stops must not overshoot);
// the velocity the anim BP reads is derived from the snapshots around the rendered time.
struct EnemyPose {
    net::Vec3f pos{}, vel{};
    float      yaw = 0;
};

struct EnemyInterp {
    using Out = EnemyPose;
    static constexpr float kSnapDistance = 1000.0f;   // cm: larger jumps are not interpolated
    static const net::Vec3f& Pos(const net::EnemyState& s) { return s.pos; }
    static void Edge(EnemyPose& out, const SnapBuf& b, bool afterLast, double t) {
        const auto& at = afterLast ? b.Back() : b.Front();
        out.pos = at.s.pos;
        out.yaw = at.s.yaw;
        out.vel = {};
        if (!afterLast || b.Size() < 2 || t - at.t >= 0.2) return;
        const auto& a = b[b.Size() - 2];
        const double span = at.t - a.t;
        if (span > 1e-3 && span < 0.5 && Dist(a.s.pos, at.s.pos) < kSnapDistance) {
            const float inv = static_cast<float>(1.0 / span);
            out.vel = {(at.s.pos.x - a.s.pos.x) * inv, (at.s.pos.y - a.s.pos.y) * inv, (at.s.pos.z - a.s.pos.z) * inv};
        }
    }
    static void Jump(EnemyPose& out, const net::EnemyState& s) {
        out.pos = s.pos;
        out.yaw = s.yaw;
        out.vel = {};
    }
    static void Blend(EnemyPose& out, const net::EnemyState& a, const net::EnemyState& c, float alpha, double span) {
        out.pos = {a.pos.x + (c.pos.x - a.pos.x) * alpha, a.pos.y + (c.pos.y - a.pos.y) * alpha,
                   a.pos.z + (c.pos.z - a.pos.z) * alpha};
        out.yaw = LerpAngle(a.yaw, c.yaw, alpha);
        out.vel = {};
        if (span > 1e-3) {
            const float inv = static_cast<float>(1.0 / span);
            out.vel = {(c.pos.x - a.pos.x) * inv, (c.pos.y - a.pos.y) * inv, (c.pos.z - a.pos.z) * inv};
        }
    }
};

// Lane B2: the King of Stone's tick heals it to full every frame while its PlayerIsInArena is false, and only
// PlayerEnteredArena sets it. A copy spawned after the local player walked in never gets that call, so a followed
// copy (whose health follows the owner's) keeps the flag set. Offset per class, -1 = the class has no such flag.
void KeepInArenaFlag(SDK::AEnemyBase_C* en) {
    auto& cache = S().inArenaFlag;
    if (!en->Class) return;
    auto it = cache.find(en->Class);
    if (it == cache.end()) it = cache.emplace(en->Class, refl::FindBool(en->Class, "PlayerIsInArena")).first;
    if (it->second.offset >= 0) reinterpret_cast<uint8_t*>(en)[it->second.offset] |= it->second.mask;
}

void DriveEnemy(Entry& e, SDK::AEnemyBase_C* en, uint8_t owner, double now) {
    auto& s = S();
    // wandering enemies arrive at 5 Hz, fighting ones at 20 Hz. Render 1.5 snapshot intervals in the past, eased
    // so the delay does not jump when an enemy starts or stops fighting.
    double want = kInterpDelay;
    if (e.snaps.Size() >= 2) {
        const double gap = e.snaps.Back().t - e.snaps[e.snaps.Size() - 2].t;
        if (gap > 0.0 && gap < 0.5) want = std::clamp(gap * 1.5, kInterpDelay, 0.35);
    }
    e.followDelay += (want - e.followDelay) * 0.1;
    EnemyPose pose;
    e.snaps.Sample<EnemyInterp>(now - e.followDelay, pose);
    SDK::FHitResult hit{};
    en->K2_SetActorLocationAndRotation(ToFVector(pose.pos), SDK::FRotator(0.0f, pose.yaw, 0.0f), false, &hit, true);
    if (SDK::UCharacterMovementComponent* cm = en->CharacterMovement; Valid(cm)) cm->Velocity = ToFVector(pose.vel);   // anim BP speed
    if (IsWhaleking(en)) KeepInArenaFlag(en);
    const net::EnemyState& last = e.snaps.Back().s;
    if (!s.isHost && owner == 0) ClientMatchMaxHp(e, en, last.maxHp, now);
    if (!IsShielded(en)) {
        // Same HP fraction as the owner (the two ends may disagree slightly on the maximum, e.g. tier).
        float hp = last.hp;
        const float localMax = CachedMaxHp(e, en, now);
        if (last.maxHp > 0 && localMax > 0 && std::fabs(localMax - last.maxHp) > 0.005f * last.maxHp)
            hp = last.hp / last.maxHp * localMax;
        const float before = en->HP;
        en->HP = hp;
        if (before < kShieldHp * 0.5f && std::fabs(before - hp) > 0.5f) NotifyHpWidgets(en, std::max(0.0f, before - hp));
    }
}

// the native boss state machine. FS_EnemyCharacterBase keeps CurrentStateIndex (the boss "form" / state: Queen,
// Josami Lord, Necronomicon) and CurrentSubState (the phase: SetCurrentSubState(Phase) -> OnSubStateChanged(NewPhase)).
// Both were already in every snapshot but never applied, so a follower's copy stayed in phase 0: no phase visuals, and
// its attack replays ran phase-0 logic. Applied through the game's own setters so the Blueprint events fire. Two equal
// snapshots in a row are required (a value seen once may be a transition frame).
void FollowBossState(Entry& e, SDK::AEnemyBase_C* en, const net::EnemyState& prev, const net::EnemyState& last) {
    struct IntParm { int32_t v; };
    if (prev.stateIndex == last.stateIndex && en->CurrentStateIndex != last.stateIndex && e.stateSet != last.stateIndex) {
        e.stateSet = last.stateIndex;   // one attempt per value: a Blueprint that refuses it is not asked every frame
        IntParm p{last.stateIndex};
        Call(en, "SetCurrentStateIndex", p);
        QD_INFO(kTag, "{:016X} ({}): state index -> {} (owner's)", e.id, ue::Name(en), last.stateIndex);
    }
    if (prev.subState == last.subState && en->CurrentSubState != last.subState && e.subSet != last.subState) {
        e.subSet = last.subState;
        IntParm p{last.subState};
        Call(en, "SetCurrentSubState", p);
        QD_INFO(kTag, "{:016X} ({}): phase -> {} (owner's)", e.id, ue::Name(en), last.subState);
    }
    if (en->CurrentStateIndex == last.stateIndex) e.stateSet = -1;
    if (en->CurrentSubState == last.subState) e.subSet = -1;
}

// Every machine, for the enemies it does NOT own (the host included).
void FollowerTick(double now) {
    auto& s = S();
    int driven = 0, controlled = 0;
    for (auto& [id, e] : s.entries) {
        const uint8_t owner = OwnerOf(id).slot;
        if (owner == s.localSlot) {   // simulator: the AI must run
            if (e.controlled) ReleaseControl(e);
            continue;
        }
        if (e.controlled) ++controlled;
        if (e.snaps.Empty()) continue;
        const net::EnemyState& last = e.snaps.Back().s;
        const bool fresh = now - e.seenAt < kOwnerSilentSec;
        const bool ownerDead = (last.flags & 1) != 0;
        SDK::AEnemyBase_C* en = Valid(e.enemy) ? e.enemy : nullptr;
        const bool localAlive = en && !en->bDead;

        // life/death reconcile. Force Respawn only on clients: the host's spawners are the authority.
        if (fresh && now >= e.nextReconcileAt) {
            if (!s.isHost && !ownerDead && !localAlive && Valid(e.spawner) && e.ownerAliveSince >= 0 &&
                now - e.ownerAliveSince >= kAliveConfirmSec) {
                ForceRespawn(e);
                e.nextReconcileAt = now + kRespawnRetrySec;
            } else if (ownerDead && localAlive && e.ownerDeadSince >= 0 && now - e.ownerDeadSince >= kDeadGraceSec) {
                e.diedSentFor = en;
                QD_INFO(kTag, "{:016X} ({}): dead on its owner, removing our copy without rewards", e.id, ue::Name(en));
                KillEnemy(en, true, true);   // dead on the owner without a Died event (e.g. before we joined)
                e.nextReconcileAt = now + kKillRetrySec;
                LogEvent(std::format("对齐：移除 {:04X}", ShortId(id)));
            }
        }
        if (!localAlive || !fresh) continue;
        TakeControl(e, en);
        if (ownerDead) continue;
        // Backstop for a rise we never heard of (it happened before we joined): only when the owner's copy is fighting.
        // Without that condition a copy that merely differs (other save, not initialised yet) woke ours.
        if ((last.flags & 16) == 0 && (last.flags & 4) != 0 && en->InTrapMode && e.wokenFor != en)
            WakeLocal(e, en, false, "owner's copy is up");
        // the Woke / BossBarOn events are lost when our copy did not exist yet (spawned later, joined later);
        // the snapshot flags repeat them.
        if ((last.flags & 32) && e.wokenFor != en) WakeLocal(e, en, false, "owner's copy was started");
        if ((last.flags & 64) && !e.bossBar) {
            e.bossBar = true;
            if (NoteEnemyTier(en, true)) ApplyScaling("boss bar (snapshot)");
            CallBossBar(en, true);
            QD_INFO(kTag, "{:016X} ({}): boss bar shown (owner has it)", e.id, ue::Name(en));
        }
        if (e.snaps.Size() >= 2 && IsBossLike(e, en)) FollowBossState(e, en, e.snaps[e.snaps.Size() - 2].s, last);
        DriveEnemy(e, en, owner, now);
        ++driven;
    }
    s.followed = driven;
    s.controlledCount = controlled;
}

}  // namespace qd::sync::enemy
