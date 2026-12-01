// Knights' Domain: a "Co-op" entry in the title screen's own menu, under Play Game. It is the game's own button
// widget (FS_Button_C, same font, sounds and controller navigation) with a text block styled like its neighbours;
// pressing it opens the co-op window (the same one as F5). Game thread only.
//
// The title menu is TitleScreenUI_C's VerticalBox_4: Play Game, Options, Credits, Quit. UE 4.27 has no runtime
// InsertChildAt, so the buttons below Play Game are taken out and added back after ours, with their slot settings.
//
// Include order: SDK headers FIRST (see GameQueries.cpp for why).
#include "SDK/Engine_classes.hpp"
#include "SDK/Engine_parameters.hpp"
#include "SDK/UMG_classes.hpp"
#include "SDK/UMG_parameters.hpp"
#include "SDK/CommonUI_classes.hpp"
#include "SDK/CommonUI_parameters.hpp"
#include "SDK/TitleScreenUI_classes.hpp"
#include "SDK/FS_Button_classes.hpp"

#include "qdcoop/ui/TitleButton.h"

#include "qdcoop/core/Core.h"
#include "qdcoop/core/Hooks.h"
#include "qdcoop/core/Log.h"
#include "qdcoop/core/Unreal.h"
#include "qdcoop/sync/GameQueries.h"
#include "qdcoop/ui/CoopPage.h"
#include "qdcoop/ui/I18n.h"
#include "qdcoop/ui/Umg.h"

#include <string>
#include <vector>

