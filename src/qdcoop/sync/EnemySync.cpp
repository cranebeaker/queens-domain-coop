// QD Coop — enemy sync with per-enemy ownership. See EnemySync.h
// (construction records at the end of both).
//
// Ownership model in one paragraph: every registered enemy has an owner slot (default: the host, slot 0). The owner's machine
// runs the enemy's real AI — there "player 0" is the person it fights, so every BP / C++ path that reads
// GetPlayerPawn(0) is naturally right — and sends EnemyStates / EnemyEvent for it. Every other machine, the host
// included, disables the AI and follows those snapshots. Only the host assigns owners (EnemyOwner), every 0.5 s:
// last hitter within 6 s > keep while engaged > nearest player (3 s debounce). Damage always settles on the owner.
//
// This file: init / shutdown, the ticker, session and world changes, the network inbox, stats. The rest is split by
// role: EnemyRegistry (ids), EnemyScaling, EnemyOwnership, EnemySimulate (owner side), EnemyFollow (follower side),
// EnemyWake (dormant enemies), EnemyDamage, EnemyTarget (boss targets), EnemySpawners, EnemyBars, EnemyDebug (dev).
#include "qdcoop/sync/EnemyInternal.h"

namespace qd::sync::enemy {

// ------------------------------------------------------------------ stats / event log (thread-safe)

std::mutex              g_statMutex;
EnemySyncStats          g_stats;
std::deque<std::string> g_events;
std::deque<std::string> g_owners;

const char* EventName(net::EnemyEventType t) {
    switch (t) {
        case net::EnemyEventType::AttackStart: return "攻击";
        case net::EnemyEventType::Staggered:   return "硬直";
        case net::EnemyEventType::Died:        return "死亡";
        case net::EnemyEventType::BossBarOn:   return "Boss血条开";
        case net::EnemyEventType::BossBarOff:  return "Boss血条关";
        case net::EnemyEventType::Woke:        return "苏醒";
        case net::EnemyEventType::CustomAttack: return "专属攻击";
        case net::EnemyEventType::Interacted:  return "互动";
    }
    return "?";
}

void PushLine(std::deque<std::string>& q, const std::string& line) {
    const std::string stamped = std::format("{:7.1f}s {}", util::NowSec() - S().startTime, line);
    std::lock_guard lk(g_statMutex);
    q.push_back(stamped);
    while (q.size() > 5) q.pop_front();
}

void LogEvent(const std::string& line) { PushLine(g_events, line); }

void LogOwner(uint64_t id, uint8_t from, uint8_t to, const char* reason) {
    QD_INFO(kTag, "owner {:016X}: P{} -> P{} ({})", id, from + 1, to + 1, reason);
    PushLine(g_owners, std::format("{:04X} P{} → P{} {}", ShortId(id), from + 1, to + 1, reason));
}

// ------------------------------------------------------------------ session / world transitions

void BeginSession() {
    auto& s = S();
    s.seq = 0;
    s.seqs = {};
    s.owners.clear();   // everything starts under the host
    s.pendingOwnerSync.clear();
    s.hostSpawnerResets.clear();
    s.rescalePending = false;
    s.lastPlayerCount = 0;
    s.stateAccum = 0;
    s.ownerAccum = 0;
    for (auto& [id, e] : s.entries) {
        e.snaps.Clear();
        e.seenAt = -100;
        e.ownerAliveSince = e.ownerDeadSince = -1;
            e.nextReconcileAt = 0;
        e.lastHitSlot = 0xFF;
        e.lastHitAt = -100;
        e.excludeSlot = 0xFF;
        e.bossLockSlot = e.interactSlot = 0xFF;
        for (double& t : e.hitAt) t = -100;
        e.interactAt = -100;
        e.excludeUntil = 0;
        if (Valid(e.enemy) && e.enemy->bDead) e.diedSentFor = e.enemy;
    }
    QD_INFO(kTag, "session started as {} (slot {})", s.isHost ? "host" : "client", s.localSlot);
    if (!hooks::ScriptHooksComplete()) {
        QD_WARN(kTag, "unknown game build: Blueprint hooks are incomplete, enemy sync will miss events");
        ui::Toast(ui::Tr("toast.game_updated"), ui::ToastKind::Warning, 12.0f);
    }
}

void EndSession(bool wasHost) {
    auto& s = S();
    int released = 0;
    for (auto& [id, e] : s.entries) {
        if (e.controlled) {
            ReleaseControl(e);
            ++released;
        }
        e.snaps.Clear();
        e.ownerAliveSince = e.ownerDeadSince = -1;
        }
    s.owners.clear();
    s.spawnerAllowUntil.clear();
    s.pendingOwnerSync.clear();
    s.hostSpawnerResets.clear();
    s.hpScale = net::MsgHpScale{};
    s.rescalePending = false;
    s.simulated = s.followed = s.controlledCount = 0;
    DestroyTargetProxies();
    ApplyScaling("session end");   // MultFor() is 1 now (active == false) -> originals back, HP % kept
    RestoreAllData();              // also undoes ClientMatchMaxHp adjustments
    QD_INFO(kTag, "session ended ({}): released {} enemies", wasHost ? "host" : "client", released);
}

// Session / role / slot bookkeeping. Runs at the top of Tick AND before every network handler: the first messages of
// a session (Welcome + owner table) can arrive in the same frame, before our ticker has seen the session start.
void RefreshSession() {
    auto& s = S();
    const bool inSession = coop::InSession();
    const bool host = coop::IsHost();
    const auto slot = coop::LocalSlot();
    const uint8_t localSlot = slot ? *slot : 0;
    if (inSession != s.active || (inSession && host != s.isHost)) {
        const bool wasActive = s.active, wasHost = s.isHost;
        if (wasActive) {
            s.active = false;
            EndSession(wasHost);
        }
        s.isHost = host;
        s.localSlot = localSlot;
        if (inSession) {
            s.active = true;
            BeginSession();
        }
    }
    s.isHost = host;
    s.localSlot = localSlot;
}

// Network entry point for our handlers: refresh the session view, or queue the message while a hook callback runs.
void Receive(RawHandler fn, uint8_t from, const uint8_t* data, size_t size) {
    auto& s = S();
    if (!s.inited || !data || size == 0) return;
    if (s.hookDepth > 0) {
        if (s.inbox.size() < kInboxMax) s.inbox.push_back({fn, from, std::vector<uint8_t>(data, data + size)});
        else QD_WARN(kTag, "inbox full, message dropped");
        return;
    }
    HookScope scope;
    RefreshSession();
    fn(from, data, size);
}

void DrainInbox() {
    auto& s = S();
    if (s.inbox.empty()) return;
    std::vector<Deferred> batch;
    batch.swap(s.inbox);
    for (const Deferred& d : batch) Receive(d.fn, d.from, d.bytes.data(), d.bytes.size());
}

void PublishStats() {
    auto& s = S();
    std::lock_guard lk(g_statMutex);
    g_stats.inSession = s.active;
    g_stats.host = s.isHost;
    g_stats.localSlot = s.localSlot;
    g_stats.registered = static_cast<int>(s.entries.size());
    g_stats.simulated = s.simulated;
    g_stats.followed = s.followed;
    g_stats.controlled = s.controlledCount;
    if (s.active && s.hpScale.playerCount > 0) {
        g_stats.playerCount = s.hpScale.playerCount;
        g_stats.multNormal = s.hpScale.normal;
        g_stats.multElite = s.hpScale.elite;
        g_stats.multBoss = s.hpScale.boss;
    } else {
        g_stats.playerCount = 1;
        g_stats.multNormal = g_stats.multElite = g_stats.multBoss = 1.0f;
    }
}

// The old world's actors, classes and functions go away with it: forget them without touching them (EnemyData assets
// survive). Ownership (s.owners) is kept: it is session state, not world state.
void ResetWorld(SDK::UWorld* world) {
    auto& s = S();
    s.entries.clear();
    s.byEnemy.clear();
    s.spawnerIds.clear();
    s.idOwner.clear();
    s.spawnerAllowUntil.clear();
    s.hostSpawnerResets.clear();
    s.shield.clear();
    s.cands.clear();
    for (SDK::ACharacter*& ch : s.proxy) ch = nullptr;   // gone with the old world
    s.remoteTargets = 0;
    s.aliases.clear();
    s.pathIds.clear();
    s.classTier.clear();
    s.fnCache.clear();
    s.whaleClass.clear();
    s.inArenaFlag.clear();
    s.keepsLocal.clear();
    s.reactivateLogged.clear();
    s.trapCalls.clear();
    s.aiCalls.clear();
    s.riseWatch.clear();
    s.pendingWakes.clear();
    s.trapModeSkipped = nullptr;
    s.chaseSwap = {};
    s.barsOn.clear();
    s.barDeadSince.clear();
    s.barWatchUntil = 0;
    s.whalekingHere = false;
    s.world = world;
    s.rebuildAccum = kRebuildInterval;
}

void Tick(float dt) {
    auto& s = S();
    if (s.hookDepth > 0) return;   // re-entered from inside one of our hook callbacks: skip this frame
    const double now = util::NowSec();

    SDK::UWorld* world = ue::World();
    if (world != s.world) {
        ResetWorld(world);
        QD_INFO(kTag, "world changed -> {}; enemy map rebuilt from scratch", world ? ue::Name(world) : std::string("<none>"));
    }

    TickBars(now);
    if (s.active) TickEnemyBars(now);
    DrainInbox();
    HookScope tickScope;   // a nested Pump during our ProcessEvent calls must not run handlers into our iterations
    RefreshSession();

    if (world) {
        s.rebuildAccum += dt;
        if (s.rebuildAccum >= (s.active ? kRebuildInterval : kIdleRebuildInterval)) {
            s.rebuildAccum = 0;
            Rebuild(now);
        }
        if (s.active) BuildCandidates(now);

        if (s.active) {
            if (s.rescalePending) {
                s.rescalePending = false;
                ApplyScaling("host HpScale");
            }
            if (s.isHost) {
                const int count = coop::PlayerCount();
                if (count != s.lastPlayerCount || s.resendHpScale) {
                    const bool changed = count != s.lastPlayerCount;
                    s.lastPlayerCount = count;
                    s.resendHpScale = false;
                    BroadcastHpScale(count);
                    if (changed) ApplyScaling("player count");
                }
                if (!s.pendingOwnerSync.empty()) {
                    std::vector<uint8_t> slots;
                    slots.swap(s.pendingOwnerSync);
                    for (uint8_t slot : slots)
                        if (MemberPresent(slot)) HostSendOwnerTable(slot);
                }
                HostTakeBackResets();
                s.ownerAccum += dt;
                if (s.ownerAccum >= kOwnerEvalInterval) {
                    s.ownerAccum = 0;
                    HostEvaluateOwners(now);
                }
            }
            SimTick(now, dt);
            FollowerTick(now);
            UpdateTargetProxies();
            RiseWatchTick(now);
            PendingWakeTick(now);
        } else {
            s.simulated = s.followed = s.controlledCount = 0;
        }
    }

    s.statsAccum += dt;
    if (s.statsAccum >= kStatsInterval) {
        s.statsAccum = 0;
        PublishStats();
    }
}

}  // namespace qd::sync::enemy

