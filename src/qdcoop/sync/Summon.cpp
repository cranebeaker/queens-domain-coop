// QD Coop — teleport to the host. See Summon.h.
// Include order: SDK headers FIRST (see GameQueries.cpp for why).
#include "SDK/Engine_classes.hpp"
#include "SDK/QueensDomain_classes.hpp"
#include "SDK/QueensDomain_parameters.hpp"
#include "SDK/FS_PlayerChar_classes.hpp"
#include "SDK/FS_PlayerChar_parameters.hpp"

#include "qdcoop/sync/Summon.h"

#include "qdcoop/core/Core.h"
#include "qdcoop/core/Log.h"
#include "qdcoop/core/Unreal.h"
#include "qdcoop/core/Util.h"
#include "qdcoop/net/Protocol.h"
#include "qdcoop/sync/Coop.h"
#include "qdcoop/sync/EnemySync.h"
#include "qdcoop/sync/GameQueries.h"
#include "qdcoop/sync/PlayerSync.h"
#include "qdcoop/sync/SyncMath.h"
#include "qdcoop/ui/I18n.h"
#include "qdcoop/ui/Overlay.h"

#include "imgui.h"

#include <array>
#include <atomic>
#include <cmath>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace qd::sync {
namespace {

constexpr const char* kTag = "summon";

constexpr uint8_t          kHostSlot              = 0;
constexpr float            kSideOffset            = 150.0f;   // cm beside the host
constexpr float            kLift                  = 10.0f;    // cm above the capsule's resting height
constexpr float            kMaxMissCm             = 300.0f;   // Teleport_to_Loc landed this far away -> retry with K2_TeleportTo
constexpr float            kNearbyTeammateCm      = 1000.0f;  // 10 m 3D radius for adopting a teammate's level list on manual reload
constexpr double           kHoldMinSec            = 1.0;      // keep the player still at least this long after teleporting ...
constexpr double           kSettleSec             = 0.5;      // ... and until the level manager has been idle this long ...
constexpr double           kHoldMaxSec            = 10.0;     // ... max hold for normal same-region teleports
constexpr double           kHoldCrossRegionMaxSec = 20.0;     // ... max hold when ApplyLevelList triggered a cross-region load
constexpr double           kLevelPollSec          = 0.5;      // poll AFS_LevelManager::ActiveList interval
constexpr double           kDeathWindowSec        = 180.0;    // died this recently before a world reload -> "back at your save point"
constexpr std::string_view kLevelListPrefix       = "/Game/RuinsLevel/Maps/LevelLists/";

std::atomic<int>  g_mode{0};   // 0 not in a session, 1 host, 2 client (read by the render thread)
std::atomic<bool> g_busy{false};
std::mutex g_othersMx;
std::vector<std::pair<uint8_t, std::string>> g_others;   // the players one can teleport to (render thread reads)

struct State {
    bool inited = false;
    bool listenersAdded = false;
    gamethread::TickerId ticker = 0;
    SDK::UWorld* world = nullptr;
    bool   wasInSession = false;
    double lastDeadAt = -1e9;
    bool   deathToastPending = false;
    bool   holding = false;
    double holdStart = 0;
    double holdMaxSec = kHoldMaxSec;
    double settleSince = -1;
    const char* holdDoneKey = "summon.done";
    double lastLevelPoll = -1e9;
    std::string localLevelList;
    bool   localFromTriggers = false;
    std::array<std::string, net::kMaxPlayers> remoteLevelList{};
    std::array<bool, net::kMaxPlayers>        remoteFromTriggers{};
};
State& S() {
    static State s;
    return s;
}

bool IsDeadPlayer(SDK::ACharacter* ch) {
    return IsFsPlayer(ch) && static_cast<SDK::AFS_PlayerChar_C*>(ch)->IsDead;
}

bool IsValidLevelListPath(std::string_view path) {
    return path.size() > kLevelListPrefix.size() && path.size() <= net::kMaxLevelListPathBytes &&
           path.compare(0, kLevelListPrefix.size(), kLevelListPrefix) == 0;
}

SDK::AFS_LevelManager* GetLevelManager(SDK::UWorld* world) {
    SDK::UObject* cdo = SDK::AFS_LevelManager::GetDefaultObj();
    if (!cdo || !world) return nullptr;
    static SDK::UFunction* fn = nullptr;
    if (!ue::IsValid(fn)) fn = ue::FindFunction(cdo, "GetLevelManager");
    if (!fn) return nullptr;
    SDK::Params::FS_LevelManager_GetLevelManager p{};
    p.WorldContextObject = world;
    ue::CallFunction(cdo, fn, &p);
    return (p.ReturnValue && ue::IsValid(p.ReturnValue)) ? p.ReturnValue : nullptr;
}

bool IsProcessingLevels(SDK::UWorld* world) {
    SDK::UObject* cdo = SDK::AFS_LevelManager::GetDefaultObj();
    if (!cdo || !world) return false;
    static SDK::UFunction* fn = nullptr;
    if (!ue::IsValid(fn)) fn = ue::FindFunction(cdo, "IsProcessingLevelChanges");
    if (!fn) return false;
    SDK::Params::FS_LevelManager_IsProcessingLevelChanges p{};
    p.WorldContextObject = world;
    ue::CallFunction(cdo, fn, &p);
    return p.ReturnValue;
}

bool ReadLocalLevelList(SDK::UWorld* world, std::string& pathOut, bool& fromTriggersOut) {
    pathOut.clear();
    fromTriggersOut = false;
    SDK::AFS_LevelManager* lm = GetLevelManager(world);
    if (!lm) return false;
    SDK::UFS_LevelList* active = lm->ActiveList;
    if (!active || !ue::IsValid(active)) return false;
    std::string path = ue::PathName(active);
    if (!IsValidLevelListPath(path)) return false;
    bool fromTriggers = false;
    const auto& stack = lm->TriggerLevelListStack;
    if (stack.Num() > 0 && stack.GetDataPtr()) {
        const auto* data = stack.GetDataPtr();
        for (int32_t i = 0; i < stack.Num(); ++i) {
            if (data[i].List == active) {
                fromTriggers = true;
                break;
            }
        }
    }
    pathOut = std::move(path);
    fromTriggersOut = fromTriggers;
    return true;
}

// Finds the closest teammate within `maxDistCm` (3D) who has reported a known UFS_LevelList.
bool FindNearbyTeammateLevelList(SDK::ACharacter* ch, float maxDistCm, std::string& pathOut, bool& fromTriggersOut) {
    auto& s = S();
    if (!ch || !ue::IsValid(ch) || !coop::InSession()) return false;
    const SDK::FVector me = ch->K2_GetActorLocation();
    float bestDist = maxDistCm;
    uint8_t bestSlot = 0xFF;
    for (const auto& m : coop::Members()) {
        if (!m.present || m.isLocal || m.slot >= net::kMaxPlayers) continue;
        if (s.remoteLevelList[m.slot].empty()) continue;
        bool dead = false, sameArea = false;
        net::Vec3f feet{};
        float yaw = 0;
        if (!RemotePlayerInfo(m.slot, dead, sameArea) || !sameArea || !playersync::RemotePose(m.slot, feet, yaw))
            continue;
        const float d = Dist(me, SDK::FVector(feet.x, feet.y, feet.z));
        if (d <= bestDist) {
            bestDist = d;
            bestSlot = m.slot;
        }
    }
    if (bestSlot == 0xFF) return false;
    pathOut = s.remoteLevelList[bestSlot];
    fromTriggersOut = s.remoteFromTriggers[bestSlot];
    return true;
}

bool ApplyLevelList(SDK::UWorld* world, const std::string& listPath, bool fromTriggers) {
    if (!world || !IsValidLevelListPath(listPath)) {
        if (!listPath.empty()) QD_WARN(kTag, "ApplyLevelList: rejected invalid level list path '{}'", listPath);
        return false;
    }
    SDK::UObject* obj = ue::FindObject(listPath);
    if (!obj) obj = ue::LoadObject(listPath);
    SDK::UClass* listCls = SDK::UFS_LevelList::StaticClass();
    if (!obj || !ue::IsValid(obj) || !listCls || !obj->IsA(listCls)) {
        QD_WARN(kTag, "ApplyLevelList: could not resolve UFS_LevelList '{}'", listPath);
        return false;
    }
    SDK::UObject* cdo = SDK::AFS_LevelManager::GetDefaultObj();
    if (!cdo) return false;
    auto* list = static_cast<SDK::UFS_LevelList*>(obj);

    // Matches FS_PlayerChar_C::QueueTeleportLevelLoad: clear stale trigger lists, request a priority load of the
    // target UFS_LevelList (moving it to TriggerLevelListStack when fromTriggers is set), and flush pending
    // level-manager actions asynchronously (bBlocking = false) so BeginHold can wait for streaming to settle.
    {
        static SDK::UFunction* fn = nullptr;
        if (!ue::IsValid(fn)) fn = ue::FindFunction(cdo, "ClearTriggerLevelLists");
        if (fn) {
            SDK::Params::FS_LevelManager_ClearTriggerLevelLists p{};
            p.WorldContextObject = world;
            ue::CallFunction(cdo, fn, &p);
        }
    }
    {
        static SDK::UFunction* fn = nullptr;
        if (!ue::IsValid(fn)) fn = ue::FindFunction(cdo, "RunPriorityLoad");
        if (!fn) {
            QD_WARN(kTag, "ApplyLevelList: RunPriorityLoad not found");
            return false;
        }
        SDK::Params::FS_LevelManager_RunPriorityLoad p{};
        p.WorldContextObject = world;
        p.List = list;
        p.bMoveToTriggerListAfterFinished = fromTriggers;
        ue::CallFunction(cdo, fn, &p);
    }
    {
        static SDK::UFunction* fn = nullptr;
        if (!ue::IsValid(fn)) fn = ue::FindFunction(cdo, "FlushLevelManagerActions");
        if (fn) {
            SDK::Params::FS_LevelManager_FlushLevelManagerActions p{};
            p.WorldContextObject = world;
            p.bBlocking = false;
            ue::CallFunction(cdo, fn, &p);
        }
    }
    QD_INFO(kTag, "applied level list '{}' (fromTriggers={})", listPath, fromTriggers ? 1 : 0);
    return true;
}

void SendLevelList(uint8_t slot, bool fromTriggers, const std::string& path, int toSlot = -1) {
    if (!coop::InSession()) return;
    net::MsgLevelList m{};
    m.ownerSlot = slot;
    m.flags = (!path.empty() && fromTriggers) ? net::kLevelListFromTriggers : uint8_t{0};
    m.path = path;
    const auto bytes = net::Encode(m);
    if (toSlot >= 0) coop::SendToSlot(static_cast<uint8_t>(toSlot), net::Channel::Reliable, bytes);
    else coop::Broadcast(net::Channel::Reliable, bytes);
}

void SendMyLevelList(int toSlot = -1) {
    auto& s = S();
    const auto local = coop::LocalSlot();
    if (!local || !coop::InSession()) return;
    SendLevelList(*local, s.localFromTriggers, s.localLevelList, toSlot);
}

void ResetLevelLists(bool includeLocal) {
    auto& s = S();
    for (auto& p : s.remoteLevelList) p.clear();
    s.remoteFromTriggers.fill(false);
    if (includeLocal) {
        s.localLevelList.clear();
        s.localFromTriggers = false;
        s.lastLevelPoll = -1e9;
    }
}

void OnLevelListMsg(uint8_t fromSlot, const uint8_t* data, size_t size) {
    net::MsgLevelList m{};
    if (!net::Decode(data, size, m)) return;
    if (!m.path.empty() && !IsValidLevelListPath(m.path)) return;
    if (!coop::AcceptRelayed(fromSlot, m, &net::MsgLevelList::ownerSlot, net::Channel::Reliable)) return;

    auto& s = S();
    const bool fromTriggers = !m.path.empty() && (m.flags & net::kLevelListFromTriggers) != 0;
    s.remoteLevelList[m.ownerSlot] = std::move(m.path);
    s.remoteFromTriggers[m.ownerSlot] = fromTriggers;
    QD_DEBUG(kTag, "slot {} level list -> '{}' (fromTriggers={})", m.ownerSlot, s.remoteLevelList[m.ownerSlot],
             fromTriggers ? 1 : 0);
}

void OnMember(const coop::Member& mem, bool joined) {
    auto& s = S();
    if (!joined) {
        if (mem.slot < net::kMaxPlayers) {
            s.remoteLevelList[mem.slot].clear();
            s.remoteFromTriggers[mem.slot] = false;
        }
        return;
    }
    if (mem.isLocal || !coop::IsHost()) return;
    if (SDK::UWorld* world = ue::World()) {
        std::string path;
        bool fromTriggers = false;
        if (ReadLocalLevelList(world, path, fromTriggers)) {
            s.localLevelList = std::move(path);
            s.localFromTriggers = fromTriggers;
        }
    }
    if (!s.localLevelList.empty()) SendMyLevelList(mem.slot);
    for (const auto& m : coop::Members()) {
        if (m.present && !m.isLocal && m.slot != mem.slot && m.slot < net::kMaxPlayers &&
            !s.remoteLevelList[m.slot].empty()) {
            SendLevelList(m.slot, s.remoteFromTriggers[m.slot], s.remoteLevelList[m.slot], mem.slot);
        }
    }
}

void BeginHold(SDK::ACharacter* ch, const char* doneToastKey, double maxSec) {
    auto& s = S();
    if (ch && ue::IsValid(ch) && ch->CharacterMovement && ue::IsValid(ch->CharacterMovement))
        ch->CharacterMovement->DisableMovement();
    s.holding = true;
    s.holdStart = util::NowSec();
    s.holdMaxSec = maxSec;
    s.settleSince = -1;
    s.holdDoneKey = doneToastKey;
    g_busy = true;
}

void EndHold(bool success) {
    auto& s = S();
    if (!s.holding) return;
    s.holding = false;
    g_busy = false;
    SDK::ACharacter* ch = ue::LocalCharacter();
    if (ch && ue::IsValid(ch) && ch->CharacterMovement && ue::IsValid(ch->CharacterMovement))
        ch->CharacterMovement->SetMovementMode(SDK::EMovementMode::MOVE_Falling, 0);   // finds the floor next tick
    if (success && s.holdDoneKey) ui::Toast(ui::Tr(s.holdDoneKey), ui::ToastKind::Success, 3.0f);
}

void DoReloadRegion() {
    auto& s = S();
    if (s.holding) return;
    SDK::UWorld* world = ue::World();
    SDK::ACharacter* ch = ue::LocalCharacter();
    if (!world || !ch || !ue::IsValid(ch)) {
        ui::Toast(ui::Tr("summon.no_world"), ui::ToastKind::Warning);
        return;
    }
    if (IsDeadPlayer(ch)) {
        ui::Toast(ui::Tr("summon.dead"), ui::ToastKind::Warning);
        return;
    }

    std::string localPath;
    bool localFromTriggers = false;
    ReadLocalLevelList(world, localPath, localFromTriggers);

    std::string listPath;
    bool fromTriggers = false;
    const char* source = "local";
    std::string matePath;
    bool mateFromTriggers = false;
    if (FindNearbyTeammateLevelList(ch, kNearbyTeammateCm, matePath, mateFromTriggers) &&
        (matePath != localPath || mateFromTriggers != localFromTriggers)) {
        listPath = std::move(matePath);
        fromTriggers = mateFromTriggers;
        source = "nearby-teammate";
    } else {
        listPath = std::move(localPath);
        fromTriggers = localFromTriggers;
    }

    if (listPath.empty() || !ApplyLevelList(world, listPath, fromTriggers)) {
        ui::Toast(ui::Tr("fix.reload_region_none"), ui::ToastKind::Warning);
        return;
    }

    BeginHold(ch, "fix.reload_region_done", kHoldCrossRegionMaxSec);
    QD_INFO(kTag, "reloading region '{}' (source={}, fromTriggers={})", listPath, source, fromTriggers ? 1 : 0);
    ui::Toast(ui::Tr("fix.reload_region_progress"), ui::ToastKind::Info, 2.5f);
}

void DoSummon(uint8_t target = kHostSlot) {
    auto& s = S();
    const auto local = coop::LocalSlot();
    if (!coop::InSession() || !local || target == *local) {
        ui::Toast(ui::Tr("summon.only_client"), ui::ToastKind::Warning);
        return;
    }
    if (s.holding) return;
    SDK::ACharacter* ch = ue::LocalCharacter();
    if (!ch || !ue::IsValid(ch)) {
        ui::Toast(ui::Tr("summon.no_world"), ui::ToastKind::Warning);
        return;
    }
    if (IsDeadPlayer(ch)) {
        ui::Toast(ui::Tr("summon.dead"), ui::ToastKind::Warning);
        return;
    }
    bool hostDead = false, sameArea = false;
    net::Vec3f feet{};
    float yaw = 0;
    if (!RemotePlayerInfo(target, hostDead, sameArea) || !playersync::RemotePose(target, feet, yaw)) {
        ui::Toast(ui::Tr("summon.no_pos"), ui::ToastKind::Warning);
        return;
    }
    if (!sameArea) {
        ui::Toast(ui::Tr("summon.other_map"), ui::ToastKind::Warning);
        return;
    }

    float half = 90.0f;
    if (ch->CapsuleComponent && ue::IsValid(ch->CapsuleComponent)) {
        const float hh = ch->CapsuleComponent->GetScaledCapsuleHalfHeight();
        if (hh > 1.0f) half = hh;
    }
    const float rad = (yaw + 90.0f) * 3.14159265f / 180.0f;   // to the host's right, so we don't overlap
    const SDK::FVector dest(feet.x + std::cos(rad) * kSideOffset, feet.y + std::sin(rad) * kSideOffset,
                            feet.z + half + kLift);
    const SDK::FRotator rot(0.0f, yaw, 0.0f);

    // TeleportToLocation(UFS_LocationData*, bool) needs a fast-travel data asset, not a position, so the game's own
    // positional teleport (Teleport_to_Loc: actor location + rotation + control rotation) is used; K2_TeleportTo is
    // the fallback when that BP function is missing or did not land where asked.
    const char* how = nullptr;
    if (IsFsPlayer(ch)) {
        if (SDK::UFunction* fn = ue::FindFunction(ch, "Teleport_to_Loc")) {
            SDK::Params::FS_PlayerChar_C_Teleport_to_Loc p{};
            p.NewLocation = dest;
            p.NewRotation = rot;
            p.UpdateTPLight = false;
            p.TPLightRadius = 0.0f;
            p.TPLightWingCrystalColor = false;
            ue::CallFunction(ch, fn, &p);
            if (Dist(ch->K2_GetActorLocation(), dest) <= kMaxMissCm) how = "Teleport_to_Loc";
        }
    }
    if (!how && ch->K2_TeleportTo(dest, rot)) how = "K2_TeleportTo";
    if (!how) {
        QD_WARN(kTag, "teleport to ({:.0f}, {:.0f}, {:.0f}) failed", dest.X, dest.Y, dest.Z);
        ui::Toast(ui::Tr("summon.failed"), ui::ToastKind::Error);
        return;
    }

    // Stream in the target player's active UFS_LevelList when it differs from ours so cross-region teleports load
    // ground, props, pickups and characters without disturbing triggers on same-region teleports.
    bool crossRegionLoad = false;
    if (SDK::UWorld* world = ue::World(); world && target < net::kMaxPlayers && !s.remoteLevelList[target].empty()) {
        std::string localPath;
        bool localFromTriggers = false;
        const bool hasLocal = ReadLocalLevelList(world, localPath, localFromTriggers);
        const bool sameList = hasLocal && localPath == s.remoteLevelList[target] &&
                              localFromTriggers == s.remoteFromTriggers[target];
        if (!sameList) {
            crossRegionLoad = ApplyLevelList(world, s.remoteLevelList[target], s.remoteFromTriggers[target]);
        }
    }

    // Hold still while the level manager streams the destination in, so we don't fall through unloaded floors.
    BeginHold(ch, "summon.done", crossRegionLoad ? kHoldCrossRegionMaxSec : kHoldMaxSec);
    QD_INFO(kTag, "teleported next to slot {} via {} -> ({:.0f}, {:.0f}, {:.0f})", target, how, dest.X, dest.Y, dest.Z);
    ui::Toast(ui::Tr("summon.in_progress"), ui::ToastKind::Info, 2.5f);
}

void Tick(float) {
    auto& s = S();
    const double now = util::NowSec();
    const bool inSession = coop::InSession();
    const bool client = inSession && !coop::IsHost();
    g_mode = !inSession ? 0 : client ? 2 : 1;
    {
        std::vector<std::pair<uint8_t, std::string>> others;
        for (const auto& m : coop::Members())
            if (inSession && m.present && !m.isLocal) others.emplace_back(m.slot, m.name);
        std::lock_guard lk(g_othersMx);
        g_others = std::move(others);
    }

    SDK::UWorld* world = ue::World();
    SDK::ACharacter* ch = ue::LocalCharacter();
    const bool hasChar = ch && ue::IsValid(ch);
    const bool dead = hasChar && IsDeadPlayer(ch);
    if (dead) s.lastDeadAt = now;

    if (world != s.world) {
        s.world = world;
        const bool hadLocal = !s.localLevelList.empty();
        s.localLevelList.clear();
        s.localFromTriggers = false;
        s.lastLevelPoll = -1e9;
        if (hadLocal && inSession) SendMyLevelList();   // tell peers our old world's region is no longer active
        if (s.holding) {   // the old world (and its player) is gone
            s.holding = false;
            g_busy = false;
        }
        if (client && now - s.lastDeadAt < kDeathWindowSec) s.deathToastPending = true;
    }

    if (inSession && !s.wasInSession) {
        if (world) {
            std::string path;
            bool fromTriggers = false;
            if (ReadLocalLevelList(world, path, fromTriggers)) {
                s.localLevelList = std::move(path);
                s.localFromTriggers = fromTriggers;
            }
        }
        if (!s.localLevelList.empty()) SendMyLevelList();
    } else if (!inSession && s.wasInSession) {
        ResetLevelLists(false);
    }
    s.wasInSession = inSession;

    if (world && now - s.lastLevelPoll >= kLevelPollSec) {
        s.lastLevelPoll = now;
        std::string path;
        bool fromTriggers = false;
        if (ReadLocalLevelList(world, path, fromTriggers) &&
            (path != s.localLevelList || fromTriggers != s.localFromTriggers)) {
            s.localLevelList = std::move(path);
            s.localFromTriggers = fromTriggers;
            QD_DEBUG(kTag, "local level list -> '{}' (fromTriggers={})", s.localLevelList,
                     s.localFromTriggers ? 1 : 0);
            if (inSession) SendMyLevelList();
        }
    }

    // Client died and the game reloaded their own save: tell them how to get back.
    if (s.deathToastPending && hasChar && !dead && world) {
        s.deathToastPending = false;
        s.lastDeadAt = -1e9;
        if (client) ui::Toast(ui::Tr("summon.back_at_save"), ui::ToastKind::Info, 8.0f);
    }

    if (s.holding) {
        if (!hasChar) {
            EndHold(false);
            return;
        }
        if (IsProcessingLevels(world)) s.settleSince = -1;
        else if (s.settleSince < 0) s.settleSince = now;
        const double held = now - s.holdStart;
        const bool settled = s.settleSince >= 0 && now - s.settleSince >= kSettleSec;
        if ((held >= kHoldMinSec && settled) || held >= s.holdMaxSec) {
            if (held >= s.holdMaxSec) QD_WARN(kTag, "level streaming still busy after {:.0f} s; releasing the player", held);
            EndHold(true);
        }
    }
}

void DrawTab() {
    const int mode = g_mode.load();
    if (mode != 0) {
        ImGui::TextWrapped("%s", ui::Tr("summon.desc_any"));
        const bool busy = g_busy.load();
        ImGui::BeginDisabled(busy);
        std::vector<std::pair<uint8_t, std::string>> others;
        {
            std::lock_guard lk(g_othersMx);
            others = g_others;
        }
        for (const auto& [slot, name] : others) {
            ImGui::PushID(slot);
            if (ImGui::Button(ui::TrF("summon.to", name).c_str())) {
                const uint8_t t = slot;
                gamethread::Post([t] { DoSummon(t); });
            }
            ImGui::PopID();
        }
        if (others.empty()) ImGui::TextDisabled("%s", ui::Tr("summon.nobody"));
        ImGui::EndDisabled();
        if (busy) ImGui::TextDisabled("%s", ui::Tr("summon.busy"));
    } else {
        ImGui::TextDisabled("%s", ui::Tr("summon.solo"));
    }
}

}  // namespace

void SummonToHost() { DoSummon(kHostSlot); }
void SummonTo(unsigned char slot) { DoSummon(slot); }
void SummonReloadRegion() { DoReloadRegion(); }

void SummonInit() {
    auto& s = S();
    if (s.inited) return;
    s.inited = true;
    if (!s.listenersAdded) {
        s.listenersAdded = true;
        coop::On(net::MsgType::LevelList, OnLevelListMsg);
        coop::AddMemberListener(OnMember);
    }
    s.ticker = gamethread::AddTicker("summon", [](float dt) { Tick(dt); });
    ui::AddMenuTab("summon", "tab.summon", DrawTab, 30);   // title = i18n key
    QD_INFO(kTag, "initialized");
}

void SummonShutdown() {
    auto& s = S();
    if (!s.inited) return;
    if (s.holding) EndHold(false);
    ResetLevelLists(true);
    s.wasInSession = false;
    if (s.ticker) {
        gamethread::RemoveTicker(s.ticker);
        s.ticker = 0;
    }
    s.inited = false;
}

}  // namespace qd::sync
