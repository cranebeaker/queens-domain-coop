// Knights' Domain: party features, checkpoints: party rest / party save, and the host's autosave. See Party.h.
// Threads: game thread only (hooks, ticks, messages).
//
// Party rest / party save: a player who presses Rest or Save in a checkpoint's menu tells the others; each of them is
// taken there with the game's own fast travel to that checkpoint, opens the checkpoint's menu and presses the same
// button through the menu's own handler, then leaves through the menu's own Leave, so HUD, controls and enemies come
// back the way the game does it. Someone dead, in a cutscene or already resting is skipped and told.
//
// Include order: SDK headers FIRST (see GameQueries.cpp for why).
#include "SDK/Engine_classes.hpp"
#include "SDK/QueensDomain_classes.hpp"
#include "SDK/QueensDomain_parameters.hpp"
#include "SDK/FS_PlayerChar_classes.hpp"
#include "SDK/FS_PlayerChar_parameters.hpp"
#include "SDK/Checkpoint_classes.hpp"
#include "SDK/Checkpoint_parameters.hpp"
#include "SDK/SaveMenu_classes.hpp"
#include "SDK/SaveMenu_parameters.hpp"

#include "qdcoop/sync/PartyInternal.h"
#include "qdcoop/sync/Party.h"

#include "qdcoop/core/Config.h"
#include "qdcoop/core/Log.h"
#include "qdcoop/core/Unreal.h"
#include "qdcoop/core/Util.h"
#include "qdcoop/sync/Coop.h"
#include "qdcoop/sync/EnemySync.h"
#include "qdcoop/sync/CoopCharacter.h"
#include "qdcoop/sync/GameQueries.h"
#include "qdcoop/sync/SyncMath.h"
#include "qdcoop/ui/I18n.h"

