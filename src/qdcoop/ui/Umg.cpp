// Knights' Domain: UMG helpers (see Umg.h).
// Include order: SDK headers FIRST (see GameQueries.cpp for why).
#include "SDK/Engine_classes.hpp"
#include "SDK/Engine_parameters.hpp"
#include "SDK/SlateCore_structs.hpp"

#include "qdcoop/ui/Umg.h"

#include "qdcoop/core/Util.h"

#include <cmath>

namespace qd::ui::umg {

bool CallNoParams(SDK::UObject* obj, const char* fn) {
    SDK::UFunction* f = obj ? ue::FindFunction(obj, fn) : nullptr;
    if (!f) return false;
    ue::CallFunction(obj, f, nullptr);
    return true;
}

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

}  // namespace qd::ui::umg
