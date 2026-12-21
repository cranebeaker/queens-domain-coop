// Knights' Domain: does this build of the game still have the memory layout the mod was compiled for? See LayoutCheck.h.
//
// Include order: SDK headers FIRST (see GameQueries.cpp for why).
#include "SDK/Engine_classes.hpp"
#include "SDK/Base_LD45_GM_classes.hpp"
#include "SDK/CoreItemPickupActor_classes.hpp"
#include "SDK/Elevator_Base_classes.hpp"
#include "SDK/EnemyBase_classes.hpp"
#include "SDK/EnemySpawner_classes.hpp"
#include "SDK/QueensDomain_classes.hpp"
#include "SDK/FS_PlayerChar_classes.hpp"
#include "SDK/SavableActor_classes.hpp"
#include "SDK/WhaleKingPoisonManager_classes.hpp"
#include "SDK/CommonUI_classes.hpp"
#include "SDK/DialogueScreen_classes.hpp"
#include "SDK/EnemyData_classes.hpp"
#include "SDK/EnemyHealthBar_base_classes.hpp"
#include "SDK/FS_Button_classes.hpp"
#include "SDK/FS_GameInstance_classes.hpp"
#include "SDK/FS_ItemData_classes.hpp"
#include "SDK/FS_SaveSlot_classes.hpp"
#include "SDK/FS_SystemSave_classes.hpp"
#include "SDK/SaveMenu_classes.hpp"
#include "SDK/SaveSlotWidget_classes.hpp"
#include "SDK/TitleScreenUI_classes.hpp"
#include "SDK/WeaponScriptBase_classes.hpp"

#include "qdcoop/core/LayoutCheck.h"

#include "qdcoop/core/Core.h"
#include "qdcoop/core/Log.h"
#include "qdcoop/core/Unreal.h"
#include "qdcoop/core/Updater.h"

#include <Windows.h>

#include <cctype>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <string>
#include <thread>
#include <unordered_map>

