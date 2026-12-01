// Knights' Domain: party features. See Party.h. This file: the message dispatcher, the tick, init and the dev
// commands; the features live in PartyRevive, PartyCheckpoint, PartyTrade, PartyWatchdogs, SharedItems, InventoryTab
// and TextChat (shared declarations in PartyInternal.h).
// Threads: game thread only (messages, the ticker, init/shutdown, dev commands).
//
// Include order: SDK headers FIRST (see GameQueries.cpp for why).
#include "SDK/Engine_classes.hpp"
#include "SDK/QueensDomain_classes.hpp"
#include "SDK/FS_PlayerChar_classes.hpp"

#include "qdcoop/sync/Party.h"
#include "qdcoop/sync/PartyInternal.h"

#include <algorithm>
#include <format>
#include <sstream>

#include "qdcoop/core/Log.h"
#include "qdcoop/core/Unreal.h"
#include "qdcoop/core/Util.h"
#include "qdcoop/sync/Coop.h"
#include "qdcoop/sync/CoopCharacter.h"
#include "qdcoop/sync/GameQueries.h"
#include "qdcoop/ui/I18n.h"
#include "qdcoop/ui/Subtitles.h"

namespace qd::sync::party {
namespace {

void OnParty(uint8_t dispatchSlot, const uint8_t* data, size_t size) {
    net::MsgParty m;
    if (!net::Decode(data, size, m)) return;
    auto local = coop::LocalSlot();
    if (!local) return;
    // the host passes a message on only to whom it is for (everyone, or one slot)
    if (!coop::AcceptRelayed(dispatchSlot, m, &net::MsgParty::fromSlot, net::Channel::Reliable, false)) return;
    if (coop::IsHost()) {
        const auto bytes = net::Encode(m);
        for (const auto& mem : coop::Members()) {
            if (!mem.present || mem.isLocal || mem.slot == dispatchSlot) continue;
            if (m.toSlot == net::kPartyAll || m.toSlot == mem.slot) coop::SendToSlot(mem.slot, net::Channel::Reliable, bytes);
        }
    }
    if (m.toSlot != net::kPartyAll && m.toSlot != *local) return;
    if (m.fromSlot == *local) return;
    if (m.kind == net::PartyKind::Gift) return ReceiveGift(m);
    if (m.kind == net::PartyKind::KeyUsed) return ReceiveKeyUsed(m);

    auto& s = S();
    switch (m.kind) {
        case net::PartyKind::Downed:
            s.downed[m.fromSlot] = m.arg != 0;
            if (m.arg == 1) ui::Toast(ui::TrF("party.mate_down", NameOf(m.fromSlot)), ui::ToastKind::Warning, 5.0f);
            if (m.arg == 2) ui::Toast(ui::TrF("party.mate_gave_up", NameOf(m.fromSlot)), ui::ToastKind::Warning, 8.0f);
            if (m.arg == 0 && s.reviveTarget == m.fromSlot) StopReviving();
            return;
        case net::PartyKind::Reviving:
            if (!s.localDowned) return;
            if (m.arg == 1) {
                s.revivingMe = static_cast<int8_t>(m.fromSlot);
                s.revivingSince = util::NowSec();
                ui::Toast(ui::TrF("party.being_revived", NameOf(m.fromSlot)), ui::ToastKind::Info, 3.0f);
            } else if (s.revivingMe == m.fromSlot) {
                s.revivingMe = -1;
            }
            return;
        case net::PartyKind::Revive:
            StandUp(m.fromSlot);
            return;
        case net::PartyKind::Rest:
            if (s.rest.step != RestStep::Idle) return;   // one at a time
            StartRest(m);
            return;
        case net::PartyKind::Chat:
            if (!m.text.empty()) AddChatLine(NameOf(m.fromSlot), m.text, false);
            return;
        case net::PartyKind::Saved: {
            const auto arg = static_cast<SavedArg>(m.arg);
            if (arg == SavedArg::AskSave) {   // a friend pressed Save now
                if (coop::IsHost()) HostSaveNow(m.fromSlot);
            } else if (m.fromSlot == 0) {
                if (arg == SavedArg::HostSaved) CharacterHostSaved();
                else ui::Toast(ui::Tr(arg == SavedArg::SaveDone ? "save.done" : "save.not_now"),
                               arg == SavedArg::SaveDone ? ui::ToastKind::Success : ui::ToastKind::Warning, 4.0f);
            }
            return;
        }
        default:
            OnTradeMsg(m);
            return;
    }
}

void OnMember(const coop::Member& m, bool joined) {
    auto& s = S();
    if (m.slot < net::kMaxPlayers) s.downed[m.slot] = false;
    if (joined && s.localDowned) {   // tell the newcomer we are down
        net::MsgParty d;
        d.kind = net::PartyKind::Downed;
        d.arg = 1;
        d.toSlot = coop::IsHost() ? m.slot : net::kPartyAll;
        Send(std::move(d));
    }
    if (!joined && s.reviveTarget == m.slot) s.reviveTarget = -1;
}

void Tick(float) {
    const double now = util::NowSec();
    // the game's own state, read once for this tick (every check below uses it)
    static uint32_t life = 0;
    UpdateGameState(LocalPlayer());
    if (life != CharacterLife()) {
        life = CharacterLife();
        SharedItemsWorldChanged();
    }
    TickRevive(now);
    TickRest(now);
    TickTrade(now);
    TickTradePrompt(now);
    TickWatchdogs(now);
    TickCatchUp(now);
    TickAutosave(now);
    TickInventoryView(now);
    TickClaims(now);
    TickChat(now);
    TickDownedView(now);
    PublishTradeUi(now);
}

}  // namespace
}  // namespace qd::sync::party

