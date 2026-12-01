// Knights' Domain: small helpers for building the game's own UMG widgets from code (the co-op page, subtitles).
#pragma once
#include <string>

#include "qdcoop/core/Log.h"
#include "qdcoop/core/Unreal.h"

namespace SDK { class UObject; class FText; struct FSlateFontInfo; }

namespace qd::ui::umg {

// Calls the Blueprint-callable function `fn` on `obj` with its parameter struct (SDK::Params::...). Logs when the
// function is not there.
template <class P>
bool Call(SDK::UObject* obj, const char* fn, P& params) {
    SDK::UFunction* f = obj ? ue::FindFunction(obj, fn) : nullptr;
    if (!f) {
        QD_WARN("umg", "{} not found on {}", fn, obj ? ue::ClassName(obj) : std::string("null"));
        return false;
    }
    ue::CallFunction(obj, f, &params);
    return true;
}
bool CallNoParams(SDK::UObject* obj, const char* fn);

SDK::FText ToText(const std::string& utf8);

// Copies a font field by field (FSlateFontInfo also holds engine shared pointers that must not be copied), its size
// scaled by `scale`.
void CopyFont(SDK::FSlateFontInfo& to, const SDK::FSlateFontInfo& from, float scale = 1.0f);

}  // namespace qd::ui::umg
