// QD Coop — enemy sync: boss bars and the small enemy health bars. See EnemySync.h / EnemyInternal.h.
#include "qdcoop/sync/EnemyInternal.h"

namespace qd::sync::enemy {

// Every enemy whose health bar is on the screen, whoever turned it on (the game or a remote event), with when it was
// first seen dead. The game takes a bar down at the end of the death it plays itself; an enemy killed another way (by
// a teammate's hit landing at the same moment, a remote Died) could keep its bar forever. TickBars takes it down.

void OnBossBarPost(hooks::CallInfo& ci, bool on) {
    auto& s = S();
    if (!ci.params) return;
    if (SDK::AEnemyBase_C* b = static_cast<SDK::Params::FS_PlayerChar_C_ActivateBossHPBar*>(ci.params)->Enemy) {
        if (on) s.barsOn.emplace(b, -1.0);
        else s.barsOn.erase(b);
    }
    if (!s.active) return;
    // ActivateBossHPBar / DeactivateBossHPBar share the layout {AEnemyBase_C* Enemy; UEnemyData_C* Group;}
    SDK::AEnemyBase_C* en = static_cast<SDK::Params::FS_PlayerChar_C_ActivateBossHPBar*>(ci.params)->Enemy;
    if (!Valid(en)) return;
    Entry* ep = EntryOf(en);
    if (!ep) return;
    const uint64_t id = ep->id;
    if (on && !ep->bossBar) {
        ep->bossBar = true;
        if (NoteEnemyTier(en, true)) ApplyScaling("boss bar");   // calls GetMaxHP (ProcessEvent)
    }
    if (on && !s.wakingLocal && !s.callingBossBar) AnnounceRise(*ep, en, false, "boss bar");
    if (IsMine(id)) SendEvent(id, on ? net::EnemyEventType::BossBarOn : net::EnemyEventType::BossBarOff, 0);
}

void CallBossBar(SDK::AEnemyBase_C* en, bool on) {
    SDK::ACharacter* ch = ue::LocalCharacter();
    if (!IsFsPlayer(ch)) return;
    SDK::Params::EnemyBase_C_Enemy_GetBossInfo bi{};
    Call(en, "Enemy_GetBossInfo", bi);
    S().callingBossBar = true;
    if (on) {
        SDK::Params::FS_PlayerChar_C_ActivateBossHPBar p{};
        p.Enemy = en;
        p.Group = bi.Group__optional_;
        Call(ch, "ActivateBossHPBar", p);
    } else {
        SDK::Params::FS_PlayerChar_C_DeactivateBossHPBar p{};
        p.Enemy = en;
        p.Group = bi.Group__optional_;
        Call(ch, "DeactivateBossHPBar", p);
    }
    S().callingBossBar = false;
}

// A health bar whose enemy has been dead for 1.5 s comes down (the game's own death sequence is done by then or
// is not coming); a bar whose enemy is gone is forgotten.
void TickBars(double now) {
    auto& s = S();
    if (now < s.barsNextAt || s.barsOn.empty()) return;
    s.barsNextAt = now + 0.5;
    for (auto it = s.barsOn.begin(); it != s.barsOn.end();) {
        SDK::AEnemyBase_C* en = it->first;
        if (!Valid(en) || !en->IsA(SDK::AEnemyBase_C::StaticClass())) {
            it = s.barsOn.erase(it);
            continue;
        }
        if (!en->bDead) {
            it->second = -1.0;
            ++it;
            continue;
        }
        if (it->second < 0) it->second = now;
        if (now - it->second < 1.5) {
            ++it;
            continue;
        }
        QD_INFO(kTag, "{}: dead for 1.5 s with its health bar still up, taking it down", ue::Name(en));
        it = s.barsOn.erase(it);
        CallBossBar(en, false);   // its post hook finds nothing left to erase
        if (Entry* e = EntryOf(en)) e->bossBar = false;
    }
}

// 1.6.5: the small health bar the game shows over the enemy a player last hit (EnemyHealthBar_base). It goes away when
// the game's own death of that enemy reaches it; an enemy killed by a teammate dies here by a remote Died, and its bar
// stayed up showing the health it had (play test: "health persists when my friend gets the killing blow"). A bar whose
// enemy has been dead for 1.5 s is told its target died. Finding the bars walks GObjects, so it only runs for a few
// seconds after a death this machine learns of (a remote Died, a copy we kill: WatchBars).
std::vector<SDK::UEnemyHealthBar_base_C*> EnemyBarWidgets() {
    std::vector<SDK::UEnemyHealthBar_base_C*> out;
    SDK::UClass* cls = SDK::UEnemyHealthBar_base_C::StaticClass();
    auto* arr = SDK::UObject::GObjects.GetTypedPtr();
    if (!Valid(cls) || !arr) return out;
    for (int32_t i = 0, n = arr->Num(); i < n; ++i) {
        SDK::UObject* o = arr->GetByIndex(i);
        if (!o || !o->IsA(cls) || ue::Name(o).starts_with("Default__")) continue;
        out.push_back(static_cast<SDK::UEnemyHealthBar_base_C*>(o));
    }
    return out;
}

void TickEnemyBars(double now) {
    auto& s = S();
    auto& deadSince = s.barDeadSince;   // bar -> when its enemy was first seen dead
    if (now >= s.barWatchUntil) {
        deadSince.clear();
        return;
    }
    if (now < s.enemyBarsNextAt) return;
    s.enemyBarsNextAt = now + 0.5;
    std::map<const void*, double> keep;
    for (SDK::UEnemyHealthBar_base_C* w : EnemyBarWidgets()) {
        if (w->FadedOut) continue;
        // the game reuses one bar: after a teammate's kill the enemy is removed while its bar still shows (test:
        // 38/39 left on a bar whose enemy no longer existed). A bar that never had a target has MaxHP 0.
        const bool gone = !Valid(w->Enemy);
        if (gone && w->MaxHP <= 0) continue;
        if (!gone && !w->Enemy->IsA(SDK::AEnemyBase_C::StaticClass())) continue;
        auto* en = gone ? nullptr : static_cast<SDK::AEnemyBase_C*>(w->Enemy);
        if (en && !en->bDead) continue;
        auto it = deadSince.find(w);
        const double since = it != deadSince.end() ? it->second : now;
        if (now - since < 1.5) {
            keep[w] = since;
            continue;
        }
        if (en && en->HP > 0) en->HP = 0;
        alignas(16) uint8_t none[16] = {};
        Call(w, "TargetRemovedViaDeath", none);
        QD_INFO(kTag, "{}: {} for 1.5 s with its health bar still showing {:.0f}, bar told it died",
                en ? ue::Name(en) : std::string("an enemy"), en ? "dead" : "gone", w->CurrentHP);
    }
    deadSince.swap(keep);
}

}  // namespace qd::sync::enemy
