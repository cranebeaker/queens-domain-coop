// Knights' Domain: UMG helpers (see Umg.h).
// Include order: SDK headers FIRST (see GameQueries.cpp for why).
#include "SDK/Engine_classes.hpp"
#include "SDK/Engine_parameters.hpp"
#include "SDK/SlateCore_structs.hpp"
#include "SDK/UMG_classes.hpp"
#include "SDK/UMG_parameters.hpp"
#include "SDK/CommonUI_classes.hpp"
#include "SDK/CommonUI_parameters.hpp"

#include "qdcoop/ui/Umg.h"

#include "qdcoop/core/Core.h"
#include "qdcoop/core/Log.h"
#include "qdcoop/core/Util.h"

#include <cmath>
#include <iterator>

namespace qd::ui::umg {

SDK::FText ToText(const std::string& utf8) {
    const std::wstring w = util::Utf8ToWide(utf8);
    return SDK::UKismetTextLibrary::Conv_StringToText(SDK::FString(w.c_str()));
}

void CopyFont(SDK::FSlateFontInfo& f, const SDK::FSlateFontInfo& m, float scale) {
    f.FontObject = m.FontObject;
    f.FontMaterial = m.FontMaterial;
    f.OutlineSettings.OutlineSize = m.OutlineSettings.OutlineSize;
    f.OutlineSettings.bSeparateFillAlpha = m.OutlineSettings.bSeparateFillAlpha;
    f.OutlineSettings.bApplyOutlineToDropShadows = m.OutlineSettings.bApplyOutlineToDropShadows;
    f.OutlineSettings.OutlineMaterial = m.OutlineSettings.OutlineMaterial;
    f.OutlineSettings.OutlineColor = m.OutlineSettings.OutlineColor;
    f.TypefaceFontName = m.TypefaceFontName;
    f.Size = static_cast<int32_t>(std::lround(m.Size * scale));
    f.LetterSpacing = m.LetterSpacing;
    f.PixelateConfig = m.PixelateConfig;
}

void CopyTextLook(SDK::UCommonTextBlock* label, const SDK::UCommonTextBlock* m, float scale) {
    if (!label || !m) return;
    label->Style = m->Style;   // DefaultTextStyle_C: the menu's pixel font rendering comes from the style
    SDK::Params::CommonTextBlock_SetStyle st{};
    st.InStyle = m->Style;
    Call(label, "SetStyle", st);
    label->RenderTransform = m->RenderTransform;   // the menu's labels sit 3 px lower
    label->RenderTransformPivot = m->RenderTransformPivot;
    label->bDisplayAllCaps = m->bDisplayAllCaps;
    // field by field: FSlateFontInfo and FSlateColor also hold engine shared pointers that must not be copied
    CopyFont(label->Font, m->Font, scale);
    label->ColorAndOpacity.SpecifiedColor = m->ColorAndOpacity.SpecifiedColor;
    label->ColorAndOpacity.ColorUseRule = m->ColorAndOpacity.ColorUseRule;
    label->ShadowOffset = m->ShadowOffset;
    label->ShadowColorAndOpacity = m->ShadowColorAndOpacity;
}

SDK::UCommonTextBlock* PlayLabel(SDK::UObject* title) {
    if (!title) return nullptr;
    SDK::UClass* cls = SDK::UCommonTextBlock::StaticClass();
    auto& objs = SDK::UObject::GObjects;
    for (int i = 0; i < objs->Num(); ++i) {
        SDK::UObject* o = objs->GetByIndex(i);
        if (!o || o->IsDefaultObject() || !o->IsA(cls) || ue::Name(o) != "UseButtontext_2") continue;
        for (SDK::UObject* out = o->Outer; out; out = out->Outer)
            if (out == title) return static_cast<SDK::UCommonTextBlock*>(o);
    }
    return nullptr;
}

void SetContentFill(SDK::UContentWidget* holder, SDK::UWidget* content) {
    if (!holder || !content) return;
    SDK::Params::ContentWidget_SetContent sc{};
    sc.Content = content;
    Call(holder, "SetContent", sc);
    // The named slot's own slot (in the button) and the content's new slot. They are different slot classes, so the
    // setter is looked up by name on each.
    struct { SDK::EHorizontalAlignment a; } fill{SDK::EHorizontalAlignment::HAlign_Fill};
    for (SDK::UObject* slot : {static_cast<SDK::UObject*>(holder->Slot), static_cast<SDK::UObject*>(sc.ReturnValue)})
        if (slot)
            if (SDK::UFunction* f = ue::FindFunction(slot, "SetHorizontalAlignment")) ue::CallFunction(slot, f, &fill);
}

}  // namespace qd::ui::umg

namespace qd::ui {

void PlayMenuSound(MenuSound sound) {
    if (!core::IsInGameThread()) {
        gamethread::Post([sound] { PlayMenuSound(sound); });
        return;
    }
    static constexpr const char* kPaths[] = {
        "/Game/Audio/AudioSource/MenuClick.MenuClick",
        "/Game/Audio/AudioSource/Special_MenuClick.Special_MenuClick",
        "/Game/Audio/AudioSource/Special_MenuSelect.Special_MenuSelect",
    };
    struct Cached { SDK::USoundBase* sound = nullptr; bool failed = false; };
    static Cached cache[std::size(kPaths)];
    const auto i = static_cast<size_t>(sound);
    if (i >= std::size(kPaths)) return;
    Cached& c = cache[i];
    if (!c.sound || !ue::IsValid(c.sound)) {
        c.sound = nullptr;
        if (c.failed) return;   // not in this build: do not hitch on a load every click
        SDK::UObject* o = ue::LoadObject(kPaths[i]);
        if (!o || !o->IsA(SDK::USoundBase::StaticClass())) {
            c.failed = true;
            QD_WARN("umg", "menu sound {} not found; overlay buttons stay silent", kPaths[i]);
            return;
        }
        c.sound = static_cast<SDK::USoundBase*>(o);
    }
    SDK::UWorld* world = ue::World();
    if (!world) return;
    SDK::UGameplayStatics::PlaySound2D(world, c.sound, 1.0f, 1.0f, 0.0f, nullptr, nullptr, true);
}

}  // namespace qd::ui
