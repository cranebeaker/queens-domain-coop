// Knights' Domain: party features, shared items: every item a player gets that is not a consumable goes to every
// other player too, used-up keys go from everyone, the host's list of agreed amounts, the join catch-up, pickup claims
// and F5 > Fix > Get back lost party items. See Party.h.
// Threads: game thread only (hooks, ticks, messages, posted F5 actions).
//
// Weapons, gear, necklaces, belts, upgrades, keys, treasures; picked up, from an NPC, a chest, an altar, a boss. Shop
// purchases stay with the buyer, and consumables and coins are traded by hand. Items pass through the game's
// SaveFunctions.AddItemToInventory, hooked here. A one-of-a-kind item (weapon, equippable, unstackable) is given only
// to a player who does not have it yet; anything else in the same amount.
//
// Include order: SDK headers FIRST (see GameQueries.cpp for why).
#include "SDK/Engine_classes.hpp"
#include "SDK/QueensDomain_classes.hpp"
#include "SDK/FS_PlayerChar_classes.hpp"
#include "SDK/FS_ItemData_classes.hpp"
#include "SDK/SaveFunctions_parameters.hpp"
#include "SDK/ItemGetNotification_classes.hpp"
#include "SDK/ItemGetNotification_parameters.hpp"

#include "qdcoop/sync/PartyInternal.h"
#include "qdcoop/sync/Party.h"

#include <algorithm>
#include <filesystem>
#include <fstream>

#include "qdcoop/core/Config.h"
#include "qdcoop/core/Log.h"
#include "qdcoop/core/Unreal.h"
#include "qdcoop/core/Util.h"
#include "qdcoop/sync/BossSync.h"
#include "qdcoop/sync/Coop.h"
#include "qdcoop/sync/CoopInternal.h"
#include "qdcoop/sync/GameQueries.h"
#include "qdcoop/sync/WorldSync.h"
#include "qdcoop/ui/I18n.h"