namespace qd::core {
namespace {

constexpr const char* kTag = "layout";

struct Member {
    const char* name;
    size_t      offset;   // in the SDK headers this build was compiled with
};
struct Type {
    const char*   path;
    const Member* members;
    size_t        count;
    bool          load;   // not loaded yet at the title: load it now (the classes everything else depends on)
};

// The variables the mod reads or writes directly. Add one here when the code starts using it.
#define QD_M(type, member) Member{#member, offsetof(SDK::type, member)}
constexpr Member kABase_LD45_GM_C[] = {
    QD_M(ABase_LD45_GM_C, PauseTD),
    QD_M(ABase_LD45_GM_C, EnemyPauseTDLEnabled),
};
constexpr Member kACoreItemPickupActor_C[] = {
    QD_M(ACoreItemPickupActor_C, IsADrop),
    QD_M(ACoreItemPickupActor_C, TransientPickup),
};
constexpr Member kAElevator_Base_C[] = {
    QD_M(AElevator_Base_C, Running),
    QD_M(AElevator_Base_C, AtEnd),
    QD_M(AElevator_Base_C, ActivelyMoving),
};
constexpr Member kAEnemyBase_C[] = {
    QD_M(AEnemyBase_C, TargetPlayer),
    QD_M(AEnemyBase_C, HP),
    QD_M(AEnemyBase_C, Data),
    QD_M(AEnemyBase_C, SelectedAttackConfig),
    QD_M(AEnemyBase_C, SeenPlayerRange),
    QD_M(AEnemyBase_C, InTrapMode),
    QD_M(AEnemyBase_C, OwningSpawner),
    QD_M(AEnemyBase_C, HasPlayerlos),
    QD_M(AEnemyBase_C, TempEnemyInstance),
    QD_M(AEnemyBase_C, TookDamage),
    QD_M(AEnemyBase_C, FallbackAttackAnim),
    QD_M(AEnemyBase_C, StaggerAnim),
    QD_M(AEnemyBase_C, BestiaryInstance),
    QD_M(AEnemyBase_C, Paused),
    QD_M(AEnemyBase_C, DeathIsSuspended),
};
constexpr Member kAEnemySpawner_C[] = {
    QD_M(AEnemySpawner_C, CurrentManagedEnemy),
    QD_M(AEnemySpawner_C, PlayerDistanceDespawnCheck),
    QD_M(AEnemySpawner_C, MaxSpawnDistance),
    QD_M(AEnemySpawner_C, BehaviourMode),
    QD_M(AEnemySpawner_C, EnableBuiltInActivationTrigger),
    QD_M(AEnemySpawner_C, PlayerIsInActivationRange),
    QD_M(AEnemySpawner_C, DisableDamageTillTrapTriggered),
    QD_M(AEnemySpawner_C, SpawnOnActivate),
    QD_M(AEnemySpawner_C, InSpawnAttemptLoop),
    QD_M(AEnemySpawner_C, CapsuleHalfHeight),
    QD_M(AEnemySpawner_C, PairedBossSpawners),
};
constexpr Member kAFS_EnemyCharacterBase[] = {
    QD_M(AFS_EnemyCharacterBase, bSpawnerPreviewInstance),
    QD_M(AFS_EnemyCharacterBase, bIsParalyzed),
    QD_M(AFS_EnemyCharacterBase, bDead),
    QD_M(AFS_EnemyCharacterBase, bIsStaggered),
    QD_M(AFS_EnemyCharacterBase, bIsAIDisabled),
    QD_M(AFS_EnemyCharacterBase, bIsChasing),
    QD_M(AFS_EnemyCharacterBase, bPlayerIsSeen),
    QD_M(AFS_EnemyCharacterBase, bAggrod),
    QD_M(AFS_EnemyCharacterBase, bIsAttacking),
    QD_M(AFS_EnemyCharacterBase, CurrentStateIndex),
    QD_M(AFS_EnemyCharacterBase, CurrentSubState),
};
constexpr Member kAFS_PlayerChar_C[] = {
    QD_M(AFS_PlayerChar_C, DialogueManager),
    QD_M(AFS_PlayerChar_C, FirstPersonCamera),
    QD_M(AFS_PlayerChar_C, Health),
    QD_M(AFS_PlayerChar_C, ReadTextUI),
    QD_M(AFS_PlayerChar_C, Dashing),
    QD_M(AFS_PlayerChar_C, BaseHealth),
    QD_M(AFS_PlayerChar_C, LastAttackTime),
    QD_M(AFS_PlayerChar_C, IsDead),
    QD_M(AFS_PlayerChar_C, CurrentInHandWeapon),
    QD_M(AFS_PlayerChar_C, Damaged),
    QD_M(AFS_PlayerChar_C, CurrentGameMenu),
    QD_M(AFS_PlayerChar_C, Teleporting),
    QD_M(AFS_PlayerChar_C, DisableJump),
    QD_M(AFS_PlayerChar_C, KnockedDown),
    QD_M(AFS_PlayerChar_C, CurrentShopMenu),
    QD_M(AFS_PlayerChar_C, Running),
    QD_M(AFS_PlayerChar_C, CurrentSaveMenu),
    QD_M(AFS_PlayerChar_C, Resting),
    QD_M(AFS_PlayerChar_C, ActiveSaveTPUI),
    QD_M(AFS_PlayerChar_C, IsInGameplayModal),
    QD_M(AFS_PlayerChar_C, InIntroCutscene),
    QD_M(AFS_PlayerChar_C, QuickTeleporting),
    QD_M(AFS_PlayerChar_C, CurrentCutsceneManager),
};
constexpr Member kASavableActor_C[] = {
    QD_M(ASavableActor_C, GUIDs),
    QD_M(ASavableActor_C, MySaveData),
};
constexpr Member kAWhaleKingPoisonManager_C[] = {
    QD_M(AWhaleKingPoisonManager_C, PoisonCircles),
};
constexpr Member kUCommonButtonBase[] = {
    QD_M(UCommonButtonBase, Style),
};
constexpr Member kUCommonTextBlock[] = {
    QD_M(UCommonTextBlock, Style),
    QD_M(UCommonTextBlock, bDisplayAllCaps),
};
constexpr Member kUDialogueScreen_C[] = {
    QD_M(UDialogueScreen_C, Leave),
    QD_M(UDialogueScreen_C, DefaultFont),
};
constexpr Member kUEnemyData_C[] = {
    QD_M(UEnemyData_C, HP),
    QD_M(UEnemyData_C, Boss),
};
constexpr Member kUEnemyHealthBar_base_C[] = {
    QD_M(UEnemyHealthBar_base_C, MaxHP),
    QD_M(UEnemyHealthBar_base_C, CurrentHP),
    QD_M(UEnemyHealthBar_base_C, Enemy),
    QD_M(UEnemyHealthBar_base_C, FadedOut),
};
constexpr Member kUFS_Button_C[] = {
    QD_M(UFS_Button_C, Subcontent),
    QD_M(UFS_Button_C, SpecialSounds),
};
constexpr Member kUFS_GameInstanceBase[] = {
    QD_M(UFS_GameInstanceBase, bLoadingMap),
    QD_M(UFS_GameInstanceBase, BaseActiveSave),
};
constexpr Member kUFS_GameInstance_C[] = {
    QD_M(UFS_GameInstance_C, InCutscene),
};
constexpr Member kUFS_Item[] = {
    QD_M(UFS_Item, DataTags),
};
constexpr Member kUFS_ItemData_C[] = {
    QD_M(UFS_ItemData_C, Default_Visual_BP),
    QD_M(UFS_ItemData_C, _Fallback_Visual_BP),
    QD_M(UFS_ItemData_C, Consumable),
    QD_M(UFS_ItemData_C, ShowInKeyMenu),
    QD_M(UFS_ItemData_C, Unstackable),
    QD_M(UFS_ItemData_C, Weapon),
    QD_M(UFS_ItemData_C, Equippable),
};
constexpr Member kUFS_SaveGame[] = {
    QD_M(UFS_SaveGame, InventoryContents),
};
constexpr Member kUFS_SaveSlot_C[] = {
    QD_M(UFS_SaveSlot_C, SavableActorStates),
    QD_M(UFS_SaveSlot_C, SavableActorItems),
    QD_M(UFS_SaveSlot_C, NamedSaveData),
    QD_M(UFS_SaveSlot_C, UnlockedTeleporters),
    QD_M(UFS_SaveSlot_C, SavePointID),
    QD_M(UFS_SaveSlot_C, HasEverSaved),
    QD_M(UFS_SaveSlot_C, ItemDrops),
    QD_M(UFS_SaveSlot_C, PlayTime_Seconds),
    QD_M(UFS_SaveSlot_C, BackupIndex),
    QD_M(UFS_SaveSlot_C, LastTouchedCheckpoint),
    QD_M(UFS_SaveSlot_C, SavePointsVisited),
    QD_M(UFS_SaveSlot_C, GamePlayTime_Seconds),
};
constexpr Member kUFS_SystemSave_C[] = {
    QD_M(UFS_SystemSave_C, SelectedSaveSlot),
};
constexpr Member kUSaveMenu_C[] = {
    QD_M(USaveMenu_C, Checkpoint),
    QD_M(USaveMenu_C, Saving),
    QD_M(USaveMenu_C, Removed),
};
constexpr Member kUSaveSlotWidget_C[] = {
    QD_M(USaveSlotWidget_C, My_Save),
    QD_M(USaveSlotWidget_C, Backup),
    QD_M(USaveSlotWidget_C, BackupIndex),
};
constexpr Member kUTitleScreenUI_C[] = {
    QD_M(UTitleScreenUI_C, LoadGameButton),
    QD_M(UTitleScreenUI_C, LoadSavedGameBUtton),
    QD_M(UTitleScreenUI_C, LogoScaleBox),
    QD_M(UTitleScreenUI_C, SaveSlots),
};
constexpr Member kUWeaponScriptBase_C[] = {
    QD_M(UWeaponScriptBase_C, ItemData),
};
#undef QD_M

#define QD_T(type, path, load) Type{path, k##type, std::size(k##type), load}
constexpr Type kTypes[] = {
    QD_T(ABase_LD45_GM_C, "/Game/LD45/Blueprints/Base_LD45_GM.Base_LD45_GM_C", false),
    QD_T(ACoreItemPickupActor_C, "/Game/Blueprints/CoreItemPickupActor.CoreItemPickupActor_C", false),
    QD_T(AElevator_Base_C, "/Game/Blueprints/Elevator/Elevator_Base.Elevator_Base_C", false),
    QD_T(AEnemyBase_C, "/Game/Enemies/EnemyBase.EnemyBase_C", true),
    QD_T(AEnemySpawner_C, "/Game/Enemies/EnemySpawner.EnemySpawner_C", true),
    QD_T(AFS_EnemyCharacterBase, "/Script/QueensDomain.FS_EnemyCharacterBase", false),
    QD_T(AFS_PlayerChar_C, "/Game/Player/FS_PlayerChar.FS_PlayerChar_C", true),
    QD_T(ASavableActor_C, "/Game/Blueprints/SaveSystem/SavableActor.SavableActor_C", false),
    QD_T(AWhaleKingPoisonManager_C, "/Game/Enemies/WhaleKing/WhaleKingPoisonManager.WhaleKingPoisonManager_C", false),
    QD_T(UCommonButtonBase, "/Script/CommonUI.CommonButtonBase", false),
    QD_T(UCommonTextBlock, "/Script/CommonUI.CommonTextBlock", false),
    QD_T(UDialogueScreen_C, "/Game/UI/DialogueSystem/DialogueScreen.DialogueScreen_C", false),
    QD_T(UEnemyData_C, "/Game/Enemies/Shared/EnemyData.EnemyData_C", false),
    QD_T(UEnemyHealthBar_base_C, "/Game/UI/HUD/Widgets/EnemyHealthBar/EnemyHealthBar_base.EnemyHealthBar_base_C", false),
    QD_T(UFS_Button_C, "/Game/UI/UI_Style/FS_Button.FS_Button_C", false),
    QD_T(UFS_GameInstanceBase, "/Script/QueensDomain.FS_GameInstanceBase", false),
    QD_T(UFS_GameInstance_C, "/Game/Blueprints/FS_GameInstance.FS_GameInstance_C", false),
    QD_T(UFS_Item, "/Script/QueensDomain.FS_Item", false),
    QD_T(UFS_ItemData_C, "/Game/Blueprints/ItemSystem/FS_ItemData.FS_ItemData_C", false),
    QD_T(UFS_SaveGame, "/Script/QueensDomain.FS_SaveGame", false),
    QD_T(UFS_SaveSlot_C, "/Game/Blueprints/SaveSystem/FS_SaveSlot.FS_SaveSlot_C", true),
    QD_T(UFS_SystemSave_C, "/Game/Blueprints/SaveSystem/FS_SystemSave.FS_SystemSave_C", false),
    QD_T(USaveMenu_C, "/Game/UI/Menus/SaveMenu.SaveMenu_C", false),
    QD_T(USaveSlotWidget_C, "/Game/UI/Menus/SaveMenu/SaveSlotWidget.SaveSlotWidget_C", false),
    QD_T(UTitleScreenUI_C, "/Game/UI/Title/TitleScreenUI.TitleScreenUI_C", false),
    QD_T(UWeaponScriptBase_C, "/Game/Items/Weapons/WeaponScriptBase.WeaponScriptBase_C", false),
};
#undef QD_T

// A variable's name as the SDK headers spell it: only what follows the last '/' ("Drop BP / Fallback Visual BP" is
// _Fallback_Visual_BP there), and '_' for spaces and the like ("My Save" is My_Save).
std::string Plain(std::string s) {
    if (const size_t slash = s.rfind('/'); slash != std::string::npos) s.erase(0, slash + 1);
    for (char& c : s)
        if (!std::isalnum(static_cast<unsigned char>(c))) c = '_';
    return s;
}

}  // namespace

bool LayoutMatches() {
    int checked = 0, wrong = 0, absent = 0;
    for (const Type& t : kTypes) {
        SDK::UClass* cls = ue::FindClass(t.path);
        if (!cls && t.load && ue::LoadObject(t.path)) cls = ue::FindClass(t.path);
        if (!cls) {   // cannot be compared, which is not a mismatch
            ++absent;
            if (t.load) QD_WARN(kTag, "{} could not be loaded, its layout is not checked", t.path);
            continue;
        }
        // the class's own variables only: inherited ones are listed under the class that declares them
        std::unordered_map<std::string, int32_t> live;
        for (SDK::FField* f = cls->ChildProperties; f; f = f->Next)
            live.emplace(Plain(ue::ToString(f->Name)), static_cast<SDK::FProperty*>(f)->Offset);
        for (size_t i = 0; i < t.count; ++i) {
            const Member& m = t.members[i];
            ++checked;
            const auto it = live.find(m.name);
            if (it != live.end() && it->second == static_cast<int32_t>(m.offset)) continue;
            ++wrong;
            if (it == live.end()) QD_ERROR(kTag, "{}: {} is gone (mod built for 0x{:X})", t.path, m.name, m.offset);
            else QD_ERROR(kTag, "{}: {} is at 0x{:X}, mod built for 0x{:X}", t.path, m.name, it->second, m.offset);
        }
    }
    QD_INFO(kTag, "{} variables checked, {} wrong, {} classes not loaded yet", checked, wrong, absent);
    return wrong == 0;
}

void ReportLayoutMismatch() {
    QD_ERROR(kTag, "game build {} does not match this version of the mod: co-op stays off", GameBuild());
    std::thread([] {
        updater::Start();
        for (int i = 0; i < 100; ++i) {   // up to 10 s for the version check
            const auto st = updater::Get().state;
            if (st != updater::State::Idle && st != updater::State::Checking) break;
            Sleep(100);
        }
        constexpr UINT kTop = MB_TOPMOST | MB_SETFOREGROUND;
        constexpr const wchar_t* kTitle = L"Queen's Domain Co-op";
        if (updater::Get().state != updater::State::Available) {
            MessageBoxW(nullptr,
                        L"Queen's Domain was updated and this version of the co-op mod does not fit it.\n\n"
                        L"Co-op is off, so nothing can crash or go wrong with your saves. You can play on your own as usual.\n\n"
                        L"A new version of the mod is needed. Start the game again later to check for it.",
                        kTitle, MB_OK | MB_ICONWARNING | kTop);
            return;
        }
        const int yes = MessageBoxW(nullptr,
                                    L"Queen's Domain was updated and this version of the co-op mod does not fit it.\n\n"
                                    L"Co-op is off for now. A new version of the mod is out. Download it now?",
                                    kTitle, MB_YESNO | MB_ICONWARNING | kTop);
        if (yes != IDYES) return;
        updater::BeginUpdate();
        for (int i = 0; i < 1200; ++i) {   // up to 2 minutes
            const auto st = updater::Get().state;
            if (st == updater::State::Installed || st == updater::State::Failed) break;
            Sleep(100);
        }
        const bool ok = updater::Get().state == updater::State::Installed;
        MessageBoxW(nullptr,
                    ok ? L"The co-op mod is updated. Restart the game to use it."
                       : L"The download did not finish. Get the new version from the mod's GitHub page.",
                    kTitle, MB_OK | (ok ? MB_ICONINFORMATION : MB_ICONWARNING) | kTop);
    }).detach();
}

}  // namespace qd::core
