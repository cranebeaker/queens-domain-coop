// Knights' Domain: party features, down instead of dead. See Party.h.
// Threads: game thread only (hooks, ticks, messages).
//
// The game kills the player through FS_PlayerChar_C:Kill. While a teammate in the same area is up, that call is
// skipped and the player is down instead: no movement, attacks, items or interaction, no damage taken, and everyone
// sees them lying. A teammate who holds Interact next to them for kReviveSec revives them at kReviveFraction of their
// health. Nobody left who could revive them (all down, gone, in another area) -> the game's own death runs.
//
// Include order: SDK headers FIRST (see GameQueries.cpp for why).
#include "SDK/Engine_classes.hpp"
#include "SDK/QueensDomain_classes.hpp"
#include "SDK/FB_Utils_classes.hpp"
#include "SDK/FB_Utils_parameters.hpp"
#include "SDK/FS_PlayerChar_classes.hpp"
#include "SDK/FS_PlayerChar_parameters.hpp"

#include "qdcoop/sync/PartyInternal.h"
#include "qdcoop/sync/Party.h"

#include <algorithm>
#include <cmath>
#include <iterator>
#include <string_view>

#include "qdcoop/core/Log.h"
#include "qdcoop/core/Unreal.h"
#include "qdcoop/core/Util.h"
#include "qdcoop/sync/Coop.h"
#include "qdcoop/sync/EnemySync.h"
#include "qdcoop/sync/GameQueries.h"
#include "qdcoop/sync/PlayerSync.h"
#include "qdcoop/sync/SyncMath.h"
#include "qdcoop/sync/WorldSync.h"
#include "qdcoop/ui/I18n.h"

