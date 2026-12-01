// Knights' Domain: small helpers for building the game's own UMG widgets from code (the co-op page, the title
// screen's Co-op button, subtitles), and the game's menu sounds.
#pragma once
#include <string>

#include "qdcoop/core/Unreal.h"

namespace SDK {
class UObject; class UWidget; class UContentWidget; class UCommonTextBlock; class FText; struct FSlateFontInfo;
}

namespace qd::ui::umg {

// Calls the Blueprint-callable function `fn` on `obj` with its parameter struct (SDK::Params::...). Logs when the
// function is not there. (Same as ue::Call; kept so ui code reads umg::Call.)
template <class P>
bool Call(SDK::UObject* obj, const char* fn, P& params) {
    return ue::Call(obj, fn, params);
}
inline bool CallNoParams(SDK::UObject* obj, const char* fn) { return ue::CallNoParams(obj, fn); }

SDK::FText ToText(const std::string& utf8);

// Copies a font field by field (FSlateFontInfo also holds engine shared pointers that must not be copied), its size
// scaled by `scale`.
void CopyFont(SDK::FSlateFontInfo& to, const SDK::FSlateFontInfo& from, float scale = 1.0f);

// Gives `label` the look of `model` (text style, font scaled by `scale`, colour, shadow, render offset, caps). The
// caller sets justification / visibility.
void CopyTextLook(SDK::UCommonTextBlock* label, const SDK::UCommonTextBlock* model, float scale = 1.0f);

// The label of the title screen's Play Game button: the title screen binds it into the button's named slot from its
// own widget tree ("UseButtontext_2"), so it is looked up by name among the title widget's subobjects. Scans GObjects:
// call once per title widget. nullptr when not found.
SDK::UCommonTextBlock* PlayLabel(SDK::UObject* title);

// Puts `content` into `holder` (an FS_Button_C's named slot) and makes it fill the holder's width (the slot's and the
// content's horizontal alignment), so a centred label centres in the whole button like the menu's own.
void SetContentFill(SDK::UContentWidget* holder, SDK::UWidget* content);

}  // namespace qd::ui::umg

namespace qd::ui {

// The game's own menu sounds (/Game/Audio/AudioSource), played 2D as its menus do (UGameplayStatics::PlaySound2D).
// FS_Button_C already plays Click on press, so this is for the overlay's ImGui buttons and tabs.
enum class MenuSound { Click, SpecialClick, SpecialSelect };
// Thread-safe: from another thread (the overlay's render thread) it is posted to the game thread. The sound asset is
// loaded on first use and cached.
void PlayMenuSound(MenuSound sound);

}  // namespace qd::ui
