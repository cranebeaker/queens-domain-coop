// Knights' Domain: party features, trading consumables between two players, and the prompt in the middle of the
// screen. See Party.h.
// Threads: game thread, except DrawTradeHud (render thread: reads the published UiSnap, posts actions to the game thread).
//
// Two players within kTradeRangeCm open a trade (request, accept), each offers consumables from their own inventory,
// both confirm the current offers, the requester commits, the other hands over and answers Done, then the requester
// hands over. An offer that changes takes both confirmations back.
//
// Include order: SDK headers FIRST (see GameQueries.cpp for why).
#include "SDK/Engine_classes.hpp"
#include "SDK/QueensDomain_classes.hpp"
#include "SDK/FS_PlayerChar_classes.hpp"
#include "SDK/FS_ItemData_classes.hpp"

#include "qdcoop/sync/PartyInternal.h"

#include <algorithm>
#include <atomic>
#include <memory>
#include <mutex>
#include <random>

#include "qdcoop/core/Log.h"
#include "qdcoop/core/Unreal.h"
#include "qdcoop/core/Util.h"
#include "qdcoop/sync/Coop.h"
#include "qdcoop/sync/EnemySync.h"
#include "qdcoop/sync/GameQueries.h"
#include "qdcoop/sync/PlayerSync.h"
#include "qdcoop/sync/SyncMath.h"
#include "qdcoop/ui/I18n.h"

#include "imgui.h"

