// Knights' Domain: party features, the shared part: state, messages, the game's busy state, inventory primitives.
// Threads: game thread only.
//
// Include order: SDK headers FIRST (see GameQueries.cpp for why).
#include "SDK/Engine_classes.hpp"
#include "SDK/QueensDomain_classes.hpp"
#include "SDK/UMG_parameters.hpp"
#include "SDK/FS_GameInstance_classes.hpp"
#include "SDK/FS_PlayerChar_classes.hpp"
#include "SDK/DialogueManager_classes.hpp"
#include "SDK/ReadTextUI_classes.hpp"
#include "SDK/FS_SaveSlot_classes.hpp"
#include "SDK/FS_ItemData_classes.hpp"
#include "SDK/SaveFunctions_parameters.hpp"

#include "qdcoop/sync/PartyInternal.h"

#include <algorithm>
#include <unordered_map>

#include "qdcoop/core/Log.h"
#include "qdcoop/core/Unreal.h"
#include "qdcoop/sync/Coop.h"
#include "qdcoop/sync/GameQueries.h"
#include "qdcoop/ui/I18n.h"

namespace qd::sync::party {

State& S() {
    static State s;
    return s;
}

// ------------------------------------------------------------------ messages

std::string NameOf(uint8_t slot) { return coop::MemberName(slot); }

void Send(net::MsgParty m) {
    auto slot = coop::LocalSlot();
    if (!slot || !coop::InSession()) return;
    m.fromSlot = *slot;
    const auto bytes = net::Encode(m);
    if (!coop::IsHost()) {
        coop::Broadcast(net::Channel::Reliable, bytes);   // to the host, who passes it on
        return;
    }
    if (m.toSlot == net::kPartyAll) coop::Broadcast(net::Channel::Reliable, bytes);
    else if (m.toSlot != *slot) coop::SendToSlot(m.toSlot, net::Channel::Reliable, bytes);
}

void SendTo(uint8_t to, net::PartyKind kind, uint32_t id, int32_t arg, int32_t a) {
    net::MsgParty m;
    m.kind = kind;
    m.toSlot = to;
    m.id = id;
    m.arg = arg;
    m.a = a;
    Send(std::move(m));
}

void SendItemsChunked(uint8_t toSlot, net::PartyKind kind, int32_t arg, const std::vector<net::PartyItem>& items) {
    net::MsgParty m;
    m.kind = kind;
    m.toSlot = toSlot;
    m.arg = arg;
    for (const auto& it : items) {
        m.items.push_back(it);
        if (m.items.size() == net::kMaxPartyItems) {
            Send(m);
            m.items.clear();
        }
    }
    if (!m.items.empty()) Send(m);
}

// ------------------------------------------------------------------ the game's own state

namespace {

GameState g_game;
uint32_t g_life = 1;
const void* g_lifeChar = nullptr;
const void* g_lifeWorld = nullptr;
int32_t g_lifeIndex = -1;

SDK::UObject* AsObject(void* p) { return reinterpret_cast<SDK::UObject*>(p); }

// The widget is in the viewport and not hidden: some of the game's menus stay added and are only collapsed on close.
bool Shown(SDK::UObject* widget) {
    if (!InViewport(widget)) return false;
    static SDK::UFunction* fn = nullptr;   // UWidget::IsVisible
    if (!ue::IsValid(fn)) fn = ue::FindFunction(widget, "IsVisible");
    if (!fn) return true;
    SDK::Params::Widget_IsVisible q{};
    ue::CallFunction(widget, fn, &q);
    return q.ReturnValue;
}

// Which of the game's menus is on the screen, or nullptr. The player's menu pointers are not always cleared on close,
// so each is checked against the screen. (Not FB_BPHelpers::IsInUIInputMode: it stays true in plain play after the
// game or our overlay touched the input mode, which held revives back with no menu open.)
const char* MenuOnScreen(SDK::AFS_PlayerChar_C* p) {
    if (p->IsInGameplayModal) return "modal";
    if (p->ReadTextUI && ue::IsValid(AsObject(p->ReadTextUI)) && p->ReadTextUI->IsOpen) return "sign";
    const std::pair<void*, const char*> menus[] = {
        {p->CurrentShopMenu, "shop"}, {p->CurrentSaveMenu, "checkpoint"}, {p->CurrentGameMenu, "game menu"},
        {p->ActiveSaveTPUI, "teleporter"}};
    // (Not KeyMenu: the key-use menu stays added and visible once shown, hiding only its contents; while it is
    // really open the game holds the player in a gameplay modal, caught above.)
    for (const auto& [m, why] : menus)
        if (m && Shown(AsObject(m))) return why;
    return nullptr;
}

}  // namespace

bool InViewport(SDK::UObject* widget) {
    if (!widget || !ue::IsValid(widget)) return false;
    static SDK::UFunction* fn = nullptr;   // UUserWidget::IsInViewport: the same function for every widget
    if (!ue::IsValid(fn)) fn = ue::FindFunction(widget, "IsInViewport");
    if (!fn) return false;
    SDK::Params::UserWidget_IsInViewport q{};
    ue::CallFunction(widget, fn, &q);
    return q.ReturnValue;
}

void UpdateGameState(SDK::AFS_PlayerChar_C* p) {
    SDK::UWorld* w = ue::World();
    const int32_t index = p ? p->Index : -1;
    // 1.6.7: a character at the address of the one that went down is not it after a reload: a new world (the title
    // screen in between is one too) or another object index is a new life as well
    if (w != g_lifeWorld) {
        ++g_life;
        g_lifeWorld = w;
    }
    if (p && (p != g_lifeChar || index != g_lifeIndex)) {
        ++g_life;
        g_lifeChar = p;
        g_lifeIndex = index;
    }

    GameState g;
    g.noPlayer = !p;
    if (p) {
        SDK::UGameInstance* gi = w && ue::IsValid(w->OwningGameInstance) ? w->OwningGameInstance : nullptr;
        if (gi && gi->IsA(SDK::UFS_GameInstanceBase::StaticClass()))
            g.loading = static_cast<SDK::UFS_GameInstanceBase*>(gi)->bLoadingMap;
        SDK::UClass* fsGi = SDK::UFS_GameInstance_C::StaticClass();
        if (gi && fsGi && gi->IsA(fsGi) && static_cast<SDK::UFS_GameInstance_C*>(gi)->InCutscene) g.cutscene = true;
        if (p->InIntroCutscene || (p->CurrentCutsceneManager && ue::IsValid(AsObject(p->CurrentCutsceneManager))))
            g.cutscene = true;
        if (p->DialogueManager && ue::IsValid(p->DialogueManager) && p->DialogueManager->RunningDialogue) g.dialogue = true;
        // LockInputForLoadingOrCutscene ignores both; one alone is a short pause of the game's (a pick-up, a hit)
        if (SDK::APlayerController* pc = ue::LocalController(); pc && ue::IsValid(pc))
            g.inputLocked = pc->IsMoveInputIgnored() && pc->IsLookInputIgnored();
        g.uiWhy = MenuOnScreen(p);
        g.uiMode = g.uiWhy != nullptr;
    }
    g_game = g;
}

const GameState& Game() { return g_game; }
bool GameUiBusy() { return g_game.Busy(); }
bool GameBusy() { return g_game.Busy() || ui::IsMenuOpen(); }
uint32_t CharacterLife() { return g_life; }

// ------------------------------------------------------------------ inventory

namespace {

bool g_giving = false;   // our own AddItemToInventory / TryConsumingItemFromInventory calls

struct GivingGuard {
    bool was = g_giving;
    GivingGuard() { g_giving = true; }
    ~GivingGuard() { g_giving = was; }
};

template <class P>
void SetSoft(P& p, const std::string& path) {
    p.Item.WeakPtr.ObjectIndex = 0;
    p.Item.WeakPtr.ObjectSerialNumber = 0;
    p.Item.TagAtLastTest = -1;
    p.Item.ObjectID.AssetPathName = ue::MakeName(path);   // "Package.Object"
}

// path -> the item asset, so a count compares pointers instead of building a path name per inventory entry. Items
// nobody loaded are in nobody's inventory: no load here.
SDK::UFS_Item* FindItem(const std::string& path) {
    static std::unordered_map<std::string, SDK::UObject*> cache;
    if (auto it = cache.find(path); it != cache.end() && ue::IsValid(it->second))
        return static_cast<SDK::UFS_Item*>(it->second);
    SDK::UObject* o = ue::FindObject(path);
    if (!o || !o->IsA(SDK::UFS_Item::StaticClass())) return nullptr;
    if (cache.size() > 2048) cache.clear();
    cache[path] = o;
    return static_cast<SDK::UFS_Item*>(o);
}

}  // namespace

bool Giving() { return g_giving; }

void ForEachItem(const std::function<void(SDK::UFS_ItemData_C*, int)>& fn) {
    SDK::UFS_SaveSlot_C* save = ActiveSave();
    if (!save) return;
    SDK::UClass* dataCls = SDK::UFS_ItemData_C::StaticClass();
    if (!dataCls) return;
    for (auto& kv : save->InventoryContents) {   // the live inventory (the Blueprint "Inventory" map is a legacy one)
        SDK::UFS_Item* raw = kv.Key();
        const int n = kv.Value();
        if (!raw || n <= 0 || !ue::IsValid(raw) || !raw->IsA(dataCls)) continue;
        fn(static_cast<SDK::UFS_ItemData_C*>(raw), n);
    }
}

SDK::UFS_ItemData_C* LoadItem(const std::string& path) {
    SDK::UObject* obj = ue::LoadObject(path);
    return obj && obj->IsA(SDK::UFS_ItemData_C::StaticClass()) ? static_cast<SDK::UFS_ItemData_C*>(obj) : nullptr;
}

std::string ItemName(const SDK::UFS_ItemData_C* item) {
    if (!item) return {};
    std::string name;
    if (item->Name_0.TextData) name = SDK::UKismetTextLibrary::Conv_TextToString(item->Name_0).ToString();
    return name.empty() ? ShortAssetName(ue::PathName(item)) : name;
}

std::string ItemName(const std::string& path) {
    SDK::UObject* o = ue::FindObject(path);
    if (o && o->IsA(SDK::UFS_ItemData_C::StaticClass())) return ItemName(static_cast<SDK::UFS_ItemData_C*>(o));
    return ShortAssetName(path);
}

int CountOf(const SDK::UFS_Item* item) {
    SDK::UFS_SaveSlot_C* save = item ? ActiveSave() : nullptr;
    if (!save) return 0;
    for (auto& kv : save->InventoryContents)
        if (kv.Key() == item) return kv.Value();
    return 0;
}

int CountOf(const std::string& path) { return CountOf(FindItem(path)); }

bool GiveItem(const std::string& path, int count) {
    SDK::ACharacter* ch = ue::LocalCharacter();
    SDK::UObject* cdo = SaveFunctions();
    if (!ch || !cdo || count <= 0 || !ue::LoadObject(path)) return false;
    SDK::Params::SaveFunctions_C_AddItemToInventory p{};
    SetSoft(p, path);
    p.Count = count;
    p.__WorldContext = ch;
    GivingGuard g;
    return ue::Call(cdo, "AddItemToInventory", p);
}

bool TakeItem(const std::string& path, int count) {
    SDK::ACharacter* ch = ue::LocalCharacter();
    SDK::UObject* cdo = SaveFunctions();
    if (!ch || !cdo || count <= 0) return false;
    const SDK::UFS_Item* item = FindItem(path);
    const int before = CountOf(item);
    if (before < count) return false;
    GivingGuard g;
    SDK::Params::SaveFunctions_C_TryConsumingItemFromInventory p{};
    SetSoft(p, path);
    p.Count = count;
    p.__WorldContext = ch;
    if (!ue::Call(cdo, "TryConsumingItemFromInventory", p) || !p.Success) return false;
    const int after = CountOf(item);
    if (after > before - count) {   // the game took one per call: take the rest one at a time
        for (int i = after; i > before - count; --i) {
            SDK::Params::SaveFunctions_C_TryConsumingItemFromInventory q{};
            SetSoft(q, path);
            q.Count = 1;
            q.__WorldContext = ch;
            if (!ue::Call(cdo, "TryConsumingItemFromInventory", q) || !q.Success) break;
        }
    }
    return CountOf(item) == before - count;
}

#if QD_DEV
bool GrantItemAsGame(const std::string& path, int count) {
    SDK::UObject* cdo = SaveFunctions();
    SDK::AFS_PlayerChar_C* p = LocalPlayer();
    if (path.empty() || !cdo || !p || !ue::LoadObject(path)) return false;
    SDK::Params::SaveFunctions_C_AddItemToInventory q{};
    SetSoft(q, path);
    q.Count = std::max(1, count);
    q.__WorldContext = p;
    return ue::Call(cdo, "AddItemToInventory", q);
}
#endif

}  // namespace qd::sync::party
