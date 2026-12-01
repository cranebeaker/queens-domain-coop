// Knights' Domain: party features, F5 > Inventory (1.6.22). Everything the local player carries, searchable and
// filtered by kind, with a way to remove items (one, or all of them) when something synced wrong. A removal of a
// shared item also lowers the party's agreed amount of it, so the join catch-up does not bring it back.
// Threads: TickInventoryView / RemoveFromInventory on the game thread; DrawInventoryTab on the render thread (reads
// g_invRows under g_invMu, posts removals to the game thread).
//
// Include order: SDK headers FIRST (see GameQueries.cpp for why).
#include "SDK/Engine_classes.hpp"
#include "SDK/QueensDomain_classes.hpp"
#include "SDK/FS_ItemData_classes.hpp"

#include "qdcoop/sync/PartyInternal.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <mutex>

#include "qdcoop/core/Log.h"
#include "qdcoop/core/Unreal.h"
#include "qdcoop/sync/Coop.h"
#include "qdcoop/sync/GameQueries.h"
#include "qdcoop/ui/I18n.h"

#include "imgui.h"

namespace qd::sync::party {
namespace {

enum class InvKind : uint8_t { Weapon, Gear, Upgrade, Key, Treasure, Consumable, Other, Count };
struct InvRow { std::string path, name; int count = 0; InvKind kind = InvKind::Other; bool shared = false; };
std::mutex g_invMu;
std::vector<InvRow> g_invRows;          // render thread reads under g_invMu
double g_invReadAt = 0;
std::atomic<bool> g_invWanted{false};   // the tab was drawn lately: keep the list fresh
bool g_invDirty = true;                 // the inventory changed since the last read (or was never read)

InvKind KindOf(const SDK::UFS_ItemData_C* it, const std::string& path) {
    if (path.find("/Items/Upgrades/") != std::string::npos || path.find("/ScientistUpgrades/") != std::string::npos) return InvKind::Upgrade;
    if (it->Weapon || path.find("/Items/Weapons/") != std::string::npos) return InvKind::Weapon;
    if (it->Equippable || path.find("/Items/Accessories/") != std::string::npos) return InvKind::Gear;
    if (path.find("/Items/KeyItems/") != std::string::npos || it->ShowInKeyMenu) return InvKind::Key;
    if (path.find("/Items/Treasure/") != std::string::npos) return InvKind::Treasure;
    if (it->Consumable) return InvKind::Consumable;
    return InvKind::Other;
}

const char* KindKey(InvKind k) {
    switch (k) {
        case InvKind::Weapon: return "inv.kind_weapon";
        case InvKind::Gear: return "inv.kind_gear";
        case InvKind::Upgrade: return "inv.kind_upgrade";
        case InvKind::Key: return "inv.kind_key";
        case InvKind::Treasure: return "inv.kind_treasure";
        case InvKind::Consumable: return "inv.kind_consumable";
        default: return "inv.kind_other";
    }
}

// Game thread: take `n` of `path` away; a shared item's agreed amount goes down with it.
void RemoveFromInventory(const std::string& path, int n) {
    const int before = CountOf(path);
    n = std::min(n, before);
    if (n <= 0) return;
    const bool ok = TakeItem(path, n);
    const int after = CountOf(path);
    QD_INFO(kTag, "inventory: removed {} x{} ({} -> {}){}", path, n, before, after, ok ? "" : " FAILED");
    if (coop::InSession() && IsSharedItem(path)) {
        if (coop::IsHost()) {
            LedgerLower(path, after);
        } else {   // ask the host to lower the agreed amount
            net::MsgParty m;
            m.kind = net::PartyKind::Gift;
            m.toSlot = 0;
            m.arg = static_cast<int32_t>(GiftArg::Lowered);
            m.items.push_back({path, after});
            Send(std::move(m));
        }
    }
    MarkInventoryDirty();   // fresh list on the next look
    ui::Toast(ok ? ui::TrF("inv.removed", n, ItemName(path)) : ui::Tr("inv.remove_failed"),
              ok ? ui::ToastKind::Success : ui::ToastKind::Warning, 3.0f);
}

}  // namespace

void MarkInventoryDirty() { g_invDirty = true; }

void TickInventoryView(double now) {
    // while the tab is open: twice a second. Closed: only after the inventory changed (an item added or used up, a
    // new character), so the list is there at once when F5 opens (alone, the game pauses while the menu is open and
    // this does not run)
    static uint32_t life = 0;
    if (life != CharacterLife()) {
        life = CharacterLife();
        g_invDirty = true;
    }
    const bool wanted = g_invWanted.exchange(false);
    if (wanted ? now - g_invReadAt < 0.5 : !g_invDirty) return;
    g_invReadAt = now;
    g_invDirty = false;
    std::vector<InvRow> rows;
    if (LocalPlayer()) {
        ForEachItem([&](SDK::UFS_ItemData_C* it, int n) {
            if (ue::Name(it) == "NullWeapon") return;
            InvRow r;
            r.path = ue::PathName(it);
            r.name = ItemName(it);
            r.count = n;
            r.kind = KindOf(it, r.path);
            r.shared = Shared(it, r.path);
            rows.push_back(std::move(r));
        });
    }
    std::sort(rows.begin(), rows.end(), [](const InvRow& a, const InvRow& b) {
        return a.kind != b.kind ? a.kind < b.kind : a.name < b.name;
    });
    std::lock_guard lk(g_invMu);
    g_invRows = std::move(rows);
}

void DrawInventoryTab() {
    using ui::Tr;
    g_invWanted = true;
    std::vector<InvRow> rows;
    {
        std::lock_guard lk(g_invMu);
        rows = g_invRows;
    }
    static char search[64] = "";
    static int filter = -1;   // -1 all, else InvKind
    static std::string confirmPath, confirmName;
    static int confirmN = 0;

    ImGui::TextDisabled("%s", Tr("inv.help"));
    ImGui::SetNextItemWidth(260);
    ImGui::InputTextWithHint("##invsearch", Tr("inv.search"), search, sizeof search);
    // filter chips with counts
    int counts[static_cast<int>(InvKind::Count)] = {};
    for (const auto& r : rows) ++counts[static_cast<int>(r.kind)];
    auto chip = [&](int id, const char* label, int n) {
        ImGui::SameLine();
        const bool on = filter == id;
        if (on) ImGui::PushStyleColor(ImGuiCol_Button, ImGui::GetStyleColorVec4(ImGuiCol_ButtonActive));
        if (ImGui::SmallButton((std::string(label) + " " + std::to_string(n) + "##chip" + std::to_string(id)).c_str())) filter = id;
        if (on) ImGui::PopStyleColor();
    };
    chip(-1, Tr("inv.kind_all"), static_cast<int>(rows.size()));
    for (int k = 0; k < static_cast<int>(InvKind::Count); ++k)
        if (counts[k]) chip(k, Tr(KindKey(static_cast<InvKind>(k))), counts[k]);
    ImGui::Separator();

    auto lower = [](std::string x) {
        for (char& c : x) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        return x;
    };
    const std::string needle = lower(search);
    if (rows.empty()) {
        ImGui::TextDisabled("%s", Tr("inv.empty"));
    } else if (ImGui::BeginTable("##inv", 4, ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerH | ImGuiTableFlags_ScrollY |
                                               ImGuiTableFlags_SizingStretchProp, ImVec2(0, 360))) {
        ImGui::TableSetupScrollFreeze(0, 1);
        ImGui::TableSetupColumn(Tr("inv.col_item"), ImGuiTableColumnFlags_WidthStretch, 3.0f);
        ImGui::TableSetupColumn(Tr("inv.col_kind"), ImGuiTableColumnFlags_WidthStretch, 1.3f);
        ImGui::TableSetupColumn(Tr("inv.col_count"), ImGuiTableColumnFlags_WidthFixed, 60.0f);
        ImGui::TableSetupColumn("", ImGuiTableColumnFlags_WidthFixed, 150.0f);
        ImGui::TableHeadersRow();
        for (const auto& r : rows) {
            if (filter >= 0 && static_cast<int>(r.kind) != filter) continue;
            if (!needle.empty() && lower(r.name).find(needle) == std::string::npos && lower(r.path).find(needle) == std::string::npos)
                continue;
            ImGui::PushID(r.path.c_str());
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::TextUnformatted(r.name.c_str());
            if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s", r.path.c_str());
            if (r.shared) {
                ImGui::SameLine();
                ImGui::TextColored(ImVec4(0.55f, 0.86f, 0.62f, 1.0f), "%s", Tr("inv.shared"));
            }
            ImGui::TableNextColumn();
            ImGui::TextDisabled("%s", Tr(KindKey(r.kind)));
            ImGui::TableNextColumn();
            ImGui::Text("%d", r.count);
            ImGui::TableNextColumn();
            if (ImGui::SmallButton(Tr("inv.remove_one"))) {
                confirmPath = r.path;
                confirmName = r.name;
                confirmN = 1;
            }
            if (r.count > 1) {
                ImGui::SameLine();
                if (ImGui::SmallButton(Tr("inv.remove_all"))) {
                    confirmPath = r.path;
                    confirmName = r.name;
                    confirmN = r.count;
                }
            }
            ImGui::PopID();
        }
        ImGui::EndTable();
    }

    if (!confirmPath.empty()) ImGui::OpenPopup("##invconfirm");
    if (ImGui::BeginPopupModal("##invconfirm", nullptr, ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoTitleBar)) {
        ImGui::TextUnformatted(ui::TrF("inv.confirm", confirmN, confirmName).c_str());
        ImGui::TextColored(ImVec4(0.96f, 0.77f, 0.38f, 1.0f), "%s", Tr("inv.confirm_warn"));
        if (ImGui::Button(Tr("inv.yes_remove"), ImVec2(140, 0))) {
            const std::string p = confirmPath;
            const int n = confirmN;
            gamethread::Post([p, n] { RemoveFromInventory(p, n); });
            confirmPath.clear();
            ImGui::CloseCurrentPopup();
        }
        ImGui::SameLine();
        if (ImGui::Button(Tr("inv.cancel"), ImVec2(100, 0))) {
            confirmPath.clear();
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndPopup();
    }
}

}  // namespace qd::sync::party
