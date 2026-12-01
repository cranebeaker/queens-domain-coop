// QD Coop — enemy sync: test tooling and the debug tab (dev flavour only). See EnemySync.h / EnemyInternal.h.
#include "qdcoop/sync/EnemyInternal.h"

#if QD_DEV   // the debug page and the edbg commands are not part of the release

#include "imgui.h"

namespace qd::sync::enemy {

// ------------------------------------------------------------------ debug tab (render thread: cached data only)

void DrawDebugTab() {
    const EnemySyncStats st = GetEnemySyncStats();
    if (!st.inSession)
        ImGui::TextUnformatted("状态：未联机");
    else
        ImGui::Text("状态：%s（P%d）· 每只敌人由它在打的玩家模拟", st.host ? "房主" : "客机", st.localSlot + 1);
    ImGui::Text("已登记敌人 %d · 本机模拟 %d · 本机跟随 %d · AI 已关 %d", st.registered, st.simulated, st.followed,
                st.controlled);
    ImGui::Text("HP 倍率（%d 人）：普通 ×%.2f · 精英 ×%.2f · Boss ×%.2f", st.playerCount, st.multNormal, st.multElite,
                st.multBoss);
    ImGui::SeparatorText("最近 5 次换主（旧主 → 新主 原因）");
    if (st.recentOwners.empty()) ImGui::TextDisabled("（暂无）");
    for (const auto& line : st.recentOwners) ImGui::TextUnformatted(line.c_str());
    ImGui::SeparatorText("最近 5 条敌人事件");
    if (st.recentEvents.empty()) ImGui::TextDisabled("（暂无）");
    for (const auto& line : st.recentEvents) ImGui::TextUnformatted(line.c_str());
}

}  // namespace qd::sync::enemy

