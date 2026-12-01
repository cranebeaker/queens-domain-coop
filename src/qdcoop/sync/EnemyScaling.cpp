// QD Coop — enemy sync: HP / damage scaling by player count and difficulty (EnemyData assets, HpScale). See EnemySync.h / EnemyInternal.h.
#include "qdcoop/sync/EnemyInternal.h"

namespace qd::sync::enemy {

// ------------------------------------------------------------------ HP scaling
// GetMaxHP/Init_HP report through an OUT parameter; a post hook only sees the frame's Locals copy (the real write
// goes to the caller through FFrame::OutParms), so the value cannot be changed from a hook.
// GetMaxHP's body reads EnemyData.HP (it only multiplies by the crown factor), so we scale the EnemyData asset
// instead: Init_HP, GetMaxHP, HP bars and the boss bar all follow. Live enemies keep their HP percentage.
// clients can simulate enemies too, so they scale their own EnemyData with the host's HpScale multipliers.

float PerPlayer(uint8_t tier) {
    const auto h = config::CurrentScaling().hp;   // the host's difficulty
    return tier == kBoss ? h.boss : tier == kElite ? h.elite : h.normal;
}

// Enemy damage to the local player (difficulty): the host's own setting, a client the one the host sent.
float DamageMult() {
    const auto& s = S();
    if (!s.active) return 1.0f;
    if (s.isHost) {
        const int n = std::clamp(coop::PlayerCount(), 1, net::kMaxPlayers);
        return std::max(0.1f, 1.0f + config::CurrentScaling().damage * static_cast<float>(n - 1));
    }
    return std::isfinite(s.hpScale.damage) ? std::clamp(s.hpScale.damage, 0.1f, 10.0f) : 1.0f;
}

float MultFor(uint8_t tier) {
    const auto& s = S();
    if (!s.active) return 1.0f;
    if (s.isHost) {
        const int n = std::clamp(coop::PlayerCount(), 1, net::kMaxPlayers);
        return std::max(0.1f, 1.0f + PerPlayer(tier) * static_cast<float>(n - 1));
    }
    const auto& h = s.hpScale;   // last HpScale from the host (1/1/1 until the first one arrives)
    const float m = tier == kBoss ? h.boss : tier == kElite ? h.elite : h.normal;
    return std::isfinite(m) ? std::max(0.1f, m) : 1.0f;
}

uint8_t ClassTier(const SDK::UObject* en) {
    auto& s = S();
    const void* cls = en->Class;
    if (auto it = s.classTier.find(cls); it != s.classTier.end()) return it->second;
    const std::string path = ue::PathName(en->Class);
    // Elite = minibosses and boss-class enemies without the EnemyData.Boss flag (e.g. Cocker_Boss_00, King_Fishman).
    // Boss adds (NecroZombie_BossAdd, Fisher_KingAdd) and bestiary dummies stay normal.
    const bool add = path.find("Add_") != std::string::npos || path.find("Bestiary") != std::string::npos;
    // bosses whose class names say nothing (no EnemyData.Boss flag, no boss bar before their intro)
    static constexpr const char* kBossClasses[] = {
        "Golem_WhiteTree", "MechaKnight_DualAxe_Mossy", "MechaKnight_MausLance", "DemonSpider_", "Hellbat_",
        "Sipeha_BP", "Dragon_Ros", "Queen_BP", "Whaleking", "FishWifeEvil", "Necronomicon_BP", "JosamiBloodPool"};
    bool named = false;
    for (const char* w : kBossClasses) named = named || path.find(w) != std::string::npos;
    const bool elite = !add && (named || path.find("Miniboss") != std::string::npos ||
                                path.find("Duo") != std::string::npos || path.find("Boss") != std::string::npos ||
                                path.find("King_") != std::string::npos || path.find("Lord_") != std::string::npos);
    const uint8_t t = elite ? kElite : kNormal;
    s.classTier[cls] = t;
    return t;
}

DataInfo* RegisterData(SDK::UEnemyData_C* d) {
    if (!Valid(d)) return nullptr;
    auto [it, inserted] = S().datas.try_emplace(d);
    if (inserted) it->second.orig = d->HP;   // first sight: the asset is still untouched
    return &it->second;
}

bool IsBoss(const Entry& e, SDK::AEnemyBase_C* en) {
    if (e.bossBar) return true;
    SDK::UEnemyData_C* d = en->Data;
    if (!Valid(d)) return false;
    if (d->Boss) return true;
    auto it = S().datas.find(d);
    return it != S().datas.end() && it->second.tier == kBoss;
}

// Registers the enemy's data asset and raises its tier. True if something changed.
bool NoteEnemyTier(SDK::AEnemyBase_C* en, bool bossBar) {
    SDK::UEnemyData_C* d = en->Data;
    if (!Valid(d)) return false;
    const bool isNew = !S().datas.contains(d);
    DataInfo* info = RegisterData(d);
    if (!info) return false;
    uint8_t t = ClassTier(en);
    if (d->Boss || bossBar) t = kBoss;
    bool changed = isNew;
    if (t > info->tier) {
        info->tier = t;
        changed = true;
    }
    return changed;
}

// Both ends (was ApplyHostScaling): EnemyData.HP = original x MultFor(tier), live enemies keep HP %.
void ApplyScaling(const char* reason) {
    auto& s = S();
    struct Change { SDK::UEnemyData_C* d; float want; };
    std::vector<Change> changes;
    for (auto it = s.datas.begin(); it != s.datas.end();) {
        if (!Valid(it->first)) {
            it = s.datas.erase(it);
            continue;
        }
        const float want = it->second.orig * MultFor(it->second.tier);
        if (std::fabs(it->first->HP - want) > 0.001f * std::max(1.0f, want)) changes.push_back({it->first, want});
        ++it;
    }
    if (changes.empty()) return;

    struct Fix { Entry* e; SDK::AEnemyBase_C* en; float frac; float oldHp; float oldMax; };
    std::vector<Fix> fixes;
    for (auto& [id, e] : s.entries) {
        SDK::AEnemyBase_C* en = e.enemy;
        if (!Valid(en) || en->bDead) continue;
        const bool affected = std::any_of(changes.begin(), changes.end(), [&](const Change& c) { return c.d == en->Data; });
        if (!affected) continue;
        const float mx = QueryMaxHp(en);
        if (mx <= 0) continue;
        fixes.push_back({&e, en, std::clamp(en->HP / mx, 0.0f, 1.0f), en->HP, mx});
    }
    for (const Change& c : changes) c.d->HP = c.want;
    for (const Fix& f : fixes) {
        const float mx = QueryMaxHp(f.en);
        if (mx <= 0) continue;
        float hp = f.frac * mx;
        if (f.oldHp > 0 && hp < 1.0f) hp = 1.0f;
        f.en->HP = hp;
        f.e->maxHp = mx;
        f.e->maxHpAt = util::NowSec();
        if (!s.scaleVerified) {
            s.scaleVerified = true;
            if (std::fabs(mx - f.oldMax) < 0.01f)
                QD_WARN(kTag, "HP scaling: GetMaxHP did not change after scaling EnemyData.HP ({} -> {}); scaling has no effect "
                              "on this build", f.oldMax, mx);
            else
                QD_INFO(kTag, "HP scaling verified on {}: max {:.1f} -> {:.1f}", ue::Name(f.en), f.oldMax, mx);
        }
    }
    QD_INFO(kTag, "HP scaling ({}): {} EnemyData asset(s) set, {} live enemies rescaled (players {})", reason,
            changes.size(), fixes.size(), coop::PlayerCount());
}

// Shutdown / session end: put every EnemyData.HP back, clamp live HP to the restored maximum.
void RestoreAllData() {
    auto& s = S();
    int restored = 0;
    for (auto it = s.datas.begin(); it != s.datas.end();) {
        if (!Valid(it->first)) {
            it = s.datas.erase(it);
            continue;
        }
        if (it->first->HP != it->second.orig) {
            it->first->HP = it->second.orig;
            ++restored;
        }
        ++it;
    }
    if (!restored) return;
    for (auto& [id, e] : s.entries) {
        SDK::AEnemyBase_C* en = e.enemy;
        if (!Valid(en) || en->bDead) continue;
        const float mx = QueryMaxHp(en);
        if (mx > 0 && en->HP > mx) en->HP = mx;
    }
    QD_INFO(kTag, "restored {} EnemyData HP value(s)", restored);
}

// Client follower of a HOST-owned enemy: make the local GetMaxHP match the host's (authoritative) maximum, for the
// case where the two ends disagree on an enemy's tier. (Followers of client-owned enemies don't chase each other.)
void ClientMatchMaxHp(Entry& e, SDK::AEnemyBase_C* en, float hostMax, double now) {
    if (hostMax <= 0 || now - e.clientMaxAt < kMaxHpRefreshSec) return;
    e.clientMaxAt = now;
    SDK::UEnemyData_C* d = en->Data;
    if (!Valid(d)) return;
    const float cur = QueryMaxHp(en);
    if (cur <= 0 || std::fabs(cur - hostMax) <= 0.005f * hostMax) return;
    RegisterData(d);
    if (d->HP <= 0) return;
    d->HP = d->HP * hostMax / cur;
    e.maxHpAt = -100;   // refresh the cache
}

bool    IsBossLike(const Entry& e, SDK::AEnemyBase_C* en) { return e.bossBar || TierOf(en) >= kElite; }

void BroadcastHpScale(int count) {
    auto& s = S();
    const auto sc = config::CurrentScaling();
    const auto& h = sc.hp;
    const float extra = static_cast<float>(std::max(0, count - 1));
    net::MsgHpScale m;
    m.normal = 1.0f + h.normal * extra;
    m.elite = 1.0f + h.elite * extra;
    m.boss = 1.0f + h.boss * extra;
    m.damage = 1.0f + sc.damage * extra;
    m.playerCount = static_cast<uint8_t>(std::clamp(count, 1, net::kMaxPlayers));
    s.hpScale = m;
    coop::Broadcast(net::Channel::Reliable, net::Encode(m));
    QD_INFO(kTag, "HpScale -> {} players ({}): normal x{:.2f}, elite x{:.2f}, boss x{:.2f}, damage x{:.2f}", count,
            config::Get().difficulty, m.normal, m.elite, m.boss, m.damage);
}

uint8_t TierOf(SDK::AEnemyBase_C* en) {
    uint8_t t = ClassTier(en);
    if (SDK::UEnemyData_C* d = en->Data; Valid(d)) {
        if (d->Boss) t = kBoss;
        if (auto it = S().datas.find(d); it != S().datas.end()) t = std::max(t, it->second.tier);
    }
    return t;
}

void OnHpScale(uint8_t, const uint8_t* data, size_t size) {
    auto& s = S();
    if (s.isHost) return;
    net::MsgHpScale m;
    if (!net::Decode(data, size, m)) return;
    s.hpScale = m;
    s.rescalePending = true;   // we may simulate enemies too -> same multipliers as the host (next Tick)
    QD_INFO(kTag, "host HP scale: {} players, normal x{:.2f}, elite x{:.2f}, boss x{:.2f}, damage x{:.2f}", m.playerCount,
            m.normal, m.elite, m.boss, m.damage);
}

}  // namespace qd::sync::enemy

