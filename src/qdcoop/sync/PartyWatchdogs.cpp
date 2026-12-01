// Knights' Domain: party features, watchdogs: nothing may leave the player without controls (a pick-up pause whose
// pickup went away, a teleport or an input lock that never ended), and F5 > Fix > Unstuck. See Party.h.
// Threads: game thread only (hooks, ticks).
//
// Include order: SDK headers FIRST (see GameQueries.cpp for why).
#include "SDK/Engine_classes.hpp"
#include "SDK/QueensDomain_classes.hpp"
#include "SDK/FS_PlayerChar_classes.hpp"
#include "SDK/FS_PlayerChar_parameters.hpp"
#include "SDK/TimeDilationManagement_parameters.hpp"

#include "qdcoop/sync/PartyInternal.h"
#include "qdcoop/sync/Party.h"

#include "qdcoop/core/Log.h"
#include "qdcoop/core/Unreal.h"
#include "qdcoop/core/Util.h"
#include "qdcoop/sync/CoopCharacter.h"
#include "qdcoop/sync/GameQueries.h"
#include "qdcoop/ui/I18n.h"

namespace qd::sync::party {
namespace {

double g_stuckSince = -1, g_lockedSince = -1;

// 1.6.23: the pickup the local player last interacted with (its item lands before the pick-up animation starts)
SDK::UObject* g_interactPickup = nullptr;
double g_interactAt = -1e9;

// The game's pick-up pause (ItemPickupAnimationComp.StartPickupPause): it turns the player's input off and pauses
// time, and EndPickupPause, run by the pickup itself at the end of its animation, turns them back on. A pickup that
// is gone before that (removed by the world sync, unloaded) leaves the player unable to walk, pause or open the menu.
SDK::UObject* g_pickupComp = nullptr;   // the animation component of the pickup being picked up
SDK::UObject* g_pickupOwner = nullptr;
double g_pickupSince = -1, g_pickupGoneSince = -1;

SDK::UObject* TimeDilationCdo() {
    SDK::UClass* c = ue::FindClass("/Game/LD45/Blueprints/TimeDilationManagement.TimeDilationManagement_C");
    return c ? c->ClassDefaultObject : nullptr;
}

// Everything StartPickupPause turned off, back on (what EndPickupPause does).
void EndStuckPickup(SDK::AFS_PlayerChar_C* p) {
    g_pickupComp = g_pickupOwner = nullptr;
    g_pickupSince = g_pickupGoneSince = -1;
    if (!p || !ue::IsValid(p)) return;
    if (SDK::APlayerController* pc = ue::LocalController(); pc && ue::IsValid(pc)) {
        p->EnableInput(pc);
        pc->ResetIgnoreInputFlags();
    }
    if (SDK::UObject* cdo = TimeDilationCdo()) {
        SDK::Params::TimeDilationManagement_C_Set_Pause_Time_Dilation tp{};
        tp.Pause = false;
        tp.__WorldContext = p;
        ue::Call(cdo, "Set Pause Time Dilation", tp);
    }
    p->CustomTimeDilation = 1.0f;
    SDK::Params::FS_PlayerChar_C_SetPlayerDoingQuickInteraction qi{};
    qi.DoingIt = false;
    ue::Call(p, "SetPlayerDoingQuickInteraction", qi);
}

}  // namespace

void OnPickupInteractPre(hooks::CallInfo& ci) {
    if (!ci.params) return;
    // Interact(PlayerInteracting): only the local player's own pick-ups
    SDK::UObject* who = *static_cast<SDK::UObject**>(ci.params);
    if (who && who != static_cast<SDK::UObject*>(ue::LocalCharacter())) return;
    g_interactPickup = ci.object;
    g_interactAt = util::NowSec();
}

void OnPickupPauseStart(hooks::CallInfo& ci) {
    g_pickupComp = ci.object;
    auto* comp = static_cast<SDK::UActorComponent*>(ci.object);
    g_pickupOwner = comp ? comp->GetOwner() : nullptr;
    g_pickupSince = util::NowSec();
    g_pickupGoneSince = -1;
}

void OnPickupPauseEnd(hooks::CallInfo& ci) {
    if (ci.object == g_pickupComp) {
        g_pickupComp = g_pickupOwner = nullptr;
        g_pickupSince = g_pickupGoneSince = -1;
    }
}

bool PickupPauseActive() { return g_pickupSince > 0; }
SDK::UObject* PickupPauseOwner() { return g_pickupOwner; }
SDK::UObject* RecentInteractPickup(double withinSec) {
    return util::NowSec() - g_interactAt < withinSec ? g_interactPickup : nullptr;
}

void TickWatchdogs(double now) {
    SDK::AFS_PlayerChar_C* p = LocalPlayer();
    const GameState& g = Game();
    // a pick-up pause whose pickup went away (1 s), or one that never ended (20 s, outside dialogue and menus)
    if (g_pickupSince > 0) {
        const bool gone = !g_pickupComp || !ue::IsValid(g_pickupComp) || !g_pickupOwner || !ue::IsValid(g_pickupOwner);
        if (gone && g_pickupGoneSince < 0) g_pickupGoneSince = now;
        const bool lost = gone && now - g_pickupGoneSince > 1.0;
        const bool tooLong = now - g_pickupSince > 20.0 && !g.dialogue && !g.uiMode && !ui::IsMenuOpen();
        if (lost || tooLong) {
            QD_WARN(kTag, "watchdog: a pick-up pause did not end ({}), giving the controls back", lost ? "the pickup is gone" : "20 s");
            EndStuckPickup(p);
        }
    }
    // a teleport of the game that never ends (it blocks all input)
    const bool teleporting = p && (p->Teleporting || p->QuickTeleporting);
    if (teleporting) {
        if (g_stuckSince < 0) g_stuckSince = now;
        if (now - g_stuckSince > 25.0) {
            QD_WARN(kTag, "watchdog: a teleport did not end in 25 s, ending it the game's own way");
            CharacterEndStuckTeleport(p);
            ui::Toast(ui::Tr("fix.auto_unstuck"), ui::ToastKind::Warning, 5.0f);
            g_stuckSince = -1;
        }
    } else {
        g_stuckSince = -1;
    }
    // input locked for loading or a cutscene, with neither going on (nor a dialogue, a menu or a pick-up)
    if (p && g.inputLocked && !g.cutscene && !g.loading && !g.dialogue && !g.uiMode && !teleporting && g_pickupSince <= 0) {
        if (g_lockedSince < 0) g_lockedSince = now;
        if (now - g_lockedSince > 30.0) {
            QD_WARN(kTag, "watchdog: input locked for 30 s with no loading or cutscene, unlocking it");
            ue::CallNoParams(p, "UnlockInputForLoadingOrCutscene");
            ue::CallNoParams(p, "SlightDelayEnableInput");
            g_lockedSince = -1;
        }
    } else {
        g_lockedSince = -1;
    }
}

void AddWatchdogHooks(std::vector<hooks::HookId>& out) {
    out.push_back(hooks::AddPost("/Game/Blueprints/ItemPickupAnimationComp.ItemPickupAnimationComp_C:StartPickupPause",
                                 OnPickupPauseStart));
    out.push_back(hooks::AddPre("/Game/Blueprints/ItemPickup_Base.ItemPickup_Base_C:Interact",
                                [](hooks::CallInfo& ci) { OnPickupInteractPre(ci); return false; }));
    out.push_back(hooks::AddPost("/Game/Blueprints/ItemPickupAnimationComp.ItemPickupAnimationComp_C:EndPickupPause",
                                 OnPickupPauseEnd));
}

}  // namespace qd::sync::party

