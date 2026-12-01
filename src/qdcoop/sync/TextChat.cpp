// Knights' Domain: party features, text chat (1.6.24; as subtitles).
// Threads: SendChat / TickChat on the game thread; DrawChatHud on the render thread; AddChatLine on either (g_chatMu).
//
// Enter opens a line, Enter sends it to everyone in the party, Esc closes it. It opens only in normal play (not in a
// menu, the inventory, a shop, a dialogue or a cutscene), and closes when one of those starts. The lines show at the
// bottom centre like the characters' own subtitles, in the game's dialogue font (ui/Subtitles); the last few stay a
// while and fade out, more show while the line is open. Lines that come in during a menu or cutscene wait and show
// when play resumes. Without the game's font (not loaded) the overlay draws them at the bottom left instead.
#include "qdcoop/sync/PartyInternal.h"

#include <Windows.h>

#include <algorithm>
#include <atomic>
#include <deque>
#include <mutex>

#include "qdcoop/core/Log.h"
#include "qdcoop/core/Util.h"
#include "qdcoop/sync/Coop.h"
#include "qdcoop/ui/I18n.h"
#include "qdcoop/ui/Subtitles.h"

#include "imgui.h"

namespace qd::sync::party {
namespace {

struct ChatLine { std::string who, text; double at = 0; bool self = false; };
std::mutex g_chatMu;
std::deque<ChatLine> g_chat;   // newest last
std::string g_chatDraft;       // the open line as typed, with the caret (render thread writes, game thread shows)
double g_chatBusySince = -1;   // game thread: when the game left normal play
std::atomic<bool> g_chatOpen{false};
std::atomic<bool> g_chatAllowed{false};        // game thread: in a session and in normal play
std::atomic<bool> g_chatOverlayLines{false};   // the game's font is not there: the overlay draws the lines
constexpr size_t kChatKeep = 60;
constexpr size_t kChatShown = 3, kChatShownOpen = 8;
constexpr double kChatShowSec = 12.0, kChatFadeSec = 2.0;

// Alpha of a line `age` seconds old: whole, then fading out; 0 when gone. An open line shows them all.
float ChatAlpha(double age, bool open) {
    if (open || age <= kChatShowSec) return 1.0f;
    if (age >= kChatShowSec + kChatFadeSec) return 0.0f;
    return static_cast<float>(1.0 - (age - kChatShowSec) / kChatFadeSec);
}

bool GameHasFocus() {
    HWND fg = GetForegroundWindow();
    DWORD pid = 0;
    GetWindowThreadProcessId(fg, &pid);
    return pid == GetCurrentProcessId();
}

// The overlay's own lines, bottom left: only while the game's font is not there.
void DrawChatOverlayLines(bool open) {   // render thread
    std::vector<ChatLine> lines;
    {
        std::lock_guard lk(g_chatMu);
        if (g_chatBusySince >= 0) return;
        lines.assign(g_chat.begin(), g_chat.end());
    }
    const double now = util::NowSec();
    ImGuiIO& io = ImGui::GetIO();
    ImDrawList* dl = ImGui::GetForegroundDrawList();
    ImFont* font = ImGui::GetFont();
    const float fs = ImGui::GetFontSize();
    float y = io.DisplaySize.y * 0.78f;
    const float x = 18.0f;
    size_t shown = 0;
    for (auto it = lines.rbegin(); it != lines.rend() && shown < (open ? kChatShownOpen : kChatShown); ++it) {
        const float alpha = ChatAlpha(now - it->at, open);
        if (alpha <= 0.0f) break;
        const std::string who = it->who + ": ";
        const ImVec2 ws = font->CalcTextSizeA(fs, FLT_MAX, 0.0f, who.c_str());
        const ImVec2 ts = font->CalcTextSizeA(fs, FLT_MAX, 0.0f, it->text.c_str());
        y -= fs + 6.0f;
        const auto a8 = static_cast<int>(alpha * 255.0f);
        dl->AddRectFilled(ImVec2(x - 6, y - 2), ImVec2(x + ws.x + ts.x + 6, y + fs + 2), IM_COL32(12, 9, 15, static_cast<int>(alpha * 150.0f)), 4.0f);
        const ImU32 nameCol = it->self ? IM_COL32(255, 215, 120, a8) : IM_COL32(127, 224, 127, a8);
        dl->AddText(font, fs, ImVec2(x + 1, y + 1), IM_COL32(0, 0, 0, a8), who.c_str());
        dl->AddText(font, fs, ImVec2(x, y), nameCol, who.c_str());
        dl->AddText(font, fs, ImVec2(x + ws.x + 1, y + 1), IM_COL32(0, 0, 0, a8), it->text.c_str());
        dl->AddText(font, fs, ImVec2(x + ws.x, y), IM_COL32(240, 234, 222, a8), it->text.c_str());
        ++shown;
    }
}

}  // namespace

void AddChatLine(const std::string& who, const std::string& text, bool self) {
    std::lock_guard lk(g_chatMu);
    g_chat.push_back({who, text, util::NowSec(), self});
    while (g_chat.size() > kChatKeep) g_chat.pop_front();
}

void SendChat(std::string text) {   // game thread
    if (text.empty() || !coop::InSession()) return;
    if (text.size() > net::kMaxPartyText) {
        // cut at the limit, but never inside a letter (UTF-8): a last letter that does not fit whole goes
        size_t lead = net::kMaxPartyText;
        while (lead > 0 && (static_cast<unsigned char>(text[lead - 1]) & 0xC0) == 0x80) --lead;
        if (lead > 0) {
            const auto b = static_cast<unsigned char>(text[lead - 1]);
            const size_t len = b >= 0xF0 ? 4 : b >= 0xE0 ? 3 : b >= 0xC0 ? 2 : 1;
            text.resize(lead - 1 + len <= net::kMaxPartyText ? net::kMaxPartyText : lead - 1);
        } else {
            text.resize(net::kMaxPartyText);
        }
    }
    net::MsgParty m;
    m.kind = net::PartyKind::Chat;
    m.text = text;
    Send(std::move(m));
    auto local = coop::LocalSlot();
    AddChatLine(local ? NameOf(*local) : std::string("You"), text, true);
    QD_INFO(kTag, "chat sent ({} chars)", text.size());
}

void TickChat(double now) {   // game thread
    const bool open = g_chatOpen;
    // the chat's own input capture counts as the overlay's menu: only F5 and the trade window hold it back
    const bool busy = GameUiBusy() || (ui::IsMenuOpen() && !open);
    g_chatAllowed = coop::InSession() && !busy;
    static int busyWas = -1;
    if (busyWas != static_cast<int>(busy)) {
        busyWas = busy;
        const GameState& g = Game();
        QD_INFO(kTag, "chat {} (ui {} dialogue {} input-locked {} cutscene {} loading {} overlay {})",
                busy ? "held: not in normal play" : "free", g.uiMode, g.dialogue, g.inputLocked, g.cutscene, g.loading,
                ui::IsMenuOpen());
    }
    std::vector<ui::SubtitleLine> out;
    {
        std::lock_guard lk(g_chatMu);
        if (busy) {
            if (g_chatBusySince < 0) g_chatBusySince = now;
        } else if (g_chatBusySince >= 0) {   // back in play: what came in meanwhile, or was still up, shows again
            for (auto& l : g_chat)
                if (l.at + kChatShowSec > g_chatBusySince) l.at = now;
            g_chatBusySince = -1;
        }
        if (!busy) {
            const size_t most = open ? kChatShownOpen : kChatShown;
            for (auto it = g_chat.rbegin(); it != g_chat.rend() && out.size() < most; ++it) {
                const float a = ChatAlpha(now - it->at, open);
                if (a <= 0.0f) break;
                out.push_back({it->who, it->text, a, false});
            }
            std::reverse(out.begin(), out.end());
            if (open) {
                auto local = coop::LocalSlot();
                if (g_chatDraft.empty()) out.push_back({"", ui::Tr("chat.hint"), 1.0f, true});
                else out.push_back({local ? NameOf(*local) : std::string("You"), g_chatDraft, 1.0f, true});
            }
        }
    }
    g_chatOverlayLines = !ui::ShowSubtitles(out);
}

void DrawChatHud() {   // render thread
    static bool enterWas = false;
    static char line[256] = "";
    static bool focusNext = false;
    static int caret = 0;
    const bool enterNow = GameHasFocus() && (GetAsyncKeyState(VK_RETURN) & 0x8000) != 0;
    const bool enterPressed = enterNow && !enterWas;
    enterWas = enterNow;
    auto close = [] {
        g_chatOpen = false;
        {
            std::lock_guard lk(g_chatMu);
            g_chatDraft.clear();
        }
        ui::SetInputCapture("chat", false);
    };
    if (g_chatOpen && !g_chatAllowed) close();   // a cutscene, a dialogue or the session's end took over
    if (!g_chatOpen && enterPressed && g_chatAllowed && !ui::IsMenuOpen()) {
        g_chatOpen = true;
        line[0] = 0;
        caret = 0;
        focusNext = true;
        ui::SetInputCapture("chat", true);
    }
    const bool open = g_chatOpen;
    const bool overlayLines = g_chatOverlayLines;
    if (overlayLines) DrawChatOverlayLines(open);
    if (!open) return;

    ImGuiIO& io = ImGui::GetIO();
    const float x = 18.0f;
    if (overlayLines) {   // the overlay's own input box, under its lines
        ImGui::SetNextWindowPos(ImVec2(x - 6, io.DisplaySize.y * 0.78f + 6.0f));
        ImGui::SetNextWindowSize(ImVec2(std::min(520.0f, io.DisplaySize.x - 24.0f), 0));
        ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(0.07f, 0.05f, 0.09f, 0.92f));
        ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(0.85f, 0.71f, 0.35f, 1.0f));
    } else {   // the subtitle line shows what is typed: the box itself is invisible, where that line is (for the IME)
        ImGui::SetNextWindowPos(ImVec2(io.DisplaySize.x * 0.5f, io.DisplaySize.y * 0.86f), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
        ImGui::SetNextWindowSize(ImVec2(std::min(520.0f, io.DisplaySize.x - 24.0f), 0));
        ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(0, 0, 0, 0));
        ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(0, 0, 0, 0));
        ImGui::PushStyleColor(ImGuiCol_FrameBg, ImVec4(0, 0, 0, 0));
        ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0, 0, 0, 0));
        ImGui::PushStyleColor(ImGuiCol_TextSelectedBg, ImVec4(0, 0, 0, 0));
        ImGui::PushStyleColor(ImGuiCol_TextDisabled, ImVec4(0, 0, 0, 0));
    }
    // another overlay window that shows up meanwhile (a toast, the voice meter) takes ImGui's focus when it appears: the
    // line takes it back, or the rest of what is typed would be lost
    static bool wasActive = false;
    if (!focusNext && !wasActive) ImGui::SetNextWindowFocus();
    if (ImGui::Begin("##chat", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoMove)) {
        if (focusNext || !wasActive) {
            ImGui::SetKeyboardFocusHere();
            focusNext = false;
        }
        ImGui::SetNextItemWidth(-1);
        const bool send = ImGui::InputTextWithHint(
            "##chatline", overlayLines ? ui::Tr("chat.hint") : "", line, sizeof line,
            ImGuiInputTextFlags_EnterReturnsTrue | ImGuiInputTextFlags_CallbackAlways,
            [](ImGuiInputTextCallbackData* d) {
                *static_cast<int*>(d->UserData) = d->CursorPos;
                return 0;
            },
            &caret);
        wasActive = ImGui::IsItemActive();
        const bool cancel = ImGui::IsKeyPressed(ImGuiKey_Escape);
        if (!overlayLines) {   // what the subtitle line shows: the text with a caret where the cursor is
            std::string shown = line;
            const auto at = static_cast<size_t>(std::clamp(caret, 0, static_cast<int>(shown.size())));
            shown.insert(at, "|");
            std::lock_guard lk(g_chatMu);
            g_chatDraft = line[0] ? shown : std::string();
        }
        if (send || cancel) {
            if (send && line[0]) {
                const std::string text = line;
                gamethread::Post([text] { SendChat(text); });
            }
            line[0] = 0;
            enterWas = true;   // the Enter that sent it does not open it again
            close();
        }
    }
    ImGui::End();
    ImGui::PopStyleColor(overlayLines ? 2 : 6);
}

}  // namespace qd::sync::party