namespace qd::sync::party {
namespace {

// 1.6.25: a key item that leaves the game when it is used (put in a slot or a door, handed to an NPC): when one
// player uses theirs, everyone else gives theirs up too. Not what unlocks something for each player (shop unlocks,
// the knife belt, the scientist's weapon upgrades).
bool SpentKey(const std::string& path) {
    if (path.find("/Items/KeyItems/") == std::string::npos) return false;
    return path.find("/ShopProgressionKey/") == std::string::npos && path.find("/KnifeBelt/") == std::string::npos &&
           path.find("/ScientistUpgrades/") == std::string::npos && path.find("WeaponUpgradeUnlock") == std::string::npos;
}

bool OneOfAKind(const SDK::UFS_ItemData_C* item) {
    return item->Unstackable;   // a stack (daggers) shares its amount
}

// The item at `path` when it is one the party shares; nullptr otherwise (not an item, a consumable, coins).
SDK::UFS_ItemData_C* SharedItemAt(const std::string& path) {
    SDK::UFS_ItemData_C* item = LoadItem(path);
    return item && Shared(item, path) ? item : nullptr;
}

// What the catch-up (and Get back lost party items) may bring a player up to: gear, which nobody loses in normal play.
// 1.6.17: treasure is sold and key items are used up or handed over, and the agreed amounts only ever grow, so every
// join gave back what had been sold (play test: ten loot sacks, ratty bugs and a necklace sold again). Only weapons,
// equipment and upgrades are topped up, plus the gear kept in the key menu (knife belt, the scientist's weapon upgrades).
bool TopUpAllowed(const SDK::UFS_ItemData_C* item, const std::string& path) {
    if (path.find("KnifeBelt") != std::string::npos || path.find("WeaponUpgradeUnlock") != std::string::npos) return true;
    if (path.find("/Items/Treasure/") != std::string::npos) return false;
    if (item->ShowInKeyMenu) return false;
    return item->Weapon || item->Equippable || path.find("/Items/Upgrades/") != std::string::npos;
}

// The shop is on the screen: what comes in now was bought.
bool ShopOpen() {
    SDK::AFS_PlayerChar_C* p = LocalPlayer();
    return p && p->CurrentShopMenu && InViewport(reinterpret_cast<SDK::UObject*>(p->CurrentShopMenu));
}

// ------------------------------------------------------------------ "got an item" notices

SDK::UObject* g_notice = nullptr;     // the HUD's ItemGetNotification (captured when it is built)
double g_noticeSearchAt = -1e9;

void OnItemNoticeConstructPost(hooks::CallInfo& ci) {
    if ((static_cast<uint32_t>(ci.object->Flags) & static_cast<uint32_t>(SDK::EObjectFlags::ArchetypeObject)) == 0)
        g_notice = ci.object;
}

SDK::UObject* ItemNoticeWidget() {
    if (g_notice && ue::IsValid(g_notice)) return g_notice;
    g_notice = nullptr;
    // built before the hook was there (the mod came up late): look for it, at most every 10 s
    const double now = util::NowSec();
    if (now - g_noticeSearchAt < 10.0) return nullptr;
    g_noticeSearchAt = now;
    SDK::UClass* cls = SDK::UItemGetNotification_C::StaticClass();
    if (!cls) return nullptr;
    auto& objs = SDK::UObject::GObjects;
    for (int i = 0; i < objs->Num() && !g_notice; ++i) {
        SDK::UObject* o = objs->GetByIndex(i);
        if (!o || o->IsDefaultObject() || !o->IsA(cls) || !ue::IsValid(o)) continue;
        if (static_cast<uint32_t>(o->Flags) & static_cast<uint32_t>(SDK::EObjectFlags::ArchetypeObject)) continue;
        g_notice = o;
    }
    return g_notice;
}

// A teammate's share arrived: the game's own "got an item" popup (it waits while the game's own pick-up shows), and a
// short note naming who it came from. Not FS_GameInstance.NotifyGotItem: that starts the pick-up pose and the popup
// stays up.
void NoticeGift(SDK::UFS_ItemData_C* item, int count, uint8_t from) {
    bool popup = false;
    if (SDK::UObject* w = ItemNoticeWidget()) {
        SDK::Params::ItemGetNotification_C_PickedUpItem q{};
        q.ItemDataToShow = item;
        q.ActualItemAcquired = item;
        q.Count = count;
        popup = ue::Call(w, "PickedupItem", q);
    }
    ui::Toast(ui::TrF("party.gift", ItemName(item), NameOf(from)), ui::ToastKind::Info, popup ? 2.5f : 3.0f);
}

// ------------------------------------------------------------------ used-up keys

// The game used up items from the local inventory (TryConsumingItemFromInventory). A key: everyone else's copy goes.
// What went is counted before and after the call (its Success out-parameter is not filled in yet when a Blueprint
// caller's post hook runs).
std::vector<std::pair<std::string, int>> g_consuming;   // nested calls: path, count before

std::string ConsumedPath(hooks::CallInfo& ci) {
    if (Giving() || !ci.params || !coop::InSession() || WorldSyncReplaying() || BossSyncReplaying()) return {};
    auto* p = static_cast<SDK::Params::SaveFunctions_C_TryConsumingItemFromInventory*>(ci.params);
    const std::string path = ue::ToString(p->Item.ObjectID.AssetPathName);
    if (path.empty() || path.size() > net::kMaxItemPathBytes || !SpentKey(path)) return {};
    return path;
}

// ------------------------------------------------------------------ the list of agreed amounts (host)
// The host keeps, per save slot, the list of shared items in that world with the party's agreed amount of each. It
// only ever grows (a player who lost items, a fresh character, never drags everyone down); a catch-up brings each
// player up to it. A friend who joins later (or missed one) is given every listed item they do not have. A save from
// before this list existed starts it from the host's own shared items.

std::map<std::string, int> g_ledger;
int g_ledgerSlot = -1000;

int HostSaveSlot() {
    const int s = QueryActiveSaveSlot();
    return s >= 0 ? s : coop::ActiveSaveSlotCached();
}

std::filesystem::path LedgerPath(int slot) {
    return std::filesystem::path(paths::ModSaved()) / L"shared" / (L"slot" + std::to_wstring(slot) + L".txt");
}

void LedgerSave() {
    std::error_code ec;
    const auto p = LedgerPath(g_ledgerSlot);
    std::filesystem::create_directories(p.parent_path(), ec);
    std::ofstream f(p, std::ios::trunc);
    for (const auto& [path, n] : g_ledger) f << path << "\t" << n << "\n";
}

// A correction file next to the list (slot<n>.add.txt, "path<TAB>amount" lines) raises agreed amounts once and is then
// removed: how a lost amount is put right without touching the running game.
void MergeCorrections(int slot) {
    std::error_code ec;
    const auto add = LedgerPath(slot).replace_extension(L".add.txt");
    if (!std::filesystem::is_regular_file(add, ec)) return;
    int n = 0;
    {
        std::ifstream f(add);
        for (std::string line; std::getline(f, line);) {
            const size_t tab = line.find('\t');
            if (line.empty() || tab == std::string::npos) continue;
            const std::string path = line.substr(0, tab);
            const int amount = std::atoi(line.c_str() + tab + 1);
            if (amount > 0 && amount > g_ledger[path]) {
                g_ledger[path] = amount;
                ++n;
            }
        }
    }
    std::filesystem::remove(add, ec);
    LedgerSave();
    QD_INFO(kTag, "shared-items list of slot {}: {} amount(s) corrected", slot, n);
}

// The list of the host's current save, loaded (or started) when the save changes. False when not in a game.
bool LedgerReady() {
    if (!coop::IsHost() || !LocalPlayer()) return false;
    const int slot = HostSaveSlot();
    if (slot == g_ledgerSlot) return true;
    g_ledgerSlot = slot;
    g_ledger.clear();
    std::error_code ec;
    const auto p = LedgerPath(slot);
    if (std::filesystem::is_regular_file(p, ec)) {
        std::ifstream f(p);
        for (std::string line; std::getline(f, line);) {
            if (line.empty()) continue;
            const size_t tab = line.find('\t');
            const std::string path = line.substr(0, tab);
            int n = tab == std::string::npos ? 0 : std::atoi(line.c_str() + tab + 1);
            if (n <= 0) n = std::max(1, CountOf(path));   // a list from before amounts: what the host has
            g_ledger[path] = std::max(g_ledger[path], n);
        }
        QD_INFO(kTag, "shared-items list of slot {}: {} items", slot, g_ledger.size());
        MergeCorrections(slot);
    }
    // whatever the host has now belongs to the agreement too (things found solo, or before the list kept them): a
    // friend who joins gets everything shared the host owns
    ForEachItem([](SDK::UFS_ItemData_C* it, int n) {
        const std::string path = ue::PathName(it);
        if (Shared(it, path) && ue::Name(it) != "NullWeapon") g_ledger[path] = std::max(g_ledger[path], n);
    });
    LedgerSave();
    QD_INFO(kTag, "shared-items list of slot {} with the host's items: {}", slot, g_ledger.size());
    return true;
}

// The agreed amount of `path` is at least `n` (default: what the host has now).
void LedgerAdd(const std::string& path, int n = -1) {
    if (!LedgerReady()) return;
    if (n < 0) n = CountOf(path);
    int& cur = g_ledger[path];
    if (n <= cur && cur > 0) return;
    cur = std::max({cur, n, 1});
    LedgerSave();
}

// Host: its own inventory up to the agreed amounts (gear only, TopUpAllowed). How many kinds of item it got.
int TopUpFromLedger(const char* logPrefix) {
    int got = 0;
    for (const auto& [path, n] : g_ledger) {
        SDK::UFS_ItemData_C* item = SharedItemAt(path);
        if (!item || !TopUpAllowed(item, path)) continue;
        const int have = CountOf(item);
        const int give = OneOfAKind(item) ? (have > 0 ? 0 : 1) : n - have;
        if (give > 0 && GiveItem(path, give)) {
            QD_INFO(kTag, "{} {} x{} (+{})", logPrefix, path, n, give);
            ++got;
        }
    }
    return got;
}

// Host: send every listed item to one player (they keep only what they lack). GiftArg::TopUp: "bring yours up to
// these amounts"; the friend answers with GiftArg::MyAmounts, its own amounts of the same items, and the host brings
// its own up to those. Either side ends with the higher amount of every shared item.
void SendCatchUp(uint8_t toSlot) {
    if (!LedgerReady() || g_ledger.empty()) return;
    TopUpFromLedger("catch-up: host brought up to");
    std::vector<net::PartyItem> items;
    for (const auto& [path, n] : g_ledger) items.push_back({path, std::clamp(n, 0, 9999)});
    SendItemsChunked(toSlot, net::PartyKind::Gift, static_cast<int32_t>(GiftArg::TopUp), items);
    QD_INFO(kTag, "catch-up: sent the agreed amounts of {} shared items to slot {}", g_ledger.size(), toSlot);
}

bool g_catchUpAsked = false;
uint32_t g_catchUpLife = 0;
double g_catchUpCharSince = 0;

// ------------------------------------------------------------------ pickups and claims
constexpr double kSamePickupSec = 30.0;   // 1.6.19: two shares of one pickup this close together are one item
std::map<std::string, double> g_myPickups;      // pickups this player took (key -> when)
std::map<std::string, double> g_giftedPickups;  // pickups a teammate took and shared with us
// 1.6.23: the host decides who took a pickup. A friend's pickup is claimed with the host first (GiftArg::Claim) and
// shared only once the host says yes (ClaimYours); a pickup someone else already has is given back (ClaimTaken). The
// host's own pickups are checked against the same list. One pickup is one item, however close together two players
// grab it.
struct PendingClaim { std::string path; int count = 0; double at = 0; };
// friend: claims waiting for the host's answer, oldest first. One pickup can give several items (a belt with its
// daggers): each is a claim of its own under the same key, and the host answers each one.
std::multimap<std::string, PendingClaim> g_pendingClaims;
std::map<std::string, uint8_t> g_claims;               // host: pickup key -> the slot that has it
constexpr double kClaimWaitSec = 4.0;                   // no answer this long (an older host): shared anyway

void ShareItem(const std::string& path, int count, const std::string& pickupKey) {
    LedgerAdd(path);
    NoteBigMoment();
    net::MsgParty m;
    m.kind = net::PartyKind::Gift;
    m.toSlot = net::kPartyAll;
    m.arg = static_cast<int32_t>(GiftArg::Share);
    m.text = pickupKey;
    m.items.push_back({path, count});
    Send(m);
    QD_INFO(kTag, "shared {} x{} with the party", path, count);
}

// Our copy of an item goes again (posted: not from inside the game's own AddItemToInventory).
void GiveBack(const std::string& path, int n) {
    gamethread::Post([path, n] { TakeItem(path, n); });
}

}  // namespace

bool Shared(const SDK::UFS_ItemData_C* item, const std::string& path) {
    if (!item || item->Consumable || path == kCoinItem) return false;
    // 1.6.25: keys and quest items are shared again (1.6.18 to 1.6.24 kept them with whoever picked them up): everyone
    // gets one, and using one up (a slot, a door, an NPC) takes it from everyone (SpentKey, OnKeyConsumed).
    return true;
}

bool IsSharedItem(const std::string& path) { return SharedItemAt(path) != nullptr; }

void SharedItemsWorldChanged() { g_consuming.clear(); }

bool OnKeyConsumePre(hooks::CallInfo& ci) {
    const std::string path = ConsumedPath(ci);
    if (g_consuming.size() > 64) g_consuming.clear();   // a lost post callback must not grow this forever
    g_consuming.push_back({path, path.empty() ? 0 : CountOf(path)});
    return false;
}

void OnKeyConsumed(hooks::CallInfo&) {
    MarkInventoryDirty();
    if (g_consuming.empty()) return;
    const auto [path, before] = g_consuming.back();
    g_consuming.pop_back();
    if (path.empty()) return;
    const int used = before - CountOf(path);
    if (used <= 0) return;
    net::MsgParty m;
    m.kind = net::PartyKind::KeyUsed;
    m.toSlot = net::kPartyAll;
    m.items.push_back({path, used});
    Send(std::move(m));
    QD_INFO(kTag, "used up {} x{}: everyone else gives theirs up", path, used);
}

void ReceiveKeyUsed(const net::MsgParty& m) {
    for (const auto& it : m.items) {
        if (!SpentKey(it.path)) continue;
        const int n = std::min(std::max(it.count, 1), CountOf(it.path));
        if (n <= 0) {
            QD_INFO(kTag, "{} used up {}: none here", NameOf(m.fromSlot), it.path);
            continue;
        }
        const bool ok = TakeItem(it.path, n);
        QD_INFO(kTag, "{} used up {}: ours went too (x{}){}", NameOf(m.fromSlot), it.path, n, ok ? "" : " FAILED");
        if (ok) ui::Toast(ui::TrF("party.key_used", ItemName(it.path), NameOf(m.fromSlot)), ui::ToastKind::Info, 3.0f);
    }
}

// Client: a few seconds into a world, ask the host for the shared items this player may have missed.
void TickCatchUp(double now) {
    SDK::AFS_PlayerChar_C* p = LocalPlayer();
    if (!coop::InSession() || coop::IsHost() || !p) {
        g_catchUpLife = 0;
        g_catchUpAsked = false;
        return;
    }
    if (CharacterLife() != g_catchUpLife) {
        g_catchUpLife = CharacterLife();
        g_catchUpCharSince = now;
        g_catchUpAsked = false;
    }
    if (g_catchUpAsked || now - g_catchUpCharSince < 6.0 || GameBusy()) return;
    g_catchUpAsked = true;
    SendTo(0, net::PartyKind::Gift, 0, static_cast<int32_t>(GiftArg::AskList));
}

void OnItemAdded(hooks::CallInfo& ci) {
    MarkInventoryDirty();
    if (Giving() || !ci.params || !coop::InSession() || WorldSyncReplaying() || BossSyncReplaying()) return;
    if (!ue::LocalCharacter()) return;
    auto* p = static_cast<SDK::Params::SaveFunctions_C_AddItemToInventory*>(ci.params);
    const std::string path = ue::ToString(p->Item.ObjectID.AssetPathName);
    if (path.empty() || p->Count <= 0 || path.size() > net::kMaxItemPathBytes) return;
    SDK::UFS_ItemData_C* item = SharedItemAt(path);
    if (!item) return;
    const int count = OneOfAKind(item) ? 1 : std::clamp(p->Count, 1, 9999);
    // 1.6.11: a pickup someone already took (still on the ground here for a moment): no second copy
    if (PickupPauseActive() && WorldSyncPickupTaken(PickupPauseOwner())) {
        QD_INFO(kTag, "{} came from a pickup someone already took: given back", path);
        GiveBack(path, p->Count);
        ui::Toast(ui::Tr("party.already_taken"), ui::ToastKind::Info, 3.0f);
        return;
    }
    if (ShopOpen()) {
        QD_INFO(kTag, "item {} x{} bought (shop open): not shared", path, p->Count);
        return;
    }
    // 1.6.19: two players can grab one pickup in the same moment: each game gives its own player the item and shares
    // it, and both ended up with two (play test: one wind charge became two). The share names the pickup; a player
    // who took the same pickup keeps the one they have (ReceiveGift).
    std::string pickupKey;
    if (PickupPauseActive()) pickupKey = WorldSyncPickupKey(PickupPauseOwner());
    if (pickupKey.empty()) {
        if (SDK::UObject* recent = RecentInteractPickup(3.0)) pickupKey = WorldSyncPickupKey(recent);
    }
    if (!pickupKey.empty()) {
        const double tNow = util::NowSec();
        if (auto it = g_giftedPickups.find(pickupKey); it != g_giftedPickups.end() && tNow - it->second < kSamePickupSec) {
            // a teammate's share of this very pickup arrived first: ours is the second copy
            QD_INFO(kTag, "{}: a teammate took the same pickup a moment earlier, ours given back", path);
            GiveBack(path, p->Count);
            return;
        }
        g_myPickups[pickupKey] = tNow;
        if (coop::IsHost()) {
            auto local = coop::LocalSlot();
            if (auto c = g_claims.find(pickupKey); c != g_claims.end() && local && c->second != *local) {
                // P(c) took it a moment earlier: their share of it is skipped here (g_myPickups), so the one we hold
                // is our copy of theirs. Nothing more is shared.
                QD_INFO(kTag, "{}: P{} took this pickup first; ours counts as their shared copy", path, c->second + 1);
                return;
            }
            if (local) g_claims[pickupKey] = *local;
        } else {
            g_pendingClaims.emplace(pickupKey, PendingClaim{path, count, tNow});
            net::MsgParty c;
            c.kind = net::PartyKind::Gift;
            c.toSlot = 0;
            c.arg = static_cast<int32_t>(GiftArg::Claim);
            c.text = pickupKey;
            c.items.push_back({path, count});
            Send(std::move(c));
            QD_INFO(kTag, "{}: asked the host whether this pickup is ours", path);
            return;
        }
    }
    ShareItem(path, count, pickupKey);
}

// Friend: a claim the host never answered is shared anyway (the old behaviour).
void TickClaims(double now) {
    for (auto it = g_pendingClaims.begin(); it != g_pendingClaims.end();) {
        if (now - it->second.at < kClaimWaitSec) {
            ++it;
            continue;
        }
        QD_WARN(kTag, "{}: no answer from the host about this pickup, shared anyway", it->second.path);
        ShareItem(it->second.path, it->second.count, it->first);
        it = g_pendingClaims.erase(it);
    }
}

void LedgerLower(const std::string& path, int left) {
    if (!LedgerReady()) return;
    if (auto it = g_ledger.find(path); it != g_ledger.end() && it->second > left) {
        it->second = left;
        LedgerSave();
    }
}

void ReceiveGift(const net::MsgParty& m) {
    const auto arg = static_cast<GiftArg>(m.arg);
    if (arg == GiftArg::AskList) {   // a friend asks for the shared items they may have missed
        if (coop::IsHost()) SendCatchUp(m.fromSlot);
        return;
    }
    if (arg == GiftArg::Claim) {   // host: a friend took a pickup
        if (!coop::IsHost() || m.text.empty()) return;
        auto c = g_claims.find(m.text);
        const bool theirs = c == g_claims.end() || c->second == m.fromSlot;
        if (theirs) g_claims[m.text] = m.fromSlot;
        net::MsgParty r;
        r.kind = net::PartyKind::Gift;
        r.toSlot = m.fromSlot;
        r.arg = static_cast<int32_t>(theirs ? GiftArg::ClaimYours : GiftArg::ClaimTaken);
        r.text = m.text;
        Send(std::move(r));
        QD_INFO(kTag, "pickup claim from {}: {}", NameOf(m.fromSlot), theirs ? "theirs" : "already taken");
        return;
    }
    if (arg == GiftArg::ClaimYours || arg == GiftArg::ClaimTaken) {   // friend: the host's answer to a claim
        auto pc = g_pendingClaims.lower_bound(m.text);   // the oldest claim of this pickup
        if (pc == g_pendingClaims.end() || pc->first != m.text) return;
        const PendingClaim claim = pc->second;
        g_pendingClaims.erase(pc);
        if (arg == GiftArg::ClaimYours) {
            ShareItem(claim.path, claim.count, m.text);
        } else {
            // a teammate took it first: their share of it is skipped here (g_myPickups), so the one we hold is our copy
            // of theirs. Nothing more is shared.
            QD_INFO(kTag, "{}: a teammate took this pickup first (host); ours counts as their shared copy", claim.path);
        }
        return;
    }
    if (arg == GiftArg::Lowered) {   // 1.6.22: a friend removed shared items in F5 > Inventory: the agreed amount goes down too
        if (coop::IsHost() && LedgerReady()) {
            bool changed = false;
            for (const auto& it : m.items)
                if (auto l = g_ledger.find(it.path); l != g_ledger.end() && l->second > std::max(0, it.count)) {
                    l->second = std::max(0, it.count);
                    changed = true;
                    QD_INFO(kTag, "{} removed {}: agreed amount now {}", NameOf(m.fromSlot), it.path, l->second);
                }
            if (changed) LedgerSave();
        }
        return;
    }
    const bool topUp = arg == GiftArg::TopUp || arg == GiftArg::MyAmounts;
    if (!topUp && !m.text.empty()) {
        const double tNow = util::NowSec();
        std::erase_if(g_myPickups, [tNow](const auto& kv) { return tNow - kv.second > kSamePickupSec; });
        std::erase_if(g_giftedPickups, [tNow](const auto& kv) { return tNow - kv.second > kSamePickupSec; });
        if (g_myPickups.count(m.text)) {
            QD_INFO(kTag, "{} took the same pickup as us at the same moment: one each", NameOf(m.fromSlot));
            return;
        }
        if (coop::IsHost() && !g_claims.count(m.text)) g_claims[m.text] = m.fromSlot;
        g_giftedPickups[m.text] = tNow;
    }
    int got = 0;
    const bool many = m.items.size() > 3;
    std::vector<net::PartyItem> asked;   // TopUp: our own amounts of the same items go back to the host
    for (const auto& it : m.items) {
        SDK::UFS_ItemData_C* item = LoadItem(it.path);
        if (!item) {
            QD_WARN(kTag, "shared item {} not found", it.path);
            continue;
        }
        if (arg == GiftArg::TopUp) asked.push_back({it.path, 0});
        if (!Shared(item, it.path)) continue;   // consumables and coins are traded, never shared
        const bool unique = OneOfAKind(item);
        if (coop::IsHost()) LedgerAdd(it.path, arg == GiftArg::MyAmounts ? it.count : -1);   // the agreement only grows
        if (topUp && !TopUpAllowed(item, it.path)) continue;
        if (arg == GiftArg::MyAmounts) continue;   // the host: TopUpFromLedger below brings it up to the agreed amounts
        const int have = CountOf(item);
        // 1.6.20: an upgrade above the agreed amount is a doubled pickup (two players taking it at the same moment
        // before 1.6.19: one wind charge became two for both): the extra goes. The host's amounts are the agreement.
        if (arg == GiftArg::TopUp && !unique && it.count > 0 && have > it.count &&
            it.path.find("/Items/Upgrades/") != std::string::npos) {
            const int extra = have - it.count;
            const bool ok = TakeItem(it.path, extra);
            QD_INFO(kTag, "catch-up: {} brought down to the agreed {} (-{}){}", it.path, it.count, extra, ok ? "" : " FAILED");
            continue;
        }
        int count;
        if (unique) count = have > 0 || (topUp && it.count <= 0) ? 0 : 1;
        else if (topUp) count = std::max(0, std::min(it.count, 9999) - have);   // up to the other's amount
        else count = std::clamp(it.count, 1, 9999);
        if (count <= 0) continue;
        if (GiveItem(it.path, count)) {
            QD_INFO(kTag, "got shared item {} x{} from {}", it.path, count, NameOf(m.fromSlot));
            ++got;
            if (!topUp) NoteBigMoment();
            if (!many) NoticeGift(item, count, m.fromSlot);
        } else {
            QD_WARN(kTag, "shared item {} x{} could not be added", it.path, count);
        }
    }
    if (many && got > 0) ui::Toast(ui::TrF("party.gift_many", got), ui::ToastKind::Info, 4.0f);
    // the friend's side of the catch-up: tell the host its own amounts, so the host is brought up too
    if (arg == GiftArg::TopUp && !coop::IsHost() && !asked.empty()) {
        for (auto& a : asked) a.count = std::clamp(CountOf(a.path), 0, 9999);
        SendItemsChunked(0, net::PartyKind::Gift, static_cast<int32_t>(GiftArg::MyAmounts), asked);
    }
    if (arg == GiftArg::MyAmounts && coop::IsHost()) TopUpFromLedger("catch-up: host brought up to");
}

void AddSharedItemHooks(std::vector<hooks::HookId>& out) {
    out.push_back(hooks::AddPost("/Game/Blueprints/SaveSystem/SaveFunctions.SaveFunctions_C:AddItemToInventory", OnItemAdded));
    out.push_back(hooks::AddPre("/Game/Blueprints/SaveSystem/SaveFunctions.SaveFunctions_C:TryConsumingItemFromInventory",
                                OnKeyConsumePre));
    out.push_back(hooks::AddPost("/Game/Blueprints/SaveSystem/SaveFunctions.SaveFunctions_C:TryConsumingItemFromInventory",
                                 OnKeyConsumed));
    out.push_back(hooks::AddPost("/Game/UI/HUD/Widgets/ItemGetNotification.ItemGetNotification_C:Construct",
                                 OnItemNoticeConstructPost));
}

}  // namespace qd::sync::party