namespace qd::sync {

void PartyUnstuck() {
    gamethread::Post([] {
        using namespace party;
        SDK::AFS_PlayerChar_C* p = LocalPlayer();
        if (!p) return;
        QD_INFO(kTag, "unstuck (Fix tab): teleporting {} quick {}, pick-up pause {}, input lock {}", p->Teleporting,
                p->QuickTeleporting, g_pickupSince > 0, Game().inputLocked);
        S().rest = RestJob{};
        S().driving = false;
        // every way the game takes the controls away, given back: a teleport, loading or a cutscene, a pick-up
        // pause, ignored move or look input, paused time
        CharacterEndStuckTeleport(p);
        EndStuckPickup(p);
        g_lockedSince = g_stuckSince = -1;
        p->DisableJump = false;
        p->KnockedDown = false;
        if (p->CharacterMovement && ue::IsValid(p->CharacterMovement))
            p->CharacterMovement->SetMovementMode(SDK::EMovementMode::MOVE_Falling, 0);
        ReleaseTradeCapture();
        ui::SetInputCapture("lobby", false);
    });
}

bool PartyPickingUp(const SDK::UObject* pickup) {
    return pickup && party::g_pickupSince > 0 && pickup == party::g_pickupOwner;
}

}  // namespace qd::sync