namespace qd::sync::party {
namespace {

constexpr const char* kCheckpointClass = "/Game/LD45/Blueprints/Checkpoint/Checkpoint.Checkpoint_C";
constexpr const char* kFnRestButton =
    "/Game/UI/Menus/SaveMenu.SaveMenu_C:BndEvt__SaveMenu_RestButton_K2Node_ComponentBoundEvent_0_CommonButtonBaseClicked__DelegateSignature";
constexpr const char* kFnSaveButton =
    "/Game/UI/Menus/SaveMenu.SaveMenu_C:BndEvt__SavedPopup_SaveButton_K2Node_ComponentBoundEvent_3_CommonButtonBaseClicked__DelegateSignature";
constexpr const char* kRestButtonName =
    "BndEvt__SaveMenu_RestButton_K2Node_ComponentBoundEvent_0_CommonButtonBaseClicked__DelegateSignature";
constexpr const char* kSaveButtonName =
    "BndEvt__SavedPopup_SaveButton_K2Node_ComponentBoundEvent_3_CommonButtonBaseClicked__DelegateSignature";

constexpr float  kRestNearCm        = 1500.0f; // a follower this close to the checkpoint walks over instead of travelling
constexpr double kRestTravelMaxSec  = 40.0;
constexpr double kRestMenuMaxSec    = 6.0;
constexpr double kRestRunMaxSec     = 25.0;

// The checkpoint menu on the screen: the player's own (the game sets CurrentSaveMenu when it opens one and clears it
// on Leave; a menu being taken down is not it).
SDK::USaveMenu_C* OpenSaveMenu(SDK::AFS_PlayerChar_C* p) {
    SDK::USaveMenu_C* m = p ? p->CurrentSaveMenu : nullptr;
    if (!m || !ue::IsValid(m) || m->Removed || !InViewport(m)) return nullptr;
    return m;
}

bool LevelsBusy() {
    SDK::UObject* cdo = SDK::AFS_LevelManager::GetDefaultObj();
    SDK::UWorld* world = ue::World();
    if (!cdo || !world) return false;
    static SDK::UFunction* fn = nullptr;
    if (!ue::IsValid(fn)) fn = ue::FindFunction(cdo, "IsProcessingLevelChanges");
    if (!fn) return false;
    SDK::Params::FS_LevelManager_IsProcessingLevelChanges q{};
    q.WorldContextObject = world;
    ue::CallFunction(cdo, fn, &q);
    return q.ReturnValue;
}

void RestFail(const char* key) {
    auto& s = S();
    QD_WARN(kTag, "party rest from slot {} not followed: {}", s.rest.from, key);
    if (s.rest.step == RestStep::Travel) CharacterEndStuckTeleport(LocalPlayer());
    ui::Toast(ui::TrF(key, NameOf(s.rest.from)), ui::ToastKind::Warning, 5.0f);
    s.rest.step = RestStep::Idle;
    s.driving = false;
}

SDK::ACheckpoint_C* NearestCheckpoint(const SDK::FVector& at, float maxCm) {
    SDK::UClass* cls = ue::FindClass(kCheckpointClass);
    if (!cls) return nullptr;
    std::vector<SDK::AActor*> all;
    ActorsOfClass(cls, all);
    SDK::ACheckpoint_C* best = nullptr;
    float bestD = maxCm;
    for (SDK::AActor* a : all) {
        if (!a || !ue::IsValid(a)) continue;
        const float d = Dist(a->K2_GetActorLocation(), at);
        if (d < bestD) {
            bestD = d;
            best = static_cast<SDK::ACheckpoint_C*>(a);
        }
    }
    return best;
}

// 1.6.11, host: its game was saved (autosave, a checkpoint's Save, the game's own): friends save their character too
void OnGameSaved(hooks::CallInfo&) {
    if (!coop::InSession() || !coop::IsHost()) return;
    net::MsgParty m;
    m.kind = net::PartyKind::Saved;
    m.arg = static_cast<int32_t>(SavedArg::HostSaved);
    Send(std::move(m));
}

// ------------------------------------------------------------------ autosave (1.6.10)
// A game over reloads the host's last save, while a friend's character file is saved every two minutes: play test,
// the host lost a boss upgrade, loot sacks and the double dash the friend kept, and the pickups stayed gone from the
// world. The host's game is now saved every two minutes and right after a big moment (an upgrade, key item, weapon
// or loot sack is picked up or shared), as the host picks in F5 > Co-op (default: both).
constexpr double kAutosaveEverySec = 120.0;
constexpr double kMomentDelaySec   = 3.0;    // after the pickup's own animation
double g_nextAutosave = 0, g_momentAt = -1;

constexpr float  kFightRangeCm = 5000.0f;   // 1.6.15: no autosave while an enemy this close to a player fights ...
constexpr double kFightCalmSec = 5.0;       // ... and until it has been calm this long
double g_lastFightAt = -1e9;

bool SafeToSave(SDK::AFS_PlayerChar_C* p) {
    auto& s = S();
    // 1.6.15: never mid-fight (play test: an autosave during a golem fight, then a game over, and the golem was gone
    // after the reload)
    const double now = util::NowSec();
    if (EnemySyncFightNear(kFightRangeCm)) g_lastFightAt = now;
    if (now - g_lastFightAt < kFightCalmSec) return false;
    if (!p || p->IsDead || p->Teleporting || p->QuickTeleporting || p->Resting || GameBusy()) return false;
    if (s.localDowned || s.rest.step != RestStep::Idle || PickupPauseActive()) return false;
    for (const auto& m : coop::Members())
        if (m.present && s.downed[m.slot]) return false;
    return true;
}

}  // namespace

// A player pressed Rest or Save in a checkpoint's menu.
void OnMenuButton(hooks::CallInfo& ci, bool save) {
    auto& s = S();
    if (s.driving || !coop::InSession()) return;
    auto* menu = static_cast<SDK::USaveMenu_C*>(ci.object);
    if (!menu || !ue::IsValid(menu) || !ue::IsValid(menu->Checkpoint)) return;
    SDK::Params::Checkpoint_C_GetLocationData ld{};
    if (!ue::Call(menu->Checkpoint, "GetLocationData", ld) || !ld.ReturnValue) {
        QD_WARN(kTag, "party {}: the checkpoint has no location data", save ? "save" : "rest");
        return;
    }
    net::MsgParty m;
    m.kind = net::PartyKind::Rest;
    m.arg = save ? 1 : 0;
    m.id = ++s.restSeq;
    m.text = ue::PathName(ld.ReturnValue);
    m.pos = ToVec(menu->Checkpoint->K2_GetActorLocation());
    QD_INFO(kTag, "party {} at {}", save ? "save" : "rest", m.text);
    Send(std::move(m));
    ui::Toast(ui::Tr(save ? "party.save_sent" : "party.rest_sent"), ui::ToastKind::Info, 3.0f);
}

void StartRest(const net::MsgParty& m) {
    auto& s = S();
    SDK::AFS_PlayerChar_C* p = LocalPlayer();
    s.rest = RestJob{};
    s.rest.from = m.fromSlot;
    s.rest.save = m.arg == 1;
    s.rest.locPath = m.text;
    s.rest.pos = m.pos;
    if (!p || p->IsDead) return RestFail("party.rest_missed_dead");
    if (p->CurrentCutsceneManager || p->InIntroCutscene) return RestFail("party.rest_missed_busy");
    if (p->Resting || OpenSaveMenu(p)) return RestFail("party.rest_missed_busy");
    if (s.localDowned) GetUp(p);   // a rest stands a downed player up
    if (s.trade.stage != TradeStage::None) {
        SendTo(s.trade.peer, net::PartyKind::TradeCancel, s.trade.id);
        s.trade = Trade{};
    }
    ui::Toast(ui::TrF(s.rest.save ? "party.save_follow" : "party.rest_follow", NameOf(m.fromSlot)), ui::ToastKind::Info, 4.0f);
    s.rest.stepAt = util::NowSec();
    if (Dist(p->K2_GetActorLocation(), s.rest.pos) <= kRestNearCm) {
        s.rest.step = RestStep::FindCheckpoint;
        return;
    }
    auto* loc = static_cast<SDK::UFS_LocationData*>(ue::LoadObject(s.rest.locPath));
    if (!loc) return RestFail("party.rest_missed_far");
    SDK::Params::FS_PlayerChar_C_TeleportToLocation t{};
    t.Location_Data = loc;
    t.GreenFX = false;
    if (!ue::Call(p, "TeleportToLocation", t)) return RestFail("party.rest_missed_far");
    QD_INFO(kTag, "party rest: travelling to {}", s.rest.locPath);
    s.rest.step = RestStep::Travel;
}

void TickRest(double now) {
    auto& s = S();
    RestJob& r = s.rest;
    if (r.step == RestStep::Idle) return;
    SDK::AFS_PlayerChar_C* p = LocalPlayer();
    if (!p) {
        if (now - r.stepAt > kRestTravelMaxSec) RestFail("party.rest_missed_far");
        return;   // a level load during the travel: wait for the character
    }
    const double inStep = now - r.stepAt;
    auto next = [&](RestStep st) {
        r.step = st;
        r.stepAt = now;
    };
    // the menu found once is kept while it is still the player's and on the screen
    auto menu = [&]() -> SDK::USaveMenu_C* {
        if (r.menu && r.menu == p->CurrentSaveMenu && ue::IsValid(r.menu) && !r.menu->Removed && InViewport(r.menu))
            return r.menu;
        r.menu = OpenSaveMenu(p);
        return r.menu;
    };
    switch (r.step) {
        case RestStep::Travel:
            if (inStep < 1.5 || p->Teleporting || p->QuickTeleporting || LevelsBusy()) {
                if (inStep > kRestTravelMaxSec) RestFail("party.rest_missed_far");
                return;
            }
            next(RestStep::FindCheckpoint);
            return;
        case RestStep::FindCheckpoint: {
            r.checkpoint = NearestCheckpoint(ToFVector(r.pos), 2500.0f);
            if (!r.checkpoint) {
                if (inStep > 10.0) RestFail("party.rest_missed_far");
                return;
            }
            const SDK::FVector cp = r.checkpoint->K2_GetActorLocation();
            if (Dist(p->K2_GetActorLocation(), cp) > 400.0f) {
                const float half = p->CapsuleComponent ? p->CapsuleComponent->GetScaledCapsuleHalfHeight() : 90.0f;
                const SDK::FVector dest(cp.X + 180.0f, cp.Y, cp.Z + half + 20.0f);
                p->K2_TeleportTo(dest, p->K2_GetActorRotation());
            }
            next(RestStep::OpenMenu);
            return;
        }
        case RestStep::OpenMenu:
            if (inStep < 0.3) return;
            if (!ue::IsValid(r.checkpoint)) return RestFail("party.rest_missed_far");
            if (!menu()) {
                s.driving = true;
                SDK::Params::Checkpoint_C_Interact in{};
                in.PlayerInteracting = p;
                ue::Call(r.checkpoint, "Interact", in);
            }
            next(RestStep::Press);
            return;
        case RestStep::Press: {
            SDK::USaveMenu_C* m = menu();
            if (!m) {
                if (inStep > kRestMenuMaxSec) RestFail("party.rest_missed_busy");
                return;
            }
            if (inStep < 0.6) return;   // let the menu finish opening
            struct { SDK::UCommonButtonBase* Button = nullptr; } btn;
            s.driving = true;
            ue::Call(m, r.save ? kSaveButtonName : kRestButtonName, btn);
            r.sawResting = false;
            next(RestStep::WaitDone);
            return;
        }
        case RestStep::WaitDone: {
            if (p->Resting) r.sawResting = true;
            SDK::USaveMenu_C* m = menu();
            bool done;
            if (r.save) done = inStep > 1.5 && m && !m->Saving;
            else done = inStep > 2.0 && !p->Resting && (r.sawResting || inStep > 6.0) && m;
            if (!done && inStep < kRestRunMaxSec) return;
            next(RestStep::Close);
            return;
        }
        case RestStep::Close: {
            if (inStep < 0.4) return;
            if (SDK::USaveMenu_C* m = menu()) ue::CallNoParams(m, "Close");
            QD_INFO(kTag, "party {} done", r.save ? "save" : "rest");
            ui::Toast(ui::Tr(r.save ? "party.save_done" : "party.rest_done"), ui::ToastKind::Success, 3.0f);
            r = RestJob{};
            s.driving = false;
            return;
        }
        default:
            r = RestJob{};
            s.driving = false;
            return;
    }
}

void NoteBigMoment() {
    if (coop::IsHost() && config::Get().autosave != "off" && g_momentAt < 0) g_momentAt = util::NowSec() + kMomentDelaySec;
}

void TickAutosave(double now) {
    if (!coop::InSession() || !coop::IsHost()) {
        g_nextAutosave = now + kAutosaveEverySec;
        g_momentAt = -1;
        return;
    }
    const std::string& mode = config::Get().autosave;
    if (mode == "off") return;
    const bool moment = g_momentAt >= 0 && now >= g_momentAt;
    const bool timer = mode == "both" && now >= g_nextAutosave;
    if (!moment && !timer) return;
    SDK::AFS_PlayerChar_C* p = LocalPlayer();
    if (!SafeToSave(p)) return;   // tried again next tick
    if (SaveGameToDisk(p)) QD_INFO(kTag, "autosave ({})", moment ? "big moment" : "every two minutes");
    g_nextAutosave = now + kAutosaveEverySec;
    g_momentAt = -1;
}

// 1.6.12, F5 > Co-op > Save now: the host's game is saved where everyone is (a friend's press asks the host). The
// game brings a player back at their last checkpoint, so this keeps progress, not the place.
void HostSaveNow(uint8_t askedBy) {
    if (!coop::InSession() || !coop::IsHost()) return;
    SDK::AFS_PlayerChar_C* p = LocalPlayer();
    const bool ok = SafeToSave(p);
    if (ok && SaveGameToDisk(p)) {
        QD_INFO(kTag, "saved now (asked by slot {})", askedBy);
        g_nextAutosave = util::NowSec() + kAutosaveEverySec;
    }
    const char* key = ok ? "save.done" : "save.not_now";
    if (askedBy == 0) ui::Toast(ui::Tr(key), ok ? ui::ToastKind::Success : ui::ToastKind::Warning, 4.0f);
    else SendTo(askedBy, net::PartyKind::Saved, 0, static_cast<int32_t>(ok ? SavedArg::SaveDone : SavedArg::SaveNotNow));
}

void AddCheckpointHooks(std::vector<hooks::HookId>& out) {
    out.push_back(hooks::AddPost(kFnRestButton, [](hooks::CallInfo& ci) { OnMenuButton(ci, false); }));
    out.push_back(hooks::AddPost(kFnSaveButton, [](hooks::CallInfo& ci) { OnMenuButton(ci, true); }));
    out.push_back(hooks::AddPost("/Game/Blueprints/SaveSystem/SaveFunctions.SaveFunctions_C:SaveGameToDisk", OnGameSaved));
}

}  // namespace qd::sync::party

namespace qd::sync {

void PartySaveNow() {
    gamethread::Post([] {
        if (!coop::InSession()) return;
        if (coop::IsHost()) party::HostSaveNow(0);
        else party::SendTo(0, net::PartyKind::Saved, 0, static_cast<int32_t>(party::SavedArg::AskSave));
    });
}

}  // namespace qd::sync