namespace qd::sync {

// 1.6.10, F5 > Fix: the host gets back every shared item the party agreed on and it lacks (a game over or a death
// reload took it). 1.6.17: gear only (TopUpAllowed), no sold treasure back.
void PartyRestoreItems() {
    gamethread::Post([] {
        using namespace party;
        if (!coop::InSession() || !coop::IsHost() || !LedgerReady()) {
            ui::Toast(ui::Tr("fix.restore_none"), ui::ToastKind::Info, 4.0f);
            return;
        }
        const int got = TopUpFromLedger("restore:");
        if (got) NoteBigMoment();
        ui::Toast(got ? ui::TrF("fix.restore_done", got) : ui::Tr("fix.restore_none"), ui::ToastKind::Success, 5.0f);
    });
}

// 1.6.20, F5 > Fix: the join catch-up on demand. Everyone's shared gear comes up to the agreed amounts and a doubled
// upgrade comes down to them (a friend's press asks the host, which sends it to that friend).
void PartyFixItems() {
    gamethread::Post([] {
        if (!coop::InSession()) return;
        if (coop::IsHost()) {
            for (const auto& m : coop::Members())
                if (m.present && !m.isLocal) party::SendCatchUp(m.slot);
        } else {
            party::SendTo(0, net::PartyKind::Gift, 0, static_cast<int32_t>(party::GiftArg::AskList));
        }
        ui::Toast(ui::Tr("fix.items_done"), ui::ToastKind::Info, 4.0f);
    });
}

void PartyHostNewGame(int slot) {
    std::error_code ec;
    std::filesystem::remove(party::LedgerPath(slot), ec);
    if (party::g_ledgerSlot == slot) party::g_ledgerSlot = -1000;
}

}  // namespace qd::sync