namespace qd::sync::party {
namespace {

constexpr const char* kFnKill = "/Game/Player/FS_PlayerChar.FS_PlayerChar_C:Kill";
constexpr const char* kFnPlayerDamage = "/Game/Player/FS_PlayerChar.FS_PlayerChar_C:TryApplyDamage";

// The player's own controls that a downed player loses (look and the pause / status menus stay).
constexpr const char* kBlockedWhileDown[] = {
    "AddMovementInputAxes",
    "InpActEvt_Jump_K2Node_InputActionEvent_0", "InpActEvt_Jump_K2Node_InputActionEvent_1",
    "InpActEvt_Attack_K2Node_InputActionEvent_4", "InpActEvt_Attack_K2Node_InputActionEvent_5",
    "InpActEvt_NextDagger_K2Node_InputActionEvent_6", "InpActEvt_LastDagger_K2Node_InputActionEvent_7",
    "InpActEvt_NormalDaggerThrow_K2Node_InputActionEvent_8", "InpActEvt_UltraAttack_K2Node_InputActionEvent_9",
    "InpActEvt_NextWeapon_K2Node_InputActionEvent_10", "InpActEvt_LastWeapon_K2Node_InputActionEvent_11",
    "InpActEvt_SecondaryAttack_K2Node_InputActionEvent_12", "InpActEvt_SecondaryAttack_K2Node_InputActionEvent_13",
    "InpActEvt_WindDash_K2Node_InputActionEvent_14",
    "InpActEvt_EquipThrowWeapon1_K2Node_InputActionEvent_15", "InpActEvt_EquipThrowWeapon2_K2Node_InputActionEvent_16",
    "InpActEvt_EquipThrowWeapon3_K2Node_InputActionEvent_17", "InpActEvt_EquipWeapon1_K2Node_InputActionEvent_18",
    "InpActEvt_EquipWeapon2_K2Node_InputActionEvent_19", "InpActEvt_EquipWeapon3_K2Node_InputActionEvent_20",
    "InpActEvt_UseItem_K2Node_InputActionEvent_21",
    "InpActEvt_LastItem_K2Node_InputActionEvent_28", "InpActEvt_NextItem_K2Node_InputActionEvent_29",
    "InpActEvt_Interact_K2Node_InputActionEvent_30", "InpActEvt_Interact_K2Node_InputActionEvent_31",
};

constexpr float  kReviveRangeCm     = 250.0f;
constexpr float  kReviveZRangeCm    = 200.0f;
constexpr double kReviveImmuneSec   = 2.0;    // no damage right after standing up
constexpr double kBleedOutGraceSec  = 4.0;    // nobody could revive us this long -> the game's own death
constexpr double kGiveUpSec         = 3.0;    // a downed player holds Interact this long to give up

bool TeammateCanRevive(bool anyArea = false) {
    auto local = coop::LocalSlot();
    if (!local || !coop::InSession()) return false;
    for (const auto& m : coop::Members()) {
        if (!m.present || m.isLocal || m.slot == *local || S().downed[m.slot]) continue;
        bool dead = false, sameArea = false;
        if (RemotePlayerInfo(m.slot, dead, sameArea) && !dead && (sameArea || anyArea)) return true;
    }
    return false;
}

void GoDown(SDK::AFS_PlayerChar_C* p) {
    QD_INFO(kTag, "down instead of dead (a teammate can revive)");
    if (p->CharacterMovement && ue::IsValid(p->CharacterMovement)) p->CharacterMovement->StopMovementImmediately();
    SetDowned(true);
    ui::Toast(ui::Tr("party.down"), ui::ToastKind::Warning, 8.0f);
}

// The game's own death, for real (nobody can revive us).
void DieForReal(const char* why) {
    auto& s = S();
    SDK::AFS_PlayerChar_C* p = LocalPlayer();
    SetDowned(false);
    if (!p || p->IsDead) return;
    QD_INFO(kTag, "down -> dead ({})", why);
    if (std::string_view(why) == "nobody left to revive") WorldSyncPartyWiped();
    SDK::Params::FS_PlayerChar_C_Kill k{};
    k.B33smentDeath = false;
    s.allowKill = true;
    ue::Call(p, "Kill", k);
    s.allowKill = false;
}

bool OnKillPre(hooks::CallInfo& ci) {
    auto& s = S();
    if (s.allowKill) return false;
    SDK::AFS_PlayerChar_C* p = LocalPlayer();
    if (!p || ci.object != p) return false;
    if (s.localDowned) return true;           // already down: stay down
    if (!s.downEnabled || !TeammateCanRevive()) {   // alone: the game's own death
        // 1.6.10: with every teammate down (or dead) that is a game over for the party, as "nobody left to revive" is:
        // the world goes back to the host's save (before, pickups taken since the save stayed gone)
        if (coop::InSession() && !TeammateCanRevive(true)) {
            bool anyMate = false;
            for (const auto& m : coop::Members())
                if (m.present && !m.isLocal) anyMate = true;
            if (anyMate) {
                QD_INFO(kTag, "dead with every teammate down: game over for the party");
                WorldSyncPartyWiped();
            }
        }
        return false;
    }
    GoDown(p);
    return true;
}

bool OnPlayerDamagePre(hooks::CallInfo& ci) {
    auto& s = S();
    if (!s.localDowned && util::NowSec() >= s.immuneUntil) return false;
    if (ci.object != ue::LocalCharacter()) return false;
    if (ci.params) static_cast<SDK::Params::FS_PlayerChar_C_TryApplyDamage*>(ci.params)->ReturnValue = false;
    if (ci.result) *static_cast<bool*>(ci.result) = false;
    return true;
}

bool OnBlockedInputPre(hooks::CallInfo& ci) {
    return S().localDowned && ci.object == ue::LocalCharacter();
}

// First person: on our own screen "lying down" is the camera on the ground, tilted. Eased in and out; the camera's
// own offsets are put back when we stand up (or the character changes).
struct DownView {
    SDK::UCameraComponent* cam = nullptr;
    SDK::FVector baseLoc{};
    SDK::FRotator baseRot{};
    float blend = 0;
    double lastAt = 0;
} g_dv;

}  // namespace

void SetDowned(bool down) {
    auto& s = S();
    if (s.localDowned == down) return;
    s.localDowned = down;
    s.downedAt = util::NowSec();
    s.downedLife = CharacterLife();
    s.noReviverSince = -1;
    s.revivingMe = -1;
    s.givenUp = false;
    s.giveUpHoldSince = -1;
    s.giveUpProgress = 0;
    if (auto slot = coop::LocalSlot()) s.downed[*slot] = down;
    net::MsgParty m;
    m.kind = net::PartyKind::Downed;
    m.arg = down ? 1 : 0;
    if (SDK::ACharacter* ch = ue::LocalCharacter(); ch && ue::IsValid(ch)) m.pos = ToVec(ch->K2_GetActorLocation());
    Send(std::move(m));
}

// Up again where we lie, at the revive health (a revive, or a party rest that takes a downed player along).
void GetUp(SDK::AFS_PlayerChar_C* p) {
    SetDowned(false);
    if (!p) return;
    if (p->Health < 0) p->Health = 0;
    SDK::Params::FS_PlayerChar_C_HealForPercent h{};
    h.Percent = kReviveFraction;
    ue::Call(p, "HealForPercent", h);
}

void StandUp(uint8_t by) {
    auto& s = S();
    SDK::AFS_PlayerChar_C* p = LocalPlayer();
    if (!s.localDowned || !p) return;
    GetUp(p);
    s.immuneUntil = util::NowSec() + kReviveImmuneSec;
    QD_INFO(kTag, "revived by slot {} (health {:.0f})", by, p->Health);
    ui::Toast(ui::TrF("party.revived_by", NameOf(by)), ui::ToastKind::Success, 4.0f);
}

bool InteractHeld(SDK::AFS_PlayerChar_C* p) {
    if (S().forceHold) return true;
    SDK::UClass* cls = SDK::UFB_InputSubsystem::StaticClass();
    SDK::UObject* cdo = cls ? cls->ClassDefaultObject : nullptr;
    if (!cdo) return false;
    static SDK::UFunction* fn = nullptr;
    if (!ue::IsValid(fn)) fn = ue::FindFunction(cdo, "IsInputActionKeyDown");
    if (!fn) return false;
    SDK::Params::FB_InputSubsystem_IsInputActionKeyDown q{};
    q.WorldContextObject = p;
    q.Action = ue::MakeName("Interact");
    ue::CallFunction(cdo, fn, &q);
    return q.ReturnValue;
}

// The camera looks at (x, y, z) (within `radius` cm of the line of sight, a little more far away).
bool LookingAt(SDK::AFS_PlayerChar_C* p, float x, float y, float z, float radius) {
    SDK::UCameraComponent* c = p ? p->FirstPersonCamera : nullptr;
    if (!c || !ue::IsValid(c)) return false;
    const SDK::FVector eye = c->K2_GetComponentLocation();
    const SDK::FVector f = c->GetForwardVector();
    const float dx = x - eye.X, dy = y - eye.Y, dz = z - eye.Z;
    const float along = dx * f.X + dy * f.Y + dz * f.Z;
    if (along < 20.0f) return false;
    const float px = dx - f.X * along, py = dy - f.Y * along, pz = dz - f.Z * along;
    return std::sqrt(px * px + py * py + pz * pz) <= radius + along * 0.05f;
}

void StopReviving() {
    auto& s = S();
    if (s.reviveTarget >= 0) SendTo(static_cast<uint8_t>(s.reviveTarget), net::PartyKind::Reviving, 0, 0);
    s.reviveTarget = -1;
    s.reviveProgress = 0;
}

void TickRevive(double now) {
    auto& s = S();
    SDK::AFS_PlayerChar_C* p = LocalPlayer();
    if (!coop::InSession()) {
        if (s.localDowned) DieForReal("session ended");
        s.reviveTarget = -1;
        s.reviveCandidate = -1;
        return;
    }
    if (!p) return;

    if (s.localDowned) {
        // 1.6.7: quitting to the main menu while down kept the flag, and the next load's fresh character was killed
        // at once ("nobody left to revive"; play test: a black screen after loading, "can't teleport while dead").
        // A character other than the one that went down is a new life: it stands.
        if (CharacterLife() != s.downedLife) {
            QD_INFO(kTag, "down state dropped: a new character (the world was left or reloaded while down)");
            SetDowned(false);
            return;
        }
        if (p->IsDead) {   // the game killed us another way (a pit, a reload)
            SetDowned(false);
            return;
        }
        // give up: hold Interact (only while nobody is reviving us)
        if (!s.givenUp) {
            if (s.revivingMe < 0 && !GameBusy() && InteractHeld(p)) {
                if (s.giveUpHoldSince < 0) s.giveUpHoldSince = now;
                s.giveUpProgress = static_cast<float>(std::clamp((now - s.giveUpHoldSince) / kGiveUpSec, 0.0, 1.0));
                if (s.giveUpProgress >= 1.0f) {
                    s.givenUp = true;
                    s.giveUpHoldSince = -1;
                    s.giveUpProgress = 0;
                    QD_INFO(kTag, "gave up: down until a teammate rests or saves at a checkpoint");
                    ui::Toast(ui::Tr("party.gave_up"), ui::ToastKind::Info, 8.0f);
                    net::MsgParty g;
                    g.kind = net::PartyKind::Downed;
                    g.arg = 2;   // still down, gave up
                    g.pos = ToVec(p->K2_GetActorLocation());
                    Send(std::move(g));
                }
            } else {
                s.giveUpHoldSince = -1;
                s.giveUpProgress = 0;
            }
        }
        // given up: the teammate is on the way to a checkpoint, maybe in another area; only a party with nobody
        // standing is over
        if (TeammateCanRevive(s.givenUp)) s.noReviverSince = -1;
        else if (s.noReviverSince < 0) s.noReviverSince = now;
        else if (now - s.noReviverSince > kBleedOutGraceSec) DieForReal("nobody left to revive");
        return;
    }

    // reviver side: the nearest downed teammate in reach
    s.reviveCandidate = -1;
    if (p->IsDead) {
        StopReviving();
        return;
    }
    const SDK::FVector me = p->K2_GetActorLocation();
    float best = kReviveRangeCm;
    const bool busy = GameBusy();
    static double busyLogAt = 0;
    if (busy && now - busyLogAt > 10.0)
        for (const auto& m : coop::Members())
            if (m.present && !m.isLocal && s.downed[m.slot]) {
                busyLogAt = now;
                const GameState& g = Game();
                QD_INFO(kTag, "a teammate is down but reviving is held back: ui {} dialogue {} input locked {} cutscene {} "
                              "loading {} menu {}", g.uiWhy ? g.uiWhy : "no", g.dialogue, g.inputLocked, g.cutscene, g.loading,
                        ui::IsMenuOpen());
                break;
            }
    for (const auto& m : coop::Members()) {
        if (busy) break;
        if (!m.present || m.isLocal || !s.downed[m.slot]) continue;
        net::Vec3f feet;
        float yaw = 0;
        if (!playersync::RemotePose(m.slot, feet, yaw)) continue;
        const float dx = feet.x - me.X, dy = feet.y - me.Y;
        const float d = std::sqrt(dx * dx + dy * dy);
        if (d > best || std::fabs(feet.z - me.Z) >= kReviveZRangeCm) continue;
        // the body lies on the ground: aim anywhere at it (a revive already going keeps its target)
        if (m.slot != s.reviveTarget && !LookingAt(p, feet.x, feet.y, feet.z + 25.0f, 90.0f)) continue;
        best = d;
        s.reviveCandidate = m.slot;
    }
    const bool held = s.reviveCandidate >= 0 && InteractHeld(p);
    if (!held || s.reviveCandidate != s.reviveTarget || p->Health < s.reviveHpAtStart - 0.01f) {
        if (s.reviveTarget >= 0) StopReviving();
        if (!held) return;
        s.reviveTarget = s.reviveCandidate;
        s.reviveStart = now;
        s.reviveHpAtStart = p->Health;
        SendTo(static_cast<uint8_t>(s.reviveTarget), net::PartyKind::Reviving, 0, 1);
        QD_INFO(kTag, "reviving slot {}", s.reviveTarget);
    }
    s.reviveHpAtStart = std::min(s.reviveHpAtStart, p->Health);
    s.reviveProgress = static_cast<float>(std::clamp((now - s.reviveStart) / kReviveSec, 0.0, 1.0));
    if (s.reviveProgress >= 1.0f) {
        const uint8_t t = static_cast<uint8_t>(s.reviveTarget);
        SendTo(t, net::PartyKind::Revive);
        s.downed[t] = false;   // until their own word arrives
        s.reviveTarget = -1;
        s.reviveProgress = 0;
        QD_INFO(kTag, "revived slot {}", t);
        ui::Toast(ui::TrF("party.you_revived", NameOf(t)), ui::ToastKind::Success, 3.0f);
    }
}

void TickDownedView(double now) {
    auto& s = S();
    SDK::AFS_PlayerChar_C* p = LocalPlayer();
    const double dt = g_dv.lastAt > 0 ? std::clamp(now - g_dv.lastAt, 0.0, 0.1) : 0.0;
    g_dv.lastAt = now;
    SDK::UCameraComponent* c = p ? p->FirstPersonCamera : nullptr;
    if (!c || !ue::IsValid(c)) {
        g_dv.cam = nullptr;
        g_dv.blend = 0;
        return;
    }
    const float target = s.localDowned && !p->IsDead ? 1.0f : 0.0f;
    if (g_dv.cam != c) {
        if (target == 0.0f) return;   // nothing to undo, nothing to do
        g_dv.cam = c;
        g_dv.baseLoc = c->RelativeLocation;
        g_dv.baseRot = c->RelativeRotation;
        g_dv.blend = 0;
    }
    const float speed = target > g_dv.blend ? 2.5f : 3.5f;   // fall in 0.4 s, get up a little faster
    g_dv.blend = target > g_dv.blend ? std::min(target, g_dv.blend + speed * static_cast<float>(dt))
                                     : std::max(target, g_dv.blend - speed * static_cast<float>(dt));
    const float e = g_dv.blend * g_dv.blend * (3.0f - 2.0f * g_dv.blend);
    SDK::FVector loc = g_dv.baseLoc;
    loc.Z -= 125.0f * e;
    SDK::FRotator rot = g_dv.baseRot;
    rot.Roll += 30.0f * e;
    SDK::FHitResult hit{};
    c->K2_SetRelativeLocationAndRotation(loc, rot, false, &hit, true);
    if (g_dv.blend <= 0.0f && target == 0.0f) g_dv.cam = nullptr;   // back where it was: the game owns it again
}

void AddReviveHooks(std::vector<hooks::HookId>& out) {
    out.push_back(hooks::AddPre(kFnKill, OnKillPre));
    out.push_back(hooks::AddPre(kFnPlayerDamage, OnPlayerDamagePre));
    for (const char* fn : kBlockedWhileDown)
        out.push_back(hooks::AddPre((std::string(kPlayerClass) + ":" + fn).c_str(), OnBlockedInputPre));
}

}  // namespace qd::sync::party

namespace qd::sync {

void PartyForceStandUp() {
    gamethread::Post([] {
        auto slot = coop::LocalSlot();
        if (!party::S().localDowned || !slot) return;
        QD_INFO(party::kTag, "stand up (Fix tab)");
        party::StandUp(*slot);
    });
}

bool PartyLocalDowned() { return party::S().localDowned; }
bool PartySlotDowned(uint8_t slot) { return slot < net::kMaxPlayers && party::S().downed[slot]; }

std::string PartyLabelSuffix(uint8_t slot) {
    if (slot >= net::kMaxPlayers || !party::S().downed[slot]) return {};
    return ui::Tr("party.label_down");
}

}  // namespace qd::sync