namespace qd::sync {

#if QD_DEV
void PartyDebug(const std::string& args) {
    using namespace party;
    auto& s = S();
    std::istringstream in(args);
    std::string cmd, sub;
    in >> cmd;
    if (cmd == "down") { int v = 1; in >> v; s.downEnabled = v != 0; }
    else if (cmd == "hold") { int v = 1; in >> v; s.forceHold = v != 0; }
    else if (cmd == "save") { PartySaveNow(); }        // the Save now button
    else if (cmd == "subs") { QD_INFO(kTag, "subtitles: {}", ui::DescribeSubtitles()); }   // the chat lines on the screen
    else if (cmd == "grant") {                         // grant <item path> [n]: the game gives this player an item (shared as usual)
        std::string path;
        int n = 1;
        in >> path >> n;
        if (GrantItemAsGame(path, n)) QD_INFO(kTag, "dev: granted {} x{} (now {})", path, std::max(1, n), CountOf(path));
    }
    else if (cmd == "count") {                         // count <item path>: how many this player has
        std::string path;
        in >> path;
        QD_INFO(kTag, "dev: {} x{}", path, CountOf(path));
    }
    else if (cmd == "usekey") {                        // usekey <actor name> <item path>: what the key menu does (TryUseKey)
        std::string name, path;
        in >> name >> path;
        SDK::UObject* item = ue::LoadObject(path);
        SDK::AActor* target = nullptr;
        auto& objs = SDK::UObject::GObjects;
        for (int i = 0; i < objs->Num() && !target; ++i) {
            SDK::UObject* o = objs->GetByIndex(i);
            if (o && !o->IsDefaultObject() && o->IsA(SDK::AActor::StaticClass()) && ue::Name(o) == name && ue::IsValid(o))
                target = static_cast<SDK::AActor*>(o);
        }
        SDK::UFunction* fn = target ? ue::FindFunction(target, "TryUseKey") : nullptr;
        if (!item || !fn) {
            QD_WARN(kTag, "dev: usekey: {} / TryUseKey / {} not found", name, path);
        } else {
            std::vector<uint8_t> parms(1024, 0);   // TryUseKey's parameters and locals fit
            for (SDK::FField* f = fn->ChildProperties; f; f = f->Next)
                if (f->ClassPrivate && ue::ToString(f->ClassPrivate->Name) == "ObjectProperty") {
                    *reinterpret_cast<SDK::UObject**>(parms.data() + static_cast<SDK::FProperty*>(f)->Offset) = item;
                    break;
                }
            ue::CallFunction(target, fn, parms.data());
            QD_INFO(kTag, "dev: TryUseKey({}) on {}; now x{}", path, name, CountOf(path));
        }
    }
    else if (cmd == "chat") {                          // chat <text>: a chat line, as if typed
        std::string rest;
        std::getline(in, rest);
        if (!rest.empty() && rest[0] == ' ') rest.erase(0, 1);
        SendChat(rest);
    }
    else if (cmd == "fixitems") { PartyFixItems(); }   // F5 > Fix > Fix doubled upgrades
    else if (cmd == "trade") {
        in >> sub;
        if (sub == "req") { int sl = 1; in >> sl; TradeRequest(static_cast<uint8_t>(sl)); }
        else if (sub == "accept") TradeAnswer(true);
        else if (sub == "decline") TradeAnswer(false);
        else if (sub == "offer") { std::string path; int n = 1; in >> path >> n; TradeSetCount(path, n); }
        else if (sub == "confirm") { int v = 1; in >> v; TradeConfirm(v != 0); }
        else if (sub == "cancel") TradeCancel();
    }
    std::string downed;
    for (int i = 0; i < net::kMaxPlayers; ++i) downed += (i ? "," : "") + std::string(s.downed[i] ? "true" : "false");
    std::string inv;
    for (const auto& l : ReadInventory()) {
        std::string esc;
        for (char c : l.path) esc += (c == '"' || c == 0x5C) ? '_' : c;
        inv += (inv.empty() ? "" : ",") + std::format("\"{}\":{}", esc, l.have);
    }
    SDK::AFS_PlayerChar_C* p = LocalPlayer();
    QD_INFO(kTag, "party state {{\"downEnabled\":{},\"localDowned\":{},\"downed\":[{}],\"reviveTarget\":{},"
                  "\"reviveCandidate\":{},\"progress\":{:.2f},\"rest\":{},\"driving\":{},\"trade\":{},"
                  "\"tradePeer\":{},\"myConfirm\":{},\"theirConfirm\":{},\"theirs\":{},\"health\":{:.1f},"
                  "\"dead\":{},\"inv\":{{{}}}}}",
            s.downEnabled, s.localDowned, downed, s.reviveTarget, s.reviveCandidate, s.reviveProgress,
            static_cast<int>(s.rest.step), s.driving, static_cast<int>(s.trade.stage), static_cast<int>(s.trade.peer),
            s.trade.myConfirm, s.trade.theirConfirm, s.trade.theirs.size(), p ? p->Health : -1.0f,
            p ? p->IsDead : false, inv);
}
#endif

void PartyInit() {
    using namespace party;
    auto& s = S();
    if (s.inited) return;
    s.inited = true;
    coop::On(net::MsgType::Party, OnParty);
    coop::AddMemberListener(OnMember);
    AddReviveHooks(s.hooks);
    AddCheckpointHooks(s.hooks);
    AddWatchdogHooks(s.hooks);
    AddSharedItemHooks(s.hooks);
    s.ticker = gamethread::AddTicker("party", Tick);
    ui::AddMenuTab("inventory", "tab.inventory", DrawInventoryTab, 35);
    ui::AddHudDrawer("chat", DrawChatHud);
    ui::AddHudDrawer("trade", DrawTradeHud);
    QD_INFO(kTag, "party features ready (revive, party rest, trading)");
}

void PartyShutdown() {
    auto& s = party::S();
    if (!s.inited) return;
    for (auto id : s.hooks) hooks::Remove(id);
    s.hooks.clear();
    if (s.ticker) gamethread::RemoveTicker(s.ticker);
    s.ticker = 0;
    s.inited = false;
}

}  // namespace qd::sync