namespace qd::sync::party {
namespace {

constexpr float kTradeBreakCm = 1000.0f;

// What the render thread draws: built on the game thread after every tick, handed over whole (never copied per frame).
struct UiSnap {
    bool inSession = false;
    Trade trade;
    std::string peerName;
    std::vector<InvLine> inv;
    std::string prompt;          // centre of the screen: what Interact does now / what is happening to us
    float       progress = -1;   // 0..1 under the prompt; -1 = no bar
};
std::mutex g_uiMu;
std::shared_ptr<const UiSnap> g_ui;

std::atomic<double> g_tradeDrawnAt{0};   // the trade window was last drawn (render thread writes)
double g_tradeOpenSince = -1;
bool g_tradeCaptured = false;            // our "trade" input capture is on

// Tradeable: consumables (herbs, potions, throwables...), not weapons, equipment, keys or quest items. Coins too.
bool Tradeable(const SDK::UFS_ItemData_C* it) {
    static SDK::UObject* coin = nullptr;
    if (!ue::IsValid(coin)) coin = ue::FindObject(kCoinItem);
    if (it && it == coin) return true;
    return it && it->Consumable && !it->Weapon && !it->Equippable && !it->ShowInKeyMenu && !it->Unstackable;
}

void SendOffer() {
    auto& s = S();
    net::MsgParty m;
    m.kind = net::PartyKind::TradeOffer;
    m.toSlot = s.trade.peer;
    m.id = s.trade.id;
    m.a = s.trade.myVersion;
    for (const auto& [path, n] : s.trade.mine)
        if (n > 0) m.items.push_back({path, n});
    Send(std::move(m));
}

bool OfferAvailable() {
    for (const auto& [path, n] : S().trade.mine)
        if (n > 0 && CountOf(path) < n) return false;
    return true;
}

bool HandOver(const std::vector<OfferLine>& get) {
    auto& s = S();
    for (const auto& [path, n] : s.trade.mine)
        if (n > 0 && !TakeItem(path, n)) {
            QD_WARN(kTag, "trade: could not take {} x{}", path, n);
            return false;
        }
    for (const auto& l : get)
        if (!GiveItem(l.path, l.count)) QD_WARN(kTag, "trade: could not add {} x{}", l.path, l.count);
    return true;
}

// Trade prompt: next to a teammate (both up, no trade going), hold Interact for kTradeHoldSec to ask them to trade;
// holding it next to a teammate who asked accepts. The prompt shows the hint and the progress.
constexpr float  kTradePromptCm = 260.0f;
constexpr double kTradeHoldSec = 0.8;
constexpr double kTradeLookSec = 0.7;    // looking at the teammate this long shows the prompt
constexpr double kTradeLingerSec = 0.3;  // a glance away this short keeps it
struct TradePrompt {
    int    cand = -1;          // the teammate the prompt is for
    double start = -1;         // Interact held since
    float  progress = 0;
    bool   latch = false;      // fired: wait for Interact to be released
    int    looked = -1;        // the teammate in the crosshair
    double lookSince = -1;     // ... since
    double lastSeen = -1;      // last time the shown teammate was in the crosshair
    int    shown = -1;         // the teammate the prompt is shown for
};
TradePrompt g_tp;

// The line (and bar) in the middle of the screen.
void BuildPrompt(UiSnap& snap, double now) {
    auto& s = S();
    if (!snap.inSession || GameBusy()) return;
    if (s.localDowned) {
        if (s.revivingMe >= 0) {
            snap.prompt = ui::TrF("party.hud_being_revived", NameOf(static_cast<uint8_t>(s.revivingMe)));
            snap.progress = static_cast<float>(std::clamp((now - s.revivingSince) / kReviveSec, 0.0, 1.0));
        } else if (s.givenUp) {
            snap.prompt = ui::Tr("party.hud_gave_up");
        } else {
            snap.prompt = ui::Tr("party.hud_down");
            if (s.giveUpProgress > 0) snap.progress = s.giveUpProgress;
        }
        return;
    }
    if (s.reviveTarget >= 0) {
        snap.prompt = ui::TrF("party.hud_reviving", NameOf(static_cast<uint8_t>(s.reviveTarget)));
        snap.progress = s.reviveProgress;
        return;
    }
    if (s.reviveCandidate >= 0) {
        snap.prompt = ui::TrF("party.hud_hold_revive", NameOf(static_cast<uint8_t>(s.reviveCandidate)));
        return;
    }
    if (g_tp.cand >= 0) {
        const bool accept = s.trade.stage == TradeStage::Incoming && s.trade.peer == g_tp.cand;
        snap.prompt = ui::TrF(accept ? "party.hud_hold_accept" : "party.hud_hold_trade", NameOf(static_cast<uint8_t>(g_tp.cand)));
        if (g_tp.progress > 0) snap.progress = g_tp.progress;
        return;
    }
    // a trade request waiting for an answer stays on the screen until it is answered (or runs out)
    if (s.trade.stage == TradeStage::Incoming)
        snap.prompt = ui::TrF("party.hud_trade_waiting", NameOf(s.trade.peer));
}

// Nothing may leave the player without controls: an open trade holds the input only while its window is on the screen.
void TickTradeWatchdog(double now) {
    auto& s = S();
    if (s.trade.stage != TradeStage::Open) {
        g_tradeOpenSince = -1;
        return;
    }
    if (g_tradeOpenSince < 0) g_tradeOpenSince = now;
    if (now - g_tradeOpenSince > 1.5 && now - g_tradeDrawnAt.load() > 1.5) {
        QD_WARN(kTag, "watchdog: the trade window is not showing, giving the controls back");
        SendTo(s.trade.peer, net::PartyKind::TradeCancel, s.trade.id);
        TradeReset("trade.cancelled_by_you");
        ReleaseTradeCapture();
    }
}

void DrawTradeBody(const UiSnap& s) {
    using ui::Tr;
    const Trade& t = s.trade;
    const std::string& peer = s.peerName;
    if (t.stage == TradeStage::Outgoing) {
        ImGui::TextWrapped("%s", ui::TrF("trade.waiting", peer).c_str());
        if (ImGui::Button(Tr("trade.cancel"))) gamethread::Post([] { TradeCancel(); });
        return;
    }
    if (t.stage == TradeStage::Incoming) {
        ImGui::TextWrapped("%s", ui::TrF("trade.incoming", peer).c_str());
        if (ImGui::Button(Tr("trade.accept"))) gamethread::Post([] { TradeAnswer(true); });
        ImGui::SameLine();
        if (ImGui::Button(Tr("trade.decline"))) gamethread::Post([] { TradeAnswer(false); });
        return;
    }

    // open trade: inventory-style tiles. Yours: left click offers one more, right click takes one back.
    auto tile = [](const char* id, const std::string& name, const std::string& sub, bool lit) -> int {
        const ImVec2 size(150.0f, 72.0f);
        ImGui::PushID(id);
        const ImVec2 p0 = ImGui::GetCursorScreenPos();
        ImGui::InvisibleButton("##tile", size, ImGuiButtonFlags_MouseButtonLeft | ImGuiButtonFlags_MouseButtonRight);
        int click = 0;
        if (ImGui::IsItemClicked(ImGuiMouseButton_Left)) click = 1;
        if (ImGui::IsItemClicked(ImGuiMouseButton_Right)) click = -1;
        const bool hover = ImGui::IsItemHovered();
        ImDrawList* dl = ImGui::GetWindowDrawList();
        const ImVec2 p1(p0.x + size.x, p0.y + size.y);
        dl->AddRectFilled(p0, p1, hover ? IM_COL32(52, 38, 24, 255) : IM_COL32(30, 22, 16, 255));
        dl->AddRect(p0, p1, lit ? IM_COL32(235, 195, 95, 255) : IM_COL32(120, 95, 55, 255), 0.0f, 0, lit ? 2.5f : 1.0f);
        dl->PushClipRect(p0, p1, true);
        dl->AddText(nullptr, 0.0f, ImVec2(p0.x + 8.0f, p0.y + 7.0f), IM_COL32(245, 234, 210, 255), name.c_str(), nullptr, size.x - 14.0f);
        dl->AddText(ImVec2(p0.x + 8.0f, p1.y - 22.0f), lit ? IM_COL32(235, 195, 95, 255) : IM_COL32(170, 150, 120, 255), sub.c_str());
        dl->PopClipRect();
        ImGui::PopID();
        return click;
    };
    auto flow = [](int i, int perRow) { if (i % perRow != 0) ImGui::SameLine(); };
    ImGui::TextUnformatted(Tr("trade.your_offer"));
    ImGui::TextDisabled("%s", Tr("trade.tile_help"));
    if (s.inv.empty()) ImGui::TextDisabled("%s", Tr("trade.nothing"));
    ImGui::BeginDisabled(t.committing);
    int i = 0;
    for (const auto& l : s.inv) {
        auto it = t.mine.find(l.path);
        const int cur = it == t.mine.end() ? 0 : it->second;
        flow(i++, 4);
        const std::string sub = cur > 0 ? std::to_string(cur) + " / " + std::to_string(l.have) : "x" + std::to_string(l.have);
        const int c = tile(l.path.c_str(), l.name, sub, cur > 0);
        const int step = ImGui::GetIO().KeyShift ? 10 : 1;
        if (c != 0) {
            const std::string path = l.path;
            const int want = cur + c * step;
            gamethread::Post([path, want] { TradeSetCount(path, want); });
        }
    }
    ImGui::EndDisabled();
    ImGui::Spacing();
    ImGui::TextUnformatted(ui::TrF("trade.their_offer", peer).c_str());
    if (t.theirs.empty()) ImGui::TextDisabled("%s", Tr("trade.nothing"));
    i = 0;
    for (const auto& l : t.theirs) {
        flow(i++, 4);
        tile(("their" + l.path).c_str(), l.name, "x" + std::to_string(l.count), true);
    }
    ImGui::Separator();
    ImGui::Text("%s %s   %s %s", Tr("trade.you"), t.myConfirm ? Tr("trade.confirmed") : Tr("trade.not_confirmed"),
                peer.c_str(), t.theirConfirm ? Tr("trade.confirmed") : Tr("trade.not_confirmed"));
    ImGui::BeginDisabled(t.committing);
    if (!t.myConfirm) {
        if (ImGui::Button(Tr("trade.confirm"))) gamethread::Post([] { TradeConfirm(true); });
    } else if (ImGui::Button(Tr("trade.unconfirm"))) {
        gamethread::Post([] { TradeConfirm(false); });
    }
    ImGui::SameLine();
    if (ImGui::Button(Tr("trade.cancel"))) gamethread::Post([] { TradeCancel(); });
    ImGui::EndDisabled();
}

}  // namespace

bool TeammateNear(uint8_t slot, float cm) {
    SDK::ACharacter* ch = ue::LocalCharacter();
    net::Vec3f feet;
    float yaw = 0;
    if (!ch || !ue::IsValid(ch) || !playersync::RemotePose(slot, feet, yaw)) return false;
    bool dead = false, sameArea = false;
    if (!RemotePlayerInfo(slot, dead, sameArea) || dead || !sameArea) return false;
    return Dist(ch->K2_GetActorLocation(), feet) <= cm;
}

void TradeReset(const char* toastKey, ui::ToastKind kind) {
    auto& s = S();
    if (toastKey && s.trade.peer < net::kMaxPlayers) ui::Toast(ui::TrF(toastKey, NameOf(s.trade.peer)), kind, 4.0f);
    s.trade = Trade{};
}

void ReleaseTradeCapture() {
    g_tradeCaptured = false;
    ui::SetInputCapture("trade", false);
}

// Game thread, from the prompt or the dev console.
void TradeRequest(uint8_t peer) {
    auto& s = S();
    if (s.trade.stage != TradeStage::None) return;
    if (s.localDowned || s.downed[peer]) return ui::Toast(ui::Tr("trade.not_down"), ui::ToastKind::Warning);
    if (!TeammateNear(peer, kTradeRangeCm)) return ui::Toast(ui::Tr("trade.too_far"), ui::ToastKind::Warning);
    static std::mt19937 rng{std::random_device{}()};
    s.trade = Trade{};
    s.trade.stage = TradeStage::Outgoing;
    s.trade.id = rng() | 1u;
    s.trade.peer = peer;
    s.trade.requester = true;
    s.trade.openedAt = util::NowSec();
    SendTo(peer, net::PartyKind::TradeRequest, s.trade.id);
    ui::Toast(ui::TrF("trade.requested", NameOf(peer)), ui::ToastKind::Info);
}

void TradeAnswer(bool accept) {
    auto& s = S();
    if (s.trade.stage != TradeStage::Incoming) return;
    if (!accept) {
        SendTo(s.trade.peer, net::PartyKind::TradeDecline, s.trade.id);
        return TradeReset();
    }
    if (!TeammateNear(s.trade.peer, kTradeRangeCm)) {
        SendTo(s.trade.peer, net::PartyKind::TradeDecline, s.trade.id);
        ui::Toast(ui::Tr("trade.too_far"), ui::ToastKind::Warning);
        return TradeReset();
    }
    s.trade.stage = TradeStage::Open;
    SendTo(s.trade.peer, net::PartyKind::TradeAccept, s.trade.id);
}

void TradeCancel() {
    auto& s = S();
    if (s.trade.stage == TradeStage::None || s.trade.committing) return;
    SendTo(s.trade.peer, net::PartyKind::TradeCancel, s.trade.id);
    TradeReset("trade.cancelled_by_you");
}

void TradeSetCount(const std::string& path, int count) {
    auto& s = S();
    if (s.trade.stage != TradeStage::Open || s.trade.committing) return;
    count = std::clamp(count, 0, CountOf(path));
    int& cur = s.trade.mine[path];
    if (cur == count) return;
    cur = count;
    ++s.trade.myVersion;
    s.trade.myConfirm = s.trade.theirConfirm = false;
    SendOffer();
}

void TradeConfirm(bool yes) {
    auto& s = S();
    if (s.trade.stage != TradeStage::Open || s.trade.committing) return;
    s.trade.myConfirm = yes;
    SendTo(s.trade.peer, net::PartyKind::TradeConfirm, s.trade.id, yes ? 1 : 0, s.trade.theirVersion);
}

std::vector<InvLine> ReadInventory() {
    std::vector<InvLine> out;
    ForEachItem([&](SDK::UFS_ItemData_C* it, int n) {
        if (!Tradeable(it)) return;
        out.push_back({ue::PathName(it), ItemName(it), n});
    });
    std::sort(out.begin(), out.end(), [](const InvLine& a, const InvLine& b) { return a.name < b.name; });
    return out;
}

void TickTradePrompt(double now) {
    auto& s = S();
    SDK::AFS_PlayerChar_C* p = LocalPlayer();
    g_tp.cand = -1;
    if (!p || p->IsDead || s.localDowned || !coop::InSession() || s.reviveCandidate >= 0 || s.trade.stage == TradeStage::Open ||
        s.trade.stage == TradeStage::Outgoing || GameBusy()) {
        g_tp.start = -1;
        g_tp.progress = 0;
        g_tp.looked = g_tp.shown = -1;
        g_tp.lookSince = -1;
        return;
    }
    int looked = -1;
    float best = kTradePromptCm + 1;
    for (const auto& m : coop::Members()) {
        if (!m.present || m.isLocal || s.downed[m.slot]) continue;
        if (s.trade.stage == TradeStage::Incoming && m.slot != s.trade.peer) continue;
        net::Vec3f feet;
        float yaw = 0;
        if (!TeammateNear(m.slot, kTradePromptCm) || !playersync::RemotePose(m.slot, feet, yaw)) continue;
        const float d = Dist(p->K2_GetActorLocation(), feet);
        if (d >= best || !LookingAt(p, feet.x, feet.y, feet.z + 100.0f, 55.0f)) continue;
        best = d;
        looked = m.slot;
    }
    // the prompt shows after looking at the same teammate for kTradeLookSec, and stays through a short glance away
    if (looked != g_tp.looked) {
        g_tp.looked = looked;
        g_tp.lookSince = looked >= 0 ? now : -1;
    }
    if (looked >= 0 && now - g_tp.lookSince >= kTradeLookSec) g_tp.shown = looked;
    if (looked >= 0 && looked == g_tp.shown) g_tp.lastSeen = now;
    if (g_tp.shown >= 0 && looked != g_tp.shown && now - g_tp.lastSeen > kTradeLingerSec && g_tp.start < 0) g_tp.shown = -1;
    g_tp.cand = g_tp.shown;
    const bool held = g_tp.cand >= 0 && InteractHeld(p);
    if (!held) {
        g_tp.latch = false;
        g_tp.start = -1;
        g_tp.progress = 0;
        return;
    }
    if (g_tp.latch) return;
    if (g_tp.start < 0) g_tp.start = now;
    g_tp.progress = static_cast<float>(std::clamp((now - g_tp.start) / kTradeHoldSec, 0.0, 1.0));
    if (g_tp.progress < 1.0f) return;
    g_tp.latch = true;
    g_tp.start = -1;
    g_tp.progress = 0;
    if (s.trade.stage == TradeStage::Incoming && s.trade.peer == g_tp.cand) TradeAnswer(true);
    else if (s.trade.stage == TradeStage::None) TradeRequest(static_cast<uint8_t>(g_tp.cand));
}

void TickTrade(double now) {
    auto& s = S();
    Trade& t = s.trade;
    TickTradeWatchdog(now);
    if (t.stage == TradeStage::None) return;
    const auto& mem = coop::Members();
    if (!coop::InSession() || t.peer >= mem.size() || !mem[t.peer].present) return TradeReset("trade.peer_left");
    if (t.stage == TradeStage::Open && !t.committing && !TeammateNear(t.peer, kTradeBreakCm)) {
        SendTo(t.peer, net::PartyKind::TradeCancel, t.id);
        return TradeReset("trade.too_far_cancel", ui::ToastKind::Warning);
    }
    if (t.stage == TradeStage::Outgoing && now - t.openedAt > 60.0) {
        SendTo(t.peer, net::PartyKind::TradeCancel, t.id);
        return TradeReset("trade.no_answer");
    }
    // requester: both confirmed the current offers -> commit
    if (t.stage == TradeStage::Open && t.requester && !t.committing && t.myConfirm && t.theirConfirm) {
        if (!OfferAvailable()) {
            t.myConfirm = false;
            TradeConfirm(false);
            ui::Toast(ui::Tr("trade.missing_items"), ui::ToastKind::Warning);
            return;
        }
        net::MsgParty m;
        m.kind = net::PartyKind::TradeCommit;
        m.toSlot = t.peer;
        m.id = t.id;
        m.a = t.theirVersion;
        for (const auto& [path, n] : t.mine)
            if (n > 0) m.items.push_back({path, n});
        t.committing = true;
        Send(std::move(m));
    }
}

void OnTradeMsg(const net::MsgParty& m) {
    auto& s = S();
    Trade& t = s.trade;
    using K = net::PartyKind;
    if (m.kind == K::TradeRequest) {
        if (t.stage != TradeStage::None || s.localDowned) {
            SendTo(m.fromSlot, K::TradeDecline, m.id, 1);
            return;
        }
        t = Trade{};
        t.stage = TradeStage::Incoming;
        t.id = m.id;
        t.peer = m.fromSlot;
        t.openedAt = util::NowSec();
        ui::Toast(ui::TrF("trade.incoming", NameOf(m.fromSlot)), ui::ToastKind::Info, 6.0f);
        return;
    }
    if (t.stage == TradeStage::None || m.id != t.id || m.fromSlot != t.peer) return;
    switch (m.kind) {
        case K::TradeAccept:
            if (t.stage == TradeStage::Outgoing) t.stage = TradeStage::Open;
            return;
        case K::TradeDecline:
            return TradeReset(m.arg == 1 ? "trade.busy" : "trade.declined");
        case K::TradeCancel:
            return TradeReset("trade.cancelled");
        case K::TradeOffer:
            t.theirs.clear();
            for (const auto& it : m.items) {
                const SDK::UFS_ItemData_C* item = LoadItem(it.path);
                t.theirs.push_back({it.path, item ? ItemName(item) : it.path, it.count});
            }
            t.theirVersion = m.a;
            t.myConfirm = t.theirConfirm = false;
            return;
        case K::TradeConfirm:
            if (m.a == t.myVersion) t.theirConfirm = m.arg == 1;
            return;
        case K::TradeCommit: {   // we are not the requester: hand over now
            std::vector<OfferLine> get;
            for (const auto& it : m.items) get.push_back({it.path, it.path, it.count});
            const bool ok = !t.requester && m.a == t.myVersion && t.myConfirm && OfferAvailable() && HandOver(get);
            SendTo(t.peer, K::TradeDone, t.id, ok ? 1 : 0);
            if (ok) return TradeReset("trade.done", ui::ToastKind::Success);
            t.myConfirm = t.theirConfirm = false;
            ui::Toast(ui::Tr("trade.failed"), ui::ToastKind::Warning);
            return;
        }
        case K::TradeDone:
            if (!t.committing) return;
            t.committing = false;
            if (m.arg == 1) {
                HandOver(t.theirs);
                return TradeReset("trade.done", ui::ToastKind::Success);
            }
            t.myConfirm = t.theirConfirm = false;
            ui::Toast(ui::Tr("trade.failed"), ui::ToastKind::Warning);
            return;
        default:
            return;
    }
}

void PublishTradeUi(double now) {
    auto& s = S();
    const bool open = s.trade.stage == TradeStage::Open;
    if (open != g_tradeCaptured) {   // the window takes the input while it is open
        g_tradeCaptured = open;
        ui::SetInputCapture("trade", open);
    }
    // the tiles of our own offer: only an open trade needs the inventory
    if (open && coop::InSession() && LocalPlayer()) {
        if (now - s.invAt > 0.5) {
            s.invAt = now;
            s.inv = ReadInventory();
        }
    } else if (!s.inv.empty()) {
        s.inv.clear();
    }
    auto snap = std::make_shared<UiSnap>();
    snap->inSession = coop::InSession();
    snap->trade = s.trade;
    if (s.trade.peer < net::kMaxPlayers) snap->peerName = NameOf(s.trade.peer);
    snap->inv = s.inv;
    if (LocalPlayer()) BuildPrompt(*snap, now);
    std::lock_guard lk(g_uiMu);
    g_ui = std::move(snap);
}

// The prompt line and the trade window, in the game's colours: dark panel, gold frame, cream text. Open trades only;
// a request shows as the prompt line (no input taken, so nobody is stopped mid-fight).
void DrawTradeHud() {
    std::shared_ptr<const UiSnap> snap;
    {
        std::lock_guard lk(g_uiMu);
        snap = g_ui;
    }
    if (!snap) return;
    const UiSnap& s = *snap;
    ImGuiIO& io = ImGui::GetIO();
    if (s.inSession && !s.prompt.empty() && s.trade.stage != TradeStage::Open) {
        ImDrawList* dl = ImGui::GetForegroundDrawList();
        ImFont* font = ImGui::GetFont();
        const float fs = ImGui::GetFontSize() * 1.25f;
        const ImVec2 sz = font->CalcTextSizeA(fs, FLT_MAX, 0.0f, s.prompt.c_str());
        const float cx = io.DisplaySize.x * 0.5f, y = io.DisplaySize.y * 0.60f;
        const float w = std::max(sz.x + 40.0f, 280.0f);
        const float h = sz.y + (s.progress >= 0 ? 34.0f : 18.0f);
        const ImVec2 p0(cx - w * 0.5f, y), p1(cx + w * 0.5f, y + h);
        dl->AddRectFilled(p0, p1, IM_COL32(18, 13, 22, 210));
        dl->AddRect(p0, p1, IM_COL32(217, 180, 90, 255), 0.0f, 0, 2.0f);
        dl->AddText(font, fs, ImVec2(cx - sz.x * 0.5f + 1, y + 10.0f), IM_COL32(0, 0, 0, 200), s.prompt.c_str());
        dl->AddText(font, fs, ImVec2(cx - sz.x * 0.5f, y + 9.0f), IM_COL32(245, 234, 210, 255), s.prompt.c_str());
        if (s.progress >= 0) {
            const ImVec2 b0(p0.x + 16.0f, p1.y - 18.0f), b1(p1.x - 16.0f, p1.y - 10.0f);
            dl->AddRectFilled(b0, b1, IM_COL32(60, 46, 30, 255));
            dl->AddRectFilled(b0, ImVec2(b0.x + (b1.x - b0.x) * std::clamp(s.progress, 0.0f, 1.0f), b1.y), IM_COL32(230, 190, 90, 255));
        }
    }
    if (!s.inSession || s.trade.stage != TradeStage::Open) return;
    ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(0.07f, 0.05f, 0.09f, 0.97f));
    ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(0.85f, 0.71f, 0.35f, 1.0f));
    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.96f, 0.92f, 0.82f, 1.0f));
    ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.24f, 0.17f, 0.10f, 1.0f));
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.45f, 0.32f, 0.14f, 1.0f));
    ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4(0.62f, 0.47f, 0.18f, 1.0f));
    ImGui::PushStyleColor(ImGuiCol_TableBorderLight, ImVec4(0.85f, 0.71f, 0.35f, 0.5f));
    ImGui::PushStyleColor(ImGuiCol_Separator, ImVec4(0.85f, 0.71f, 0.35f, 0.6f));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 0.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 2.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 0.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(22.0f, 18.0f));
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(10.0f, 8.0f));
    ImGui::SetNextWindowPos(ImVec2(io.DisplaySize.x * 0.5f, io.DisplaySize.y * 0.5f), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSizeConstraints(ImVec2(560.0f, 0.0f), ImVec2(io.DisplaySize.x * 0.8f, io.DisplaySize.y * 0.8f));
    g_tradeDrawnAt = util::NowSec();
    if (ImGui::Begin("##qd_trade", nullptr,
                     ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove |
                         ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoSavedSettings)) {
        ImGui::SetWindowFontScale(1.35f);
        ImGui::TextColored(ImVec4(0.92f, 0.78f, 0.40f, 1.0f), "%s", ui::TrF("trade.title", s.peerName).c_str());
        ImGui::SetWindowFontScale(1.1f);
        ImGui::Separator();
        DrawTradeBody(s);
        ImGui::Spacing();
        ImGui::TextDisabled("%s", ui::Tr("trade.esc_hint"));
        if (ImGui::IsKeyPressed(ImGuiKey_Escape)) gamethread::Post([] { TradeCancel(); });
        ImGui::SetWindowFontScale(1.0f);
    }
    ImGui::End();
    ImGui::PopStyleVar(5);
    ImGui::PopStyleColor(8);
}

}  // namespace qd::sync::party
