// Knights' Domain: subtitle lines at the bottom centre (see Subtitles.h).
//
// A screen layer of its own (a user widget on the viewport whose root canvas is the window, as the co-op page does),
// holding a column anchored at the bottom centre. Each line is a row of two text blocks, the name in gold and the text,
// in the font of the game's dialogue screen (DialogueScreen_C's DefaultFont, what the characters speak in) with a soft
// shadow and no box, as subtitles. The rows are rebuilt only when the text changes; fading only sets their opacity.
//
// Include order: SDK headers FIRST (see GameQueries.cpp for why).
#include "SDK/Engine_classes.hpp"
#include "SDK/Engine_parameters.hpp"
#include "SDK/UMG_classes.hpp"
#include "SDK/UMG_parameters.hpp"
#include "SDK/SlateCore_structs.hpp"
#include "SDK/DialogueScreen_classes.hpp"

#include "qdcoop/ui/Subtitles.h"

#include "qdcoop/core/Log.h"
#include "qdcoop/core/Unreal.h"
#include "qdcoop/ui/Umg.h"

#include <cmath>
#include <format>

namespace qd::ui {
namespace {

using umg::Call;

constexpr const char* kTag = "subtitles";
constexpr float kFontScale = 0.8f;     // the dialogue font is sized for one line at a time; chat shows a few
constexpr float kBottomGap = 110.0f;   // above the bottom edge (slate units), clear of the health and item HUD
constexpr float kWrapAt = 900.0f;      // a long line wraps at this width (slate units)
constexpr int kLayerZ = 1;             // over the HUD; menus and dialogue never share the screen with it (hidden then)

struct Row {
    SDK::UWidget* row = nullptr;
    std::string who, text;
    bool dim = false;
    float alpha = -1.0f;
};

struct State {
    SDK::UUserWidget* layer = nullptr;
    SDK::UVerticalBox* column = nullptr;
    std::vector<Row> rows;
    bool fontLogged = false, noFontLogged = false;
};
State& S() {
    static State s;
    return s;
}

const SDK::FSlateFontInfo* DialogueFont() {
    SDK::UClass* cls = SDK::UDialogueScreen_C::StaticClass();
    auto* cdo = cls ? static_cast<SDK::UDialogueScreen_C*>(cls->ClassDefaultObject) : nullptr;
    if (!cdo || !ue::IsValid(cdo) || !cdo->DefaultFont.FontObject) return nullptr;
    return &cdo->DefaultFont;
}

void SetOpacity(SDK::UWidget* w, float a) {
    SDK::Params::Widget_SetRenderOpacity p{};
    p.InOpacity = a;
    Call(w, "SetRenderOpacity", p);
}

// tinted: the font's own material draws in greys only (it keeps one channel of the colour), so a coloured text
// (the gold names) goes without it
SDK::UTextBlock* NewText(SDK::UObject* outer, const SDK::FSlateFontInfo& font, const std::string& text,
                         const SDK::FLinearColor& color, bool tinted = false) {
    auto* t = static_cast<SDK::UTextBlock*>(SDK::UGameplayStatics::SpawnObject(SDK::UTextBlock::StaticClass(), outer));
    if (!t) return nullptr;
    umg::CopyFont(t->Font, font, kFontScale);
    if (tinted) t->Font.FontMaterial = nullptr;
    t->ColorAndOpacity.SpecifiedColor = color;
    t->ColorAndOpacity.ColorUseRule = SDK::ESlateColorStylingMode::UseColor_Specified;
    t->ShadowOffset = SDK::FVector2D{1.5f, 1.5f};
    t->ShadowColorAndOpacity = SDK::FLinearColor{0.0f, 0.0f, 0.0f, 0.85f};
    t->WrapTextAt = kWrapAt;
    SDK::Params::TextBlock_SetText tx{};
    tx.InText = umg::ToText(text);
    Call(t, "SetText", tx);
    return t;
}

bool EnsureLayer() {
    auto& s = S();
    if (s.layer && ue::IsValid(s.layer) && s.column && ue::IsValid(s.column)) {
        SDK::Params::UserWidget_IsInViewport iv{};
        if (Call(s.layer, "IsInViewport", iv) && iv.ReturnValue) return true;
    }
    // a new world (level load) took the old layer down with it
    s.layer = nullptr;
    s.column = nullptr;
    s.rows.clear();
    SDK::APlayerController* pc = ue::LocalController();
    if (!pc || !ue::IsValid(pc)) return false;
    SDK::Params::WidgetBlueprintLibrary_Create cr{};
    cr.WorldContextObject = pc;
    cr.WidgetType = SDK::UUserWidget::StaticClass();
    cr.OwningPlayer = pc;
    if (!Call(SDK::UWidgetBlueprintLibrary::GetDefaultObj(), "Create", cr) || !cr.ReturnValue) return false;
    SDK::UUserWidget* layer = cr.ReturnValue;
    if (!layer->WidgetTree)
        layer->WidgetTree = static_cast<SDK::UWidgetTree*>(SDK::UGameplayStatics::SpawnObject(SDK::UWidgetTree::StaticClass(), layer));
    if (!layer->WidgetTree) return false;
    auto* canvas = static_cast<SDK::UCanvasPanel*>(SDK::UGameplayStatics::SpawnObject(SDK::UCanvasPanel::StaticClass(), layer->WidgetTree));
    auto* column = static_cast<SDK::UVerticalBox*>(SDK::UGameplayStatics::SpawnObject(SDK::UVerticalBox::StaticClass(), layer->WidgetTree));
    if (!canvas || !column) return false;
    layer->WidgetTree->RootWidget = canvas;
    SDK::Params::CanvasPanel_AddChildToCanvas ac{};
    ac.Content = column;
    if (!Call(canvas, "AddChildToCanvas", ac) || !ac.ReturnValue) return false;
    SDK::Params::CanvasPanelSlot_SetAnchors an{};
    an.InAnchors.Minimum = SDK::FVector2D{0.5f, 1.0f};
    an.InAnchors.Maximum = SDK::FVector2D{0.5f, 1.0f};
    Call(ac.ReturnValue, "SetAnchors", an);
    SDK::Params::CanvasPanelSlot_SetAlignment al{};
    al.InAlignment = SDK::FVector2D{0.5f, 1.0f};   // grows upwards from the bottom centre
    Call(ac.ReturnValue, "SetAlignment", al);
    SDK::Params::CanvasPanelSlot_SetPosition po{};
    po.InPosition = SDK::FVector2D{0.0f, -kBottomGap};
    Call(ac.ReturnValue, "SetPosition", po);
    SDK::Params::CanvasPanelSlot_SetAutoSize as{};
    as.InbAutoSize = true;
    Call(ac.ReturnValue, "SetAutoSize", as);
    SDK::Params::Widget_SetVisibility hv{};
    hv.InVisibility = SDK::ESlateVisibility::HitTestInvisible;   // never takes the mouse
    Call(layer, "SetVisibility", hv);
    SDK::Params::UserWidget_AddToViewport av{};
    av.ZOrder = kLayerZ;
    Call(layer, "AddToViewport", av);
    s.layer = layer;
    s.column = column;
    QD_INFO(kTag, "layer on the screen");
    return true;
}

SDK::UWidget* NewRow(const SDK::FSlateFontInfo& font, const SubtitleLine& l) {
    auto& s = S();
    SDK::UObject* tree = s.layer->WidgetTree;
    auto* row = static_cast<SDK::UHorizontalBox*>(SDK::UGameplayStatics::SpawnObject(SDK::UHorizontalBox::StaticClass(), tree));
    if (!row) return nullptr;
    const float dim = l.dim ? 0.45f : 1.0f;   // linear: about 70 % as bright
    auto add = [&](SDK::UWidget* w) {
        if (!w) return;
        SDK::Params::HorizontalBox_AddChildToHorizontalBox ad{};
        ad.Content = w;
        if (!Call(row, "AddChildToHorizontalBox", ad) || !ad.ReturnValue) return;
        SDK::Params::HorizontalBoxSlot_SetVerticalAlignment va{};
        va.InVerticalAlignment = SDK::EVerticalAlignment::VAlign_Top;
        Call(ad.ReturnValue, "SetVerticalAlignment", va);
    };
    if (!l.who.empty()) add(NewText(tree, font, l.who + ": ", SDK::FLinearColor{0.69f * dim, 0.42f * dim, 0.085f * dim, 1.0f}, true));
    add(NewText(tree, font, l.text, SDK::FLinearColor{0.87f * dim, 0.80f * dim, 0.71f * dim, 1.0f}));
    SDK::Params::VerticalBox_AddChildToVerticalBox vb{};
    vb.Content = row;
    if (!Call(s.column, "AddChildToVerticalBox", vb) || !vb.ReturnValue) return nullptr;
    SDK::Params::VerticalBoxSlot_SetHorizontalAlignment ha{};
    ha.InHorizontalAlignment = SDK::EHorizontalAlignment::HAlign_Center;
    Call(vb.ReturnValue, "SetHorizontalAlignment", ha);
    SDK::Params::VerticalBoxSlot_SetPadding pd{};
    pd.InPadding = SDK::FMargin{0.0f, 2.0f, 0.0f, 2.0f};
    Call(vb.ReturnValue, "SetPadding", pd);
    return row;
}

}  // namespace

bool ShowSubtitles(const std::vector<SubtitleLine>& lines) {
    auto& s = S();
    const SDK::FSlateFontInfo* font = DialogueFont();
    if (!font) {
        if (!s.noFontLogged) QD_INFO(kTag, "the game's dialogue font is not loaded: subtitles drawn by the overlay");
        s.noFontLogged = true;
        return false;
    }
    if (!s.fontLogged) {
        QD_INFO(kTag, "dialogue font {} size {} material {}", ue::Name(font->FontObject), font->Size,
                font->FontMaterial ? ue::Name(font->FontMaterial) : std::string("none"));
        s.fontLogged = true;
    }
    if (lines.empty() && s.rows.empty()) return true;   // nothing shown, nothing to show: no layer needed yet
    if (!EnsureLayer()) return false;
    bool same = lines.size() == s.rows.size();
    for (size_t i = 0; same && i < lines.size(); ++i)
        same = lines[i].who == s.rows[i].who && lines[i].text == s.rows[i].text && lines[i].dim == s.rows[i].dim;
    if (!same) {
        umg::CallNoParams(s.column, "ClearChildren");
        s.rows.clear();
        for (const auto& l : lines) s.rows.push_back({NewRow(*font, l), l.who, l.text, l.dim, -1.0f});
    }
    for (size_t i = 0; i < lines.size(); ++i) {
        Row& r = s.rows[i];
        if (r.row && std::fabs(r.alpha - lines[i].alpha) > 0.01f) {
            SetOpacity(r.row, lines[i].alpha);
            r.alpha = lines[i].alpha;
        }
    }
    return true;
}

std::string DescribeSubtitles() {
    auto& s = S();
    if (!s.layer || !ue::IsValid(s.layer)) return "no layer";
    SDK::Params::UserWidget_IsInViewport iv{};
    Call(s.layer, "IsInViewport", iv);
    SDK::Params::PanelWidget_GetChildrenCount cc{};
    Call(s.column, "GetChildrenCount", cc);
    SDK::Params::Widget_GetDesiredSize ds{};
    Call(s.column, "GetDesiredSize", ds);
    SDK::Params::Widget_GetVisibility vis{};
    Call(s.layer, "GetVisibility", vis);
    std::string out = std::format("in viewport {} visibility {} column children {} size {:.0f}x{:.0f}", iv.ReturnValue,
                                  static_cast<int>(vis.ReturnValue), cc.ReturnValue, ds.ReturnValue.X, ds.ReturnValue.Y);
    for (const auto& r : s.rows) {
        SDK::Params::Widget_GetDesiredSize rs{};
        if (r.row) Call(r.row, "GetDesiredSize", rs);
        out += std::format(" | row '{}' alpha {:.2f} size {:.0f}x{:.0f}", r.text, r.alpha, rs.ReturnValue.X, rs.ReturnValue.Y);
        SDK::Params::PanelWidget_GetChildrenCount rc{};
        if (r.row) Call(r.row, "GetChildrenCount", rc);
        for (int i = 0; i < rc.ReturnValue; ++i) {
            SDK::Params::PanelWidget_GetChildAt ca{};
            ca.Index_0 = i;
            Call(r.row, "GetChildAt", ca);
            SDK::Params::Widget_GetDesiredSize cs{};
            if (ca.ReturnValue) Call(ca.ReturnValue, "GetDesiredSize", cs);
            auto* t = static_cast<SDK::UTextBlock*>(ca.ReturnValue);
            out += std::format(" [{} {:.0f}x{:.0f} col {:.2f},{:.2f},{:.2f},{:.2f} rule {}]", t ? t->Text.ToString() : std::string("?"), cs.ReturnValue.X,
                               cs.ReturnValue.Y, t ? t->ColorAndOpacity.SpecifiedColor.R : 0.f, t ? t->ColorAndOpacity.SpecifiedColor.G : 0.f,
                               t ? t->ColorAndOpacity.SpecifiedColor.B : 0.f, t ? t->ColorAndOpacity.SpecifiedColor.A : 0.f,
                               t ? static_cast<int>(t->ColorAndOpacity.ColorUseRule) : -1);
        }
    }
    return out;
}

void ShutdownSubtitles() {
    auto& s = S();
    if (s.layer && ue::IsValid(s.layer)) umg::CallNoParams(s.layer, "RemoveFromParent");
    s = State{};
}

}  // namespace qd::ui
