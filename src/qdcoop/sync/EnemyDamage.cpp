// QD Coop — enemy sync: damage: every hit is settled on the enemy's owner. See EnemySync.h / EnemyInternal.h.
#include "qdcoop/sync/EnemyInternal.h"

namespace qd::sync::enemy {

// Difficulty: damage the local player takes from anything but another player is scaled (enemies, their projectiles
// and hazards). Only the victim's machine scales it, so a hit is never scaled twice.
bool OnLocalDamagePre(hooks::CallInfo& ci) {
    if (!S().active || !ci.params || ci.object != ue::LocalCharacter()) return false;
    auto* p = static_cast<SDK::Params::FS_PlayerChar_C_TryApplyDamage*>(ci.params);
    if (IsFsPlayer(p->Applier)) return false;
    const float m = DamageMult();
    if (m != 1.0f && std::isfinite(p->DamageToApply.DamageAmount)) p->DamageToApply.DamageAmount *= m;
    return false;
}

// ------------------------------------------------------------------ damage: always settled on the owner

std::string DamageKey(const net::MsgDamageRequest& m) {
    std::string key;
    for (const auto& t : m.damageTags) key += t + ';';
    key += '|';
    for (const auto& d : m.dataTags) key += d.tag + ';';
    return key;
}

std::unique_ptr<DamageTemplate> BuildTemplate(const net::MsgDamageRequest& m) {
    auto t = std::make_unique<DamageTemplate>();

    std::vector<SDK::FGameplayTag> tags;
    for (const auto& name : m.damageTags) {
        SDK::FGameplayTag tag{};
        tag.TagName = ue::MakeName(name);
        if (!tag.TagName.IsNone()) tags.push_back(tag);
    }
    if (!tags.empty()) {
        // Engine-built container so ParentTags is filled too (HasTag with parent matching).
        SDK::UObject* lib = SDK::UBlueprintGameplayTagLibrary::GetDefaultObj();
        SDK::Params::BlueprintGameplayTagLibrary_MakeGameplayTagContainerFromArray p{};
        const auto n = static_cast<int32_t>(tags.size());
        p.GameplayTags = UC::TArray<SDK::FGameplayTag>(tags.data(), n, n);   // read-only input
        if (!Call(lib, "MakeGameplayTagContainerFromArray", p)) return nullptr;
        t->set.DamageTags = p.ReturnValue;
    }

    SDK::UObject* utils = SDK::UFB_DamageAttributeUtilities::GetDefaultObj();
    SDK::FFB_DamageAttributeSet cur = t->set;
    for (const auto& dt : m.dataTags) {
        const SDK::FName n = ue::MakeName(dt.tag);
        t->dataNames.push_back(n);
        if (n.IsNone()) continue;
        SDK::Params::FB_DamageAttributeUtilities_AddDataTagToDamage p{};
        p.Damage = cur;
        p.Tag.TagName = n;
        p.Value = dt.value;
        if (!Call(utils, "AddDataTagToDamage", p)) return nullptr;
        cur = p.ReturnValue;   // engine-owned; intermediates leak once per distinct tag signature (bounded)
    }
    t->set = cur;
    return t;
}

SDK::FFB_DamageAttributeSet* PrepareDamage(const net::MsgDamageRequest& m) {
    auto& cache = S().damageCache;
    const std::string key = DamageKey(m);
    auto it = cache.find(key);
    if (it == cache.end()) {
        auto built = BuildTemplate(m);
        if (!built) {
            QD_WARN(kTag, "could not build damage set for tags '{}'", key);
            return nullptr;
        }
        it = cache.emplace(key, std::move(built)).first;
        QD_DEBUG(kTag, "damage template #{}: '{}'", cache.size(), key);
        if (cache.size() == 256) QD_WARN(kTag, "256 distinct damage tag signatures cached (each keeps a few engine allocations)");
    }
    DamageTemplate& t = *it->second;
    t.set.DamageAmount = m.damage;
    std::memcpy(&t.set.SourceGUID, m.sourceGuid.data(), sizeof(t.set.SourceGUID));
    auto& map = t.set.DataTags;
    for (int32_t i = 0; i < map.NumAllocated(); ++i) {
        if (!map.IsValidIndex(i)) continue;
        auto& pr = map[i];
        for (size_t k = 0; k < t.dataNames.size() && k < m.dataTags.size(); ++k) {
            if (pr.First.TagName == t.dataNames[k]) {
                pr.Second = m.dataTags[k].value;
                break;
            }
        }
    }
    return &t.set;
}

// The owner settles a remote player's hit with the game's own entry point. Applier = the local player character: on
// the simulating machine the enemy should aggro its player 0 anyway, and ownership follows the attacker within 0.5 s.
void ApplyRemoteDamage(Entry& e, const net::MsgDamageRequest& m) {
    auto& s = S();
    SDK::AEnemyBase_C* en = e.enemy;
    if (!Valid(en) || en->bDead || en->HP <= 0.0f) return;
    SDK::ACharacter* ch = ue::LocalCharacter();
    if (!Valid(ch) || s.applyingRemote) return;

    SDK::FFB_DamageAttributeSet* dmg = PrepareDamage(m);
    if (!dmg) return;
    WakeOnHit(e, en);

    auto& p = *s.tadParams;
    const SDK::FVector loc = en->K2_GetActorLocation();
    p.Hit = SDK::FHitResult{};
    p.Hit.Location.X = p.Hit.ImpactPoint.X = loc.X;
    p.Hit.Location.Y = p.Hit.ImpactPoint.Y = loc.Y;
    p.Hit.Location.Z = p.Hit.ImpactPoint.Z = loc.Z;
    p.DamageToApply = *dmg;   // shallow: the BP only reads it (BlueprintReadOnly Parm)
    p.Applier = ch;
    p.HitLocation = loc;
    p.HitLocationIsValid = false;
    p.ReturnValue = false;
    const float before = en->HP;
    s.applyingRemote = true;   // our TryApplyDamage pre hook must not treat this as a local hit
    Call(en, "TryApplyDamage", p);
    s.applyingRemote = false;
    AddThreat(e, m.attackerSlot, m.damage);
    QD_DEBUG(kTag, "slot {} hit {:016X} for {:.1f}: HP {:.1f} -> {:.1f}", m.attackerSlot, m.enemyId, m.damage, before,
             Valid(en) ? en->HP : -1.0f);
    LogEvent(std::format("伤害 P{} → {:04X} {:.0f}", m.attackerSlot + 1, ShortId(m.enemyId), m.damage));
}

void OnDamageRequest(uint8_t fromSlot, const uint8_t* data, size_t size) {
    auto& s = S();
    if (!s.active) return;
    net::MsgDamageRequest m;
    if (!net::Decode(data, size, m)) return;
    if (!std::isfinite(m.damage) || m.damage < 0.0f || m.damage > kMaxDamage) {
        QD_WARN(kTag, "slot {} damage request rejected: damage {}", fromSlot, m.damage);
        return;
    }
    if (m.damageTags.size() > kMaxTags || m.dataTags.size() > kMaxTags) return;
    for (const auto& dt : m.dataTags)
        if (!std::isfinite(dt.value)) return;
    const double now = util::NowSec();
    auto it = s.entries.find(m.enemyId);

    if (s.isHost) {
        if (fromSlot == 0 || fromSlot >= net::kMaxPlayers) return;
        // a hit a client sent back because it stopped owning the enemy while the hit was on its way (the hit
        // itself usually caused that hand-over). The attacker is whoever the host recorded the first time.
        const bool forwarded = (m.flags & net::kDamageForwarded) != 0;
        if (forwarded) {
            if (m.attackerSlot >= net::kMaxPlayers) return;
        } else {
            m.attackerSlot = fromSlot;   // never trust the slot a client claims
            if (it != s.entries.end()) {   // aggro input for the ownership evaluation (rule 1)
                it->second.lastHitSlot = fromSlot;
                it->second.lastHitAt = now;
                it->second.hitAt[fromSlot] = now;
            }
        }
        if (m.flags & net::kDamageHitNotifyOnly) return;   // the owner already settled it locally
        uint8_t owner = OwnerOf(m.enemyId).slot;
        if (forwarded && owner == fromSlot && owner != 0) {
            // the owner itself returned the hit: it has no copy to settle it on
            QD_INFO(kTag, "{:016X}: P{} owns it without a copy, the host takes it", m.enemyId, owner + 1);
            HostSetOwner(m.enemyId, 0, "无副本", false);
            owner = 0;
        }
        if (owner != 0 && MemberPresent(owner)) {   // relay to the owner, with the original attacker filled in
            coop::SendToSlot(owner, net::Channel::Reliable, net::Encode(m));
            LogEvent(std::format("转发 P{} → {:04X} 给 P{}", fromSlot + 1, ShortId(m.enemyId), owner + 1));
            return;
        }
        if (it == s.entries.end()) {
            QD_DEBUG(kTag, "slot {} damage request for unknown enemy {:016X}", fromSlot, m.enemyId);
            return;
        }
        ApplyRemoteDamage(it->second, m);
        return;
    }

    // client: a request the host relayed to us because we own the enemy (aggro is the host's business)
    if (m.flags & net::kDamageHitNotifyOnly) return;
    if (it == s.entries.end()) return;
    if (!IsMine(m.enemyId)) {
        // The enemy changed owner while this hit was on its way to us. It used to be dropped — in play, the first
        // hit of a player on an enemy somebody else owned often did nothing. Hand it back to the host once.
        if ((m.flags & net::kDamageForwarded) == 0) {
            m.flags |= net::kDamageForwarded;
            coop::SendToHost(net::Channel::Reliable, net::Encode(m));
            QD_INFO(kTag, "relayed hit on {:016X} sent back to the host: owner is now P{}", m.enemyId, OwnerOf(m.enemyId).slot + 1);
        }
        return;
    }
    // 1.0.6: we own it but have no living copy (not spawned here, already removed). The hit used to disappear and the
    // enemy could not be hurt until the host noticed our silence. Give it back; the host takes the enemy over.
    if (SDK::AEnemyBase_C* own = it->second.enemy; !Valid(own) || own->bDead) {
        if ((m.flags & net::kDamageForwarded) == 0) {
            m.flags |= net::kDamageForwarded;
            coop::SendToHost(net::Channel::Reliable, net::Encode(m));
            QD_INFO(kTag, "hit on {:016X} sent back to the host: we own it but have no copy", m.enemyId);
        }
        return;
    }
    ApplyRemoteDamage(it->second, m);
}

// ------------------------------------------------------------------ local hits (TryApplyDamage hooks)

bool IsShielded(const SDK::UObject* en) {
    for (const ShieldFrame& f : S().shield)
        if (f.active && f.enemy == en) return true;
    return false;
}

bool IsLocalPlayerSource(SDK::AActor* applier) {
    SDK::ACharacter* ch = ue::LocalCharacter();
    if (!ch) return false;
    SDK::AActor* a = applier;
    for (int depth = 0; depth < 6 && a && Valid(a); ++depth) {
        if (a == ch) return true;
        if (a->Instigator && static_cast<SDK::AActor*>(a->Instigator) == ch) return true;
        a = a->Owner;
    }
    return false;
}

// Follower: forward the hit to the enemy's owner (host: directly; client: via the host, which relays it).
void SendDamageRequest(Entry& e, uint8_t owner, const SDK::FFB_DamageAttributeSet& d) {
    auto& s = S();
    net::MsgDamageRequest m;
    m.enemyId = e.id;
    m.damage = d.DamageAmount;
    const auto& tags = d.DamageTags.GameplayTags;
    for (int32_t i = 0; i < tags.Num() && m.damageTags.size() < kMaxTags; ++i)
        m.damageTags.push_back(tags[i].TagName.GetRawString());
    const auto& map = d.DataTags;
    for (int32_t i = 0; i < map.NumAllocated() && m.dataTags.size() < kMaxTags; ++i) {
        if (!map.IsValidIndex(i)) continue;
        const auto& pr = map[i];
        m.dataTags.push_back({pr.First.TagName.GetRawString(), pr.Second});
    }
    std::memcpy(m.sourceGuid.data(), &d.SourceGUID, sizeof(d.SourceGUID));
    m.attackerSlot = s.localSlot;
    m.flags = 0;
    if (!std::isfinite(m.damage)) return;
    if (s.isHost) {
        e.lastHitSlot = s.localSlot;
        e.lastHitAt = util::NowSec();
        e.hitAt[s.localSlot] = e.lastHitAt;
        coop::SendToSlot(owner, net::Channel::Reliable, net::Encode(m));
    } else {
        coop::SendToHost(net::Channel::Reliable, net::Encode(m));
    }
}

void NoteLocalHit(Entry& e, float damage) {
    auto& s = S();
    const double now = util::NowSec();
    AddThreat(e, s.localSlot, damage);
    if (s.isHost) {
        e.lastHitSlot = s.localSlot;
        e.lastHitAt = now;
        e.hitAt[s.localSlot] = now;
        return;
    }
    if (now - e.lastNotifyAt < kHitNotifySec) return;
    e.lastNotifyAt = now;
    net::MsgDamageRequest m;
    m.enemyId = e.id;
    m.damage = std::isfinite(damage) ? std::clamp(damage, 0.0f, kMaxDamage) : 0.0f;
    m.attackerSlot = s.localSlot;
    m.flags = net::kDamageHitNotifyOnly;
    coop::SendToHost(net::Channel::Reliable, net::Encode(m));
}

// TryApplyDamage on an enemy (any machine):
//  - we own it: settle normally; a local hit is reported to the host as aggro input;
//  - we follow it (AI off): forward the original DamageToApply to its owner, then let the BP run (hit FX, stagger)
//    against a huge temporary HP so nothing is lost locally; post restores HP.
// Frames form a stack because BP overrides that call Parent:TryApplyDamage fire the hook twice (nested).
bool OnTryApplyDamagePre(hooks::CallInfo& ci) {
    auto& s = S();
    ShieldFrame f;
    f.enemy = ci.object;
    // Lane B: our copy of a followed boss runs a call its owner sent (the Whaleking's horn break hurts the whale).
    // The owner's copy took that damage already; forwarding ours would count it twice.
    if (s.active && ci.object && BossSyncReplaying())
        if (auto bi = s.byEnemy.find(ci.object); bi != s.byEnemy.end() && !IsMine(bi->second)) {
            s.shield.push_back(f);
            return true;
        }
    if (s.active && !s.applyingRemote && ci.object && ci.params && !IsShielded(ci.object)) {
        if (Entry* ep = EntryOf(ci.object)) {
            auto* en = static_cast<SDK::AEnemyBase_C*>(ci.object);
            if (!en->bDead) {
                Entry& e = *ep;
                auto* p = static_cast<SDK::Params::EnemyBase_C_TryApplyDamage*>(ci.params);
                const uint8_t owner = OwnerOf(e.id).slot;
                if (owner == s.localSlot) {
                    if (IsLocalPlayerSource(p->Applier)) {
                        WakeOnHit(e, en);
                        NoteLocalHit(e, p->DamageToApply.DamageAmount);
                    }
                } else if (e.controlled && e.controlledEnemy == en) {
                    if (IsLocalPlayerSource(p->Applier)) SendDamageRequest(e, owner, p->DamageToApply);
                    f.active = true;
                    f.savedHp = en->HP;
                    en->HP = kShieldHp;
                }
            }
        }
    }
    if (s.shield.size() > 64) {
        QD_WARN(kTag, "TryApplyDamage shield stack overflow, clearing");
        s.shield.clear();
    }
    s.shield.push_back(f);
    return false;
}

void OnTryApplyDamagePost(hooks::CallInfo& ci) {
    auto& s = S();
    while (!s.shield.empty()) {
        const ShieldFrame f = s.shield.back();
        s.shield.pop_back();
        if (f.active && Valid(f.enemy)) {
            auto* en = const_cast<SDK::AEnemyBase_C*>(static_cast<const SDK::AEnemyBase_C*>(f.enemy));
            en->HP = f.savedHp;
        }
        if (f.enemy == ci.object) break;
    }
}

}  // namespace qd::sync::enemy