namespace qd::sync {

using namespace enemy;

namespace {

std::string Lower(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

bool DebugMatch(SDK::AEnemyBase_C* en, const std::string& filterLower) {
    if (filterLower.empty()) return true;
    return Lower(ue::ClassName(en)).find(filterLower) != std::string::npos ||
           Lower(ue::Name(en)).find(filterLower) != std::string::npos;
}

Entry* DebugFind(const std::string& filter, bool aliveOnly = true) {
    auto& s = S();
    const std::string f = Lower(filter);
    SDK::ACharacter* ch = ue::LocalCharacter();
    const SDK::FVector me = ch ? ch->K2_GetActorLocation() : SDK::FVector();
    Entry* best = nullptr;
    float bestD = 1e30f;
    for (auto& [id, e] : s.entries) {
        SDK::AEnemyBase_C* en = Valid(e.enemy) ? e.enemy : nullptr;
        if (!en || (aliveOnly && en->bDead) || !DebugMatch(en, f)) continue;
        const float d = Dist(me, en->K2_GetActorLocation());
        if (d < bestD) {
            bestD = d;
            best = &e;
        }
    }
    if (!best) QD_WARN("edbg", "no enemy matches '{}' ({} entries)", filter, s.entries.size());
    return best;
}

void DebugDescribe(Entry& e) {
    auto& s = S();
    SDK::AEnemyBase_C* en = e.enemy;
    const SDK::FVector p = en->K2_GetActorLocation();
    SDK::UAnimMontage* m = en->GetCurrentMontage();
    QD_INFO("edbg", "E {:016X} {} owner=P{} tgt={} mine={} hp={:.0f}/{:.0f} state={} sub={} trap={} dead={} ctrl={} aiOff={} boss={} "
                    "bar={} tier={} pos=({:.0f},{:.0f},{:.0f}) montage={}",
            e.id, ue::ClassName(en), OwnerOf(e.id).slot + 1,
            e.targetSlot < net::kMaxPlayers ? "P" + std::to_string(e.targetSlot + 1) : std::string("-"),
            IsMine(e.id) ? 1 : 0, en->HP, QueryMaxHp(en),
            en->CurrentStateIndex, en->CurrentSubState, en->InTrapMode ? 1 : 0, en->bDead ? 1 : 0, e.controlled ? 1 : 0,
            en->bIsAIDisabled ? 1 : 0, IsBossLike(e, en) ? 1 : 0, e.bossBar ? 1 : 0, TierOf(en), p.X, p.Y, p.Z,
            Valid(m) ? ue::Name(m) : std::string("-"));
    if (Valid(e.spawner)) {
        auto* sp = static_cast<SDK::AEnemySpawner_C*>(e.spawner);
        QD_INFO("edbg", "   spawner {} mode={} inActRange={} builtInTrigger={} spawnOnActivate={} noDmgTillTrap={} woken={} savedAiOff={}",
                ue::Name(sp), static_cast<int>(sp->BehaviourMode), sp->PlayerIsInActivationRange ? 1 : 0,
                sp->EnableBuiltInActivationTrigger ? 1 : 0, sp->SpawnOnActivate ? 1 : 0,
                sp->DisableDamageTillTrapTriggered ? 1 : 0, e.wokenFor == en ? 1 : 0, e.savedAiDisabled ? 1 : 0);
    }
    (void)s;
}

}  // namespace

void DebugEnemyList(const std::string& filter) {
    auto& s = S();
    const std::string f = Lower(filter);
    int n = 0;
    for (auto& [id, e] : s.entries) {
        SDK::AEnemyBase_C* en = Valid(e.enemy) ? e.enemy : nullptr;
        if (!en || !DebugMatch(en, f)) continue;
        DebugDescribe(e);
        ++n;
    }
    QD_INFO("edbg", "list '{}': {} of {} entries (session {}, slot {})", filter, n, s.entries.size(), s.active ? 1 : 0, s.localSlot);
}

bool DebugEnemyGoto(const std::string& filter, float dist, float angleDeg) {
    Entry* e = DebugFind(filter, false);
    SDK::ACharacter* ch = ue::LocalCharacter();
    SDK::APlayerController* pc = ue::LocalController();
    if (!e || !ch || !pc) return false;
    const SDK::FVector p = e->enemy->K2_GetActorLocation();
    const SDK::FVector me = ch->K2_GetActorLocation();
    float dx = me.X - p.X, dy = me.Y - p.Y;
    float len = std::sqrt(dx * dx + dy * dy);
    if (len < 1.0f) { dx = 1; dy = 0; len = 1; }
    // Only stand where there is ground: try 12 directions around the enemy (the one towards us first), trace down from
    // above the enemy, and accept a hit within 6 m of the enemy's height. The first version put players in the sea
    // next to the Whaleking's platform.
    const float base = std::atan2(dy, dx) + angleDeg * 3.14159265f / 180.0f;   // angle: another side of it
    auto groundAt = [&](float x, float y, float& gz) {
        const SDK::FVector top(x, y, p.Z + 500.0f);
        const SDK::FVector bottom(x, y, p.Z - 1500.0f);
        SDK::FHitResult hit{};
        SDK::TArray<SDK::AActor*> ignore;
        const bool blocked = SDK::UKismetSystemLibrary::LineTraceSingle(ch, top, bottom, SDK::ETraceTypeQuery::TraceTypeQuery1, false,
                                                                        ignore, SDK::EDrawDebugTrace::None, &hit, true,
                                                                        SDK::FLinearColor(), SDK::FLinearColor(), 0.0f);
        if (!blocked || !hit.bBlockingHit) return false;
        gz = hit.ImpactPoint.Z;
        return true;
    };
    // The floor the enemy stands on: a spot on that level first (a boss does not step down off its platform to a
    // player below it, so it stood still and never attacked: Grave Guardian), any ground within 6 m after that.
    // (the capsule's bottom: a trace straight down from above would hit the enemy itself)
    float enemyFloor = p.Z;
    bool haveFloor = false;
    if (SDK::UCapsuleComponent* cap = e->enemy->CapsuleComponent; Valid(cap)) {
        enemyFloor = p.Z - cap->CapsuleHalfHeight * cap->RelativeScale3D.Z;
        haveFloor = true;
    }
    SDK::FVector at{};
    bool found = false;
    float usedDist = dist;
    // Around the Whaleking most of a ring lands in the sea: if nothing on the asked ring fits, try a closer ring,
    // then wider ones, so the player still ends up on the nearest real ground instead of not moving at all.
    // (no wider than 1.5x: an 80 m ring once put the host outside the King of Stone's fight)
    // Every ring is tried on the enemy's own floor before any ring accepts other ground: a player put 3.5 m below a
    // Mecha Knight's ledge drew it off the edge, and it fell out of the fight on the machine running it.
    const float rings[] = {1.0f, 0.6f, 1.5f};
    for (int pass = haveFloor ? 0 : 1; pass < 2 && !found; ++pass) {
        for (float k : rings) {
            if (found) break;
            const float rd = std::max(150.0f, dist * k);
            for (int i = 0; i < 24 && !found; ++i) {
                const float a = base + static_cast<float>(i) * 3.14159265f / 12.0f;
                const float x = p.X + std::cos(a) * rd, y = p.Y + std::sin(a) * rd;
                float gz = 0;
                if (!groundAt(x, y, gz)) continue;
                // level with its feet is always right (the King of Stone's feet are 10 m below its centre, outside the 6 m window);
                // otherwise within 6 m of its centre
                if (pass == 0 && std::fabs(gz - enemyFloor) > 30.0f) continue;
                if (pass == 1 && std::fabs(gz - p.Z) > 600.0f) continue;
                at = SDK::FVector(x, y, gz + 110.0f);
                usedDist = rd;
                found = true;
            }
        }
    }
    if (found && usedDist != dist)
        QD_INFO("edbg", "goto {}: nothing at {:.0f} cm, used a {:.0f} cm ring", ue::ClassName(e->enemy), dist, usedDist);
    if (!found) {
        QD_WARN("edbg", "goto {} at ({:.0f},{:.0f},{:.0f}): no ground within {:.0f} cm around it, not moving", ue::ClassName(e->enemy), p.X, p.Y, p.Z, dist);
        return false;
    }
    ch->K2_SetActorLocation(at, false, nullptr, true);
    SDK::FRotator r{};
    r.Yaw = std::atan2(p.Y - at.Y, p.X - at.X) * 180.0f / 3.14159265f;
    pc->SetControlRotation(r);
    QD_INFO("edbg", "goto {} at ({:.0f},{:.0f},{:.0f}), {:.0f} cm away: player to ({:.0f},{:.0f},{:.0f}), enemy floor {:.0f}",
            ue::ClassName(e->enemy), p.X, p.Y, p.Z, dist, at.X, at.Y, at.Z, enemyFloor);
    return true;
}

void DebugEnemyHp(const std::string& filter, float fraction) {
    Entry* e = DebugFind(filter);
    if (!e) return;
    if (!IsMine(e->id) && S().active) {
        QD_WARN("edbg", "hp: {} belongs to P{}, set it there", ue::ClassName(e->enemy), OwnerOf(e->id).slot + 1);
        return;
    }
    const float mx = QueryMaxHp(e->enemy);
    e->enemy->HP = std::max(1.0f, mx * fraction);
    QD_INFO("edbg", "hp {} -> {:.0f}/{:.0f}", ue::ClassName(e->enemy), e->enemy->HP, mx);
}

void DebugEnemyHit(const std::string& filter, float damage) {
    auto& s = S();
    Entry* e = DebugFind(filter);
    if (!e) return;
    const uint8_t owner = OwnerOf(e->id).slot;
    if (s.active && owner != s.localSlot) {
        SDK::FFB_DamageAttributeSet d{};
        d.DamageAmount = damage;
        SendDamageRequest(*e, owner, d);
        QD_INFO("edbg", "hit {} for {:.0f}: sent to its owner P{}", ue::ClassName(e->enemy), damage, owner + 1);
    } else {
        net::MsgDamageRequest m;
        m.enemyId = e->id;
        m.damage = damage;
        m.attackerSlot = s.localSlot;
        ApplyRemoteDamage(*e, m);
        NoteLocalHit(*e, damage);
        QD_INFO("edbg", "hit {} for {:.0f}: applied here (owner), hp now {:.0f}", ue::ClassName(e->enemy), damage, e->enemy->HP);
    }
}

void DebugEnemyWake(const std::string& filter) {
    Entry* e = DebugFind(filter);
    if (!e) return;
    SDK::Params::EnemyBase_C_ActivateTrap p{};
    Call(e->enemy, "ActivateTrap", p);
    QD_INFO("edbg", "wake {} (trap now {})", ue::ClassName(e->enemy), e->enemy->InTrapMode ? 1 : 0);
}

// Dev: how many actors of each class whose name contains `filter` exist right now (projectiles, area effects, ...).
void DebugActorCount(const std::string& filter) {
    const std::string f = Lower(filter);
    static std::vector<SDK::AActor*> all;
    all.clear();
    ActorsOfClass(SDK::AActor::StaticClass(), all);
    std::map<std::string, int> counts;
    for (SDK::AActor* a : all) {
        if (!Valid(a)) continue;
        const std::string cls = ue::ClassName(a);
        if (f.empty() || Lower(cls).find(f) != std::string::npos) ++counts[cls];
    }
    std::string line;
    for (const auto& [cls, n] : counts) {
        line += std::format("{} x{}, ", cls, n);
        if (line.size() > 700) break;
    }
    QD_INFO("edbg", "actors '{}': {} class(es) of {} actors: {}", filter, counts.size(), all.size(), line);
}

void DebugEnemyBars() {
    int n = 0;
    for (SDK::UEnemyHealthBar_base_C* w : EnemyBarWidgets()) {
        const bool en = Valid(w->Enemy) && w->Enemy->IsA(SDK::AEnemyBase_C::StaticClass());
        auto* e = en ? static_cast<SDK::AEnemyBase_C*>(w->Enemy) : nullptr;
        QD_INFO("edbg", "bar {} class={} enemy={} dead={} enemyHp={:.0f} barHp={:.0f}/{:.0f} fadedOut={} opacity={:.2f} vis={}",
                n++, ue::ClassName(w), e ? ue::Name(e) : std::string("-"), e && e->bDead ? 1 : 0, e ? e->HP : 0.0f,
                w->CurrentHP, w->MaxHP, w->FadedOut ? 1 : 0, w->RenderOpacity, static_cast<int>(w->Visibility));
    }
    QD_INFO("edbg", "bars: {}", n);
}

void DebugEnemyInteract(const std::string& filter) {
    Entry* e = DebugFind(filter);
    SDK::ACharacter* ch = ue::LocalCharacter();
    if (!e || !ch) return;
    struct { SDK::AActor* PlayerInteracting; } p{ch};
    const bool ok = Call(e->enemy, "Interact", p);
    QD_INFO("edbg", "interact {} -> {}", ue::ClassName(e->enemy), ok ? "called" : "no Interact function");
}

}  // namespace qd::sync

#endif   // QD_DEV