namespace qd::sync {

using namespace enemy;

EnemySyncStats GetEnemySyncStats() {
    std::lock_guard lk(g_statMutex);
    EnemySyncStats copy = g_stats;
    copy.recentEvents.assign(g_events.begin(), g_events.end());
    copy.recentOwners.assign(g_owners.begin(), g_owners.end());
    return copy;
}

void EnemySyncInit() {
    auto& s = S();
    if (s.inited) return;
    s.inited = true;
    s.startTime = util::NowSec();
    s.tadParams = std::make_unique<SDK::Params::EnemyBase_C_TryApplyDamage>();

    coop::On(net::MsgType::EnemyStates, [](uint8_t f, const uint8_t* d, size_t n) { Receive(OnEnemyStates, f, d, n); });
    coop::On(net::MsgType::EnemyEvent, [](uint8_t f, const uint8_t* d, size_t n) { Receive(OnEnemyEvent, f, d, n); });
    coop::On(net::MsgType::EnemyOwner, [](uint8_t f, const uint8_t* d, size_t n) { Receive(OnEnemyOwner, f, d, n); });
    coop::On(net::MsgType::EnemyMontage, [](uint8_t f, const uint8_t* d, size_t n) { Receive(OnEnemyMontage, f, d, n); });
    coop::On(net::MsgType::DamageRequest, [](uint8_t f, const uint8_t* d, size_t n) { Receive(OnDamageRequest, f, d, n); });
    coop::On(net::MsgType::HpScale, [](uint8_t f, const uint8_t* d, size_t n) { Receive(OnHpScale, f, d, n); });
    coop::AddMemberListener([](const coop::Member& m, bool joined) {
        auto& st = S();
        if (m.slot >= net::kMaxPlayers) return;
        st.seqs[m.slot] = SeqTrack{};   // a rejoining client restarts its EnemyStates seq at 1
        if (joined && coop::IsHost()) {
            st.resendHpScale = true;                    // newcomer gets the current HpScale
            st.pendingOwnerSync.push_back(m.slot);      // ... and every client-owned enemy (sent after the Welcome)
        }
        // left: the host's next ownership evaluation takes that slot's enemies back ("离开")
    });

    // Every callback runs inside a HookScope (Pre / Post / NativePost): a nested frame of our Tick must not rebuild the
    // maps while a callback holds an Entry&.
    auto& ids = s.hookIds;
    // simulator (whoever owns the enemy)
    ids.push_back(Pre(kFnStartAttackState, OnStartAttackPre));
    ids.push_back(Pre(kFnAttemptAttack, OnAttemptAttackPre));
    ids.push_back(Post(kFnStartStagger, OnStartStaggerPost));
    ids.push_back(Post(kFnAggrod, OnAggroPost));
    ids.push_back(Post(kFnUnAggrod, OnAggroPost));
    ids.push_back(Post(kFnGetTargetPlayer, OnGetTargetPlayerPost));
    ids.push_back(Pre(kFnGetChaseTarget, OnGetChaseTargetPre));
    ids.push_back(Post(kFnGetChaseTarget, OnGetChaseTargetPost));
    ids.push_back(Post(kFnUpdateCanSeePlayer, OnUpdateCanSeePlayerPost));
    if (!s.nativeTargetHooks) {
        const bool a = NativePost("/Script/Engine.GameplayStatics:GetPlayerCharacter", OnNativeGetPlayer);
        const bool b = NativePost("/Script/Engine.GameplayStatics:GetPlayerPawn", OnNativeGetPlayer);
        const bool l = NativePost("/Script/Engine.Actor:K2_GetActorLocation", OnNativeGetActorLocation);
        const bool h = NativePost("/Script/Engine.Actor:GetHorizontalDistanceTo", OnNativeDistanceTo<true>);
        const bool d = NativePost("/Script/Engine.Actor:GetDistanceTo", OnNativeDistanceTo<false>);
        const bool q = NativePost("/Script/FB_Utils.FB_BPHelpers:ActorQuickLoc", OnNativeActorQuickLoc);
        if (!l || !h || !d || !q)
            QD_WARN(kTag, "boss range hooks: location {} horizontal {} distance {} quick location {}", l, h, d, q);
        s.nativeTargetHooks = a && b;
    }
    ids.push_back(Pre(kFnEnterTrapMode, OnEnterTrapModePre));
    ids.push_back(Pre(kFnLocalPlayerDamage, OnLocalDamagePre));
    ids.push_back(Post(kFnEnterTrapMode, OnEnterTrapModePost));
    ids.push_back(Pre(kFnActivateEnemyAI, OnActivateAiPre));
    ids.push_back(Post(kFnActivateEnemyAI, OnActivateAiPost));
    ids.push_back(Pre(kFnActivateTrap, OnActivateTrapPre));
    ids.push_back(Post(kFnActivateTrap, OnActivateTrapPost));
    for (const char* fn : kInteractFns) ids.push_back(Post(fn, OnEnemyInteractPost));
    for (int i = 0; i < kCustomAttackCount; ++i) {
        ids.push_back(Pre(kCustomAttacks[i].path, [i](hooks::CallInfo& ci) { return OnCustomAttackPre(ci, i); }));
        ids.push_back(Post(kCustomAttacks[i].path, OnCustomAttackPost));
    }
    ids.push_back(Post(kFnManagedDied, OnManagedDiedPost));
    ids.push_back(Post(kFnBossBarOn, [](hooks::CallInfo& ci) { OnBossBarPost(ci, true); }));
    ids.push_back(Post(kFnBossBarOff, [](hooks::CallInfo& ci) { OnBossBarPost(ci, false); }));
    // both roles: local hits (simulator: aggro notify; follower: shield + forward to the owner)
    ids.push_back(Pre(kFnTryApplyDamage, OnTryApplyDamagePre));
    ids.push_back(Post(kFnTryApplyDamage, OnTryApplyDamagePost));
    // spawners: client blocks, host notes rests/resets
    for (const char* fn : kSpawnerBlocked) ids.push_back(Pre(fn, OnSpawnerPre));
    ids.push_back(Pre(kFnSpawnerTeleported, OnSpawnerTeleportedPre));
    ids.push_back(Pre(kFnBossLeftArena, OnBossLeftArenaPre));

    s.ticker = gamethread::AddTicker("enemysync", [](float dt) { Tick(dt); });

#if QD_DEV
    ui::AddMenuTab("enemies", "敌人同步", DrawDebugTab, 92);   // ~ console tab (dev flavour only)
#endif
    QD_INFO(kTag, "initialized ({} hooks, per-enemy ownership, protocol v{})", ids.size(), net::kProtocolVersion);
}

void EnemySyncShutdown() {
    auto& s = S();
    if (!s.inited) return;
    for (hooks::HookId id : s.hookIds) hooks::Remove(id);
    s.hookIds.clear();
    if (s.ticker) {
        gamethread::RemoveTicker(s.ticker);
        s.ticker = 0;
    }
    if (s.active) {
        const bool wasHost = s.isHost;
        s.active = false;
        EndSession(wasHost);
    }
    RestoreAllData();
    s.inbox.clear();
    s.inited = false;
}

}  // namespace qd::sync