namespace qd::ui {
namespace {

constexpr const char* kTag = "titlebutton";
constexpr const char* kButtonClass = "/Game/UI/UI_Style/FS_Button.FS_Button_C";
constexpr const char* kButtonClicked = "/Game/UI/UI_Style/FS_Button.FS_Button_C:BP_OnClicked";
constexpr float kCheckSec = 0.5f;

struct State {
    bool inited = false;
    gamethread::TickerId ticker = 0;
    float checkIn = 0;
    SDK::UObject* title = nullptr;      // the title widget our button was added to
    SDK::UObject* button = nullptr;     // our button
    bool failedFor = false;             // gave up on this title widget (logged once)
};
State& S() {
    static State s;
    return s;
}

using umg::Call;

// A text block for the button's label, styled like the label of Play Game.
SDK::UCommonTextBlock* MakeLabel(SDK::UCommonTextBlock* model, SDK::UObject* outer) {
    SDK::UObject* o = SDK::UGameplayStatics::SpawnObject(SDK::UCommonTextBlock::StaticClass(), outer);
    if (!o) return nullptr;
    auto* label = static_cast<SDK::UCommonTextBlock*>(o);
    if (model) {
        umg::CopyTextLook(label, model);
        label->Visibility = model->Visibility;
    }
    SDK::Params::TextBlock_SetText tx{};
    tx.InText = umg::ToText(Tr("tab.coop"));   // UTF-8 -> UTF-16 (the zh / ja label is not ASCII)
    Call(label, "SetText", tx);
    return label;
}

bool AddButton(SDK::UObject* titleObj) {
    auto* title = static_cast<SDK::UTitleScreenUI_C*>(titleObj);
    SDK::UFS_Button_C* play = title->LoadGameButton;
    if (!play || !play->Slot || !play->Slot->Parent) return false;
    SDK::UPanelWidget* box = play->Slot->Parent;
    if (!box->IsA(SDK::UVerticalBox::StaticClass())) return false;

    // our button, owned by the same player as the title screen
    SDK::UClass* cls = ue::FindClass(kButtonClass);
    if (!cls) return false;
    SDK::Params::WidgetBlueprintLibrary_Create cr{};
    cr.WorldContextObject = titleObj;
    cr.WidgetType = cls;
    cr.OwningPlayer = ue::LocalController();
    if (!Call(SDK::UWidgetBlueprintLibrary::GetDefaultObj(), "Create", cr) || !cr.ReturnValue) return false;
    auto* button = static_cast<SDK::UFS_Button_C*>(cr.ReturnValue);
    button->SpecialSounds = play->SpecialSounds;
    button->Style = play->Style;
    SDK::UCommonTextBlock* model = umg::PlayLabel(titleObj);
    if (!model) QD_WARN(kTag, "Play Game's label not found; the co-op label keeps the default text style");
    if (SDK::UCommonTextBlock* label = MakeLabel(model, button->WidgetTree ? static_cast<SDK::UObject*>(button->WidgetTree)
                                                                           : static_cast<SDK::UObject*>(button))) {
        // centre the label like the menu's own: the named slot fills the button's width and the text centres in it
        label->Justification = SDK::ETextJustify::Center;
        umg::SetContentFill(button->Subcontent, label);
    }

    // take out everything below Play Game, add ours, put them back (same padding, size and alignment)
    struct Kept { SDK::UWidget* w; SDK::FSlateChildSize size; SDK::FMargin pad; SDK::EHorizontalAlignment h; SDK::EVerticalAlignment v; };
    std::vector<Kept> below;
    bool after = false;
    SDK::UVerticalBoxSlot* playSlot = static_cast<SDK::UVerticalBoxSlot*>(play->Slot);
    for (int i = 0; i < box->Slots.Num(); ++i) {
        SDK::UPanelSlot* sl = box->Slots[i];
        if (!sl || !sl->Content) continue;
        if (after) {
            auto* vs = static_cast<SDK::UVerticalBoxSlot*>(sl);
            below.push_back({sl->Content, vs->Size, vs->Padding, vs->HorizontalAlignment, vs->VerticalAlignment});
        }
        if (sl->Content == play) after = true;
    }
    for (const Kept& k : below) {
        SDK::Params::PanelWidget_RemoveChild rm{};
        rm.Content = k.w;
        Call(box, "RemoveChild", rm);
    }
    auto add = [&](SDK::UWidget* w, const SDK::FSlateChildSize& size, const SDK::FMargin& pad, SDK::EHorizontalAlignment h,
                   SDK::EVerticalAlignment v) {
        SDK::Params::VerticalBox_AddChildToVerticalBox ad{};
        ad.Content = w;
        if (!Call(box, "AddChildToVerticalBox", ad) || !ad.ReturnValue) return;
        SDK::Params::VerticalBoxSlot_SetSize ss{};
        ss.InSize = size;
        Call(ad.ReturnValue, "SetSize", ss);
        SDK::Params::VerticalBoxSlot_SetPadding sp{};
        sp.InPadding = pad;
        Call(ad.ReturnValue, "SetPadding", sp);
        SDK::Params::VerticalBoxSlot_SetHorizontalAlignment sh{};
        sh.InHorizontalAlignment = h;
        Call(ad.ReturnValue, "SetHorizontalAlignment", sh);
        SDK::Params::VerticalBoxSlot_SetVerticalAlignment sv{};
        sv.InVerticalAlignment = v;
        Call(ad.ReturnValue, "SetVerticalAlignment", sv);
    };
    add(button, playSlot->Size, playSlot->Padding, playSlot->HorizontalAlignment, playSlot->VerticalAlignment);
    for (const Kept& k : below) add(k.w, k.size, k.pad, k.h, k.v);

    auto& s = S();
    s.title = titleObj;
    s.button = button;
    QD_INFO(kTag, "co-op button added to the title menu ({} buttons moved below it)", below.size());
    return true;
}

void Tick(float dt) {
    auto& s = S();
    s.checkIn -= dt;
    if (s.checkIn > 0) return;
    s.checkIn = kCheckSec;
    // Cached by GameQueries, and nullptr at once while a player character exists: no GObjects scan during play.
    // Only returns the menu once Play Game exists (the menu is built after the intro).
    SDK::UTitleScreenUI_C* title = sync::TitleScreen();
    if (!title) {
        if (ue::LocalCharacter()) {   // in game: the next title screen is a new widget
            s.title = s.button = nullptr;
            s.failedFor = false;
        }
        return;
    }
    if (title == s.title && ue::IsValid(s.button)) return;
    if (s.failedFor) return;
    if (!AddButton(title)) {
        s.failedFor = true;
        QD_WARN(kTag, "could not add the co-op button to the title menu; F5 still opens the co-op window");
    }
}

}  // namespace

void TitleButtonInit() {
    auto& s = S();
    if (s.inited) return;
    s.inited = true;
    hooks::AddPost(kButtonClicked, [](hooks::CallInfo& ci) {
        auto& st = S();
        if (st.button && ci.object == st.button) {
            CoopPageOpen(st.title);
            QD_INFO(kTag, "co-op page opened from the title menu");
        }
    });
    s.ticker = gamethread::AddTicker("titlebutton", [](float dt) { Tick(dt); });
    CoopPageInit();
    QD_INFO(kTag, "initialized");
}

}  // namespace qd::ui
