// QD Coop — game-state queries.
// Include order: SDK headers FIRST, then qdcoop headers. core/Unreal.h forward-declares `struct FName` while the SDK
// defines `class FName`; MSVC mangles with the first-seen class-key, so the SDK must be seen first to match the
// SDK *_functions.cpp translation units.
#include "SDK/Engine_classes.hpp"
#include "SDK/FS_GameInstance_parameters.hpp"
#include "SDK/QueensDomain_classes.hpp"
#include "SDK/FS_PlayerChar_classes.hpp"
#include "SDK/FS_SaveSlot_classes.hpp"
#include "SDK/SaveFunctions_parameters.hpp"
#include "SDK/TitleScreenUI_classes.hpp"
#include "SDK/FS_Button_classes.hpp"

#include "qdcoop/sync/GameQueries.h"

#include "qdcoop/core/Log.h"
#include "qdcoop/core/Unreal.h"
#include "qdcoop/core/Util.h"

namespace qd::sync {

int QueryActiveSaveSlot() {
    SDK::UWorld* world = ue::World();
    if (!world) return -1;
    SDK::UGameInstance* gi = world->OwningGameInstance;
    if (!gi || !ue::IsValid(gi)) return -1;

    // FS_GameInstance_C is a Blueprint class; resolve the function by name so we never need FS_GameInstance_functions.cpp.
    static SDK::UClass*    s_cachedClass = nullptr;
    static SDK::UFunction* s_fn = nullptr;
    if (gi->Class != s_cachedClass) {
        s_cachedClass = gi->Class;
        s_fn = ue::FindFunction(gi, "GetActiveSaveSlotIndex");
        if (!s_fn) QD_DEBUG("sync", "GetActiveSaveSlotIndex not found on {}", ue::ClassName(gi));
    }
    if (!s_fn) return -1;

    SDK::Params::FS_GameInstance_C_GetActiveSaveSlotIndex parms{};
    ue::CallFunction(gi, s_fn, &parms);
    return parms.ReturnValue;
}

namespace {
constexpr const char* kPlayerClass = "/Game/Player/FS_PlayerChar.FS_PlayerChar_C";
constexpr const char* kSaveFunctionsClass = "/Game/Blueprints/SaveSystem/SaveFunctions.SaveFunctions_C";
constexpr const char* kTitleClass = "/Game/UI/Title/TitleScreenUI.TitleScreenUI_C";
}  // namespace

bool IsFsPlayer(const SDK::UObject* o) {
    static SDK::UClass* cls = nullptr;
    if (!ue::IsValid(cls)) cls = ue::FindClass(kPlayerClass);
    return o && cls && o->IsA(cls);
}

SDK::AFS_PlayerChar_C* LocalPlayer() {
    SDK::ACharacter* ch = ue::LocalCharacter();
    return ch && ue::IsValid(ch) && IsFsPlayer(ch) ? static_cast<SDK::AFS_PlayerChar_C*>(ch) : nullptr;
}

SDK::UFS_SaveSlot_C* ActiveSave() {
    SDK::UWorld* w = ue::World();
    if (!w || !ue::IsValid(w->OwningGameInstance)) return nullptr;
    SDK::UGameInstance* gi = w->OwningGameInstance;
    if (!gi->IsA(SDK::UFS_GameInstanceBase::StaticClass())) return nullptr;
    auto* base = static_cast<SDK::UFS_GameInstanceBase*>(gi);
    if (base->bLoadingMap) return nullptr;
    SDK::UFS_SaveGame* save = base->BaseActiveSave;
    SDK::UClass* slotCls = SDK::UFS_SaveSlot_C::StaticClass();
    if (!save || !ue::IsValid(save) || !slotCls || !save->IsA(slotCls)) return nullptr;
    return static_cast<SDK::UFS_SaveSlot_C*>(save);
}

SDK::UObject* SaveFunctions() {
    SDK::UClass* c = ue::FindClass(kSaveFunctionsClass);
    return c ? c->ClassDefaultObject : nullptr;
}

bool SaveGameToDisk(SDK::UObject* worldContext) {
    SDK::UObject* cdo = SaveFunctions();
    if (!cdo || !worldContext) return false;
    SDK::Params::SaveFunctions_C_SaveGameToDisk p{};
    p.__WorldContext = worldContext;
    return ue::Call(cdo, "SaveGameToDisk", p);
}

SDK::UTitleScreenUI_C* TitleScreen() {
    static SDK::UTitleScreenUI_C* cached = nullptr;
    if (ue::LocalCharacter()) {
        cached = nullptr;
        return nullptr;
    }
    // no menu yet (the intro, a map loading): every object is scanned, so at most four times a second
    static double nextScan = 0;
    if (cached && !ue::IsValid(cached)) cached = nullptr;
    if (!cached && util::NowSec() >= nextScan) {
        nextScan = util::NowSec() + 0.25;
        static SDK::UClass* cls = nullptr;
        if (!ue::IsValid(cls)) cls = ue::FindClass(kTitleClass);
        if (!cls) return nullptr;
        auto& objs = SDK::UObject::GObjects;
        for (int i = 0; i < objs->Num() && !cached; ++i) {
            SDK::UObject* o = objs->GetByIndex(i);
            if (!o || o->IsDefaultObject() || !o->IsA(cls) || !ue::IsValid(o)) continue;
            auto* t = static_cast<SDK::UTitleScreenUI_C*>(o);
            if (t->LoadGameButton && ue::IsValid(t->LoadGameButton)) cached = t;
        }
    }
    // the menu is built after the intro: until Play Game exists there is nothing to hold
    if (cached && cached->LoadGameButton && ue::IsValid(cached->LoadGameButton)) return cached;
    return nullptr;
}

std::string ShortAssetName(std::string_view path) {
    const size_t cut = path.find_last_of("./");
    return std::string(cut == std::string_view::npos ? path : path.substr(cut + 1));
}

}  // namespace qd::sync