namespace qd::sync {

using namespace enemy;

void DifficultyChanged() {
    auto& s = S();
    if (!s.active || !s.isHost) return;
    s.resendHpScale = true;      // next tick: the new values go to everyone
    ApplyScaling("difficulty");  // and the host's own enemies follow now
}

DifficultyInfo GetDifficultyInfo() {
    const auto& s = S();
    DifficultyInfo d;
    d.inSession = s.active;
    d.isHost = !s.active || s.isHost;
    if (s.active && !s.isHost) {
        d.players = s.hpScale.playerCount;
        d.normal = s.hpScale.normal;
        d.elite = s.hpScale.elite;
        d.boss = s.hpScale.boss;
        d.damage = s.hpScale.damage;
        return d;
    }
    const int n = s.active ? std::clamp(coop::PlayerCount(), 1, net::kMaxPlayers) : 2;   // solo: show 2 players
    const auto sc = config::CurrentScaling();
    const float extra = static_cast<float>(n - 1);
    d.players = n;
    d.normal = 1.0f + sc.hp.normal * extra;
    d.elite = 1.0f + sc.hp.elite * extra;
    d.boss = 1.0f + sc.hp.boss * extra;
    d.damage = 1.0f + sc.damage * extra;
    return d;
}

}  // namespace qd::sync
