// Knights' Domain — F5 window tabs: Co-op / My Name / About (+ the dev-only debug page).
// Draw callbacks run on the render thread: they only read a snapshot taken on the game thread (10 Hz ticker) and
// gamethread::Post() every action.
#include "qdcoop/ui/CoopMenu.h"

#include "qdcoop/core/Config.h"
#include "qdcoop/core/Core.h"
#include "qdcoop/core/Hooks.h"
#include "qdcoop/core/Log.h"
#include "qdcoop/core/Ownership.h"
#include "qdcoop/core/Updater.h"
#include "qdcoop/sync/Coop.h"
#include "qdcoop/sync/EnemySync.h"
#include "qdcoop/sync/Lobby.h"
#include "qdcoop/sync/Look.h"
#include "qdcoop/sync/Party.h"
#include "qdcoop/sync/Summon.h"
#include "qdcoop/sync/WorldSync.h"
#include "qdcoop/sync/CoopInternal.h"
#include "qdcoop/sync/PlayerSync.h"
#include "qdcoop/sync/Profiles.h"
#include "qdcoop/sync/Puppet.h"
#include "qdcoop/ui/I18n.h"
#include "qdcoop/ui/Overlay.h"

#include "imgui.h"

#include <cmath>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

namespace qd::ui {
namespace {

constexpr float kSnapshotInterval = 0.1f;

const ImVec4 kColOk(0.55f, 0.86f, 0.62f, 1.0f);
const ImVec4 kColWarn(0.96f, 0.77f, 0.38f, 1.0f);
const ImVec4 kColErr(0.93f, 0.42f, 0.45f, 1.0f);
const ImVec4 kColPink(0.949f, 0.655f, 0.765f, 1.0f);
const ImVec4 kColGold(1.0f, 0.843f, 0.47f, 1.0f);

struct MemberRow {
    uint8_t     slot = 0;
    std::string name;
    int         ping = -1;
    bool        isLocal = false;
};

struct Snapshot {
    bool                       taken = false;
    bool                       sessionOk = false;
    bool                       coopAllowed = false;    // session up + ownership check passed
    bool                       coopDisabled = false;   // ownership check failed
    core::Ownership            ownership = core::Ownership::NotChecked;
    bool                       udp = false;
    bool                       isHost = true;
    bool                       inSession = false;
    net::SessionState          state = net::SessionState::Idle;
    std::string                lastError;
    std::vector<MemberRow>     members;
    std::vector<net::LobbyInfo> lobbies;
    uint64_t                   pendingInvite = 0;
    std::string                localName;
    int                        saveSlot = 0;
    std::string                profileKey;
};

std::mutex           g_mx;
Snapshot             g_snap;
gamethread::TickerId g_ticker = 0;
float                g_accum = 0;

// ------------------------------------------------------------------ game thread

void TakeSnapshot() {
    Snapshot s;
    s.taken = true;
    s.sessionOk = coop::SessionReady();
    s.coopAllowed = coop::CoopAllowed();
    s.coopDisabled = coop::CoopDisabled();
    s.ownership = core::OwnershipState();
    s.udp = coop::UsingUdp();
    s.isHost = coop::IsHost();
    s.inSession = coop::InSession();
    s.localName = coop::LocalName();
    s.saveSlot = coop::ActiveSaveSlotCached();
    s.profileKey = coop::ProfileKey();
    if (s.sessionOk) {
        net::Session& sess = coop::Session();
        s.state = sess.State();
        s.lastError = sess.LastError();
        s.lobbies = sess.FriendLobbies();
        s.pendingInvite = sess.PendingInviteLobby();
        net::ITransport* t = sess.Transport();
        for (const auto& m : coop::Members()) {
            if (!m.present) continue;
            MemberRow r;
            r.slot = m.slot;
            r.name = m.name;
            r.isLocal = m.isLocal;
            const bool reachable = s.isHost || m.slot == 0;   // clients only have a link to the host
            if (!m.isLocal && reachable && t) r.ping = t->PingMs(m.peer);
            s.members.push_back(std::move(r));
        }
    } else {
        for (const auto& m : coop::Members()) {
            if (!m.present) continue;
            MemberRow r;
            r.slot = m.slot;
            r.name = m.name;
            r.isLocal = m.isLocal;
            s.members.push_back(std::move(r));
        }
    }
    std::lock_guard lk(g_mx);
    g_snap = std::move(s);
}

// ------------------------------------------------------------------ render thread

Snapshot Copy() {
    std::lock_guard lk(g_mx);
    return g_snap;
}

bool IsIdleLike(net::SessionState s) { return s == net::SessionState::Idle || s == net::SessionState::Failed; }

// English / 中文, applied at once (render thread reads the atomic) and saved on the game thread.
void DrawLanguageSwitch() {
    const Lang cur = GetLang();
    ImGui::TextDisabled("%s:", Tr("coop.language"));
    ImGui::SameLine();
    if (ImGui::RadioButton("English##lang_en", cur == Lang::En) && cur != Lang::En) {
        SetLang(Lang::En);
        gamethread::Post([] { SetLangAndSave(Lang::En); });
    }
    ImGui::SameLine();
    if (ImGui::RadioButton("中文##lang_zh", cur == Lang::Zh) && cur != Lang::Zh) {
        SetLang(Lang::Zh);
        gamethread::Post([] { SetLangAndSave(Lang::Zh); });
    }
    ImGui::SameLine();
    if (ImGui::RadioButton("日本語##lang_ja", cur == Lang::Ja) && cur != Lang::Ja) {
        SetLang(Lang::Ja);
        gamethread::Post([] { SetLangAndSave(Lang::Ja); });
    }
}

void StatusLine(const Snapshot& s) {
    std::string text;
    ImVec4 col = kColPink;
    switch (s.state) {
        case net::SessionState::Idle:          text = Tr("coop.state.idle"); col = ImVec4(0.75f, 0.72f, 0.76f, 1.0f); break;
        case net::SessionState::CreatingLobby: text = Tr("coop.state.creating"); col = kColWarn; break;
        case net::SessionState::Hosting:
            text = s.inSession ? TrF("coop.state.hosting_n", s.members.size()) : std::string(Tr("coop.state.hosting_wait"));
            col = kColGold;
            break;
        case net::SessionState::JoiningLobby:
        case net::SessionState::Connecting:    text = Tr("coop.state.joining"); col = kColWarn; break;
        case net::SessionState::Connected:
            text = s.inSession ? Tr("coop.state.connected") : Tr("coop.state.handshake");
            col = kColOk;
            break;
        case net::SessionState::Failed:
            text = TrF("coop.state.failed", s.lastError.empty() ? std::string(Tr("common.unknown_error")) : s.lastError);
            col = kColErr;
            break;
    }
    ImGui::TextUnformatted(Tr("coop.status"));
    ImGui::SameLine(0, 0);
    ImGui::PushTextWrapPos(0.0f);
    ImGui::TextColored(col, "%s", text.c_str());
    ImGui::PopTextWrapPos();
#if QD_DEV
    ImGui::TextDisabled("传输：%s", s.udp ? "UDP（开发用）" : "Steam");
#endif
}

void DrawMembers(const Snapshot& s) {
    ImGui::SeparatorText(Tr("coop.members"));
    // 1.6.7: the host gets an X at the end of each friend's row to remove them
    const bool kick = s.isHost && s.inSession;
    if (ImGui::BeginTable("##members", kick ? 4 : 3, ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerH | ImGuiTableFlags_SizingStretchProp)) {
        ImGui::TableSetupColumn(Tr("coop.col.slot"), ImGuiTableColumnFlags_WidthFixed, 70.0f);
        ImGui::TableSetupColumn(Tr("coop.col.name"), ImGuiTableColumnFlags_WidthStretch);
        ImGui::TableSetupColumn(Tr("coop.col.ping"), ImGuiTableColumnFlags_WidthFixed, 80.0f);
        if (kick) ImGui::TableSetupColumn("", ImGuiTableColumnFlags_WidthFixed, 28.0f);
        ImGui::TableHeadersRow();
        for (const auto& m : s.members) {
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            if (m.slot == 0) ImGui::TextColored(kColGold, "%d %s", m.slot, Tr("coop.host_tag"));
            else ImGui::Text("%d", m.slot);
            ImGui::TableNextColumn();
            if (m.isLocal) ImGui::TextColored(kColPink, "%s", TrF("coop.you", m.name).c_str());
            else ImGui::TextUnformatted(m.name.c_str());
            ImGui::TableNextColumn();
            if (m.isLocal) ImGui::TextDisabled("-");
            else if (m.ping < 0) ImGui::TextDisabled("?");
            else ImGui::TextColored(m.ping < 80 ? kColOk : (m.ping < 180 ? kColWarn : kColErr), "%d ms", m.ping);
            if (kick) {
                ImGui::TableNextColumn();
                if (!m.isLocal) {
                    ImGui::PushID(m.slot);
                    if (ImGui::SmallButton("X")) {
                        const uint8_t slot = m.slot;
                        gamethread::Post([slot] { coop::HostKick(slot); });
                    }
                    if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s", TrF("coop.kick", m.name).c_str());
                    ImGui::PopID();
                }
            }
        }
        ImGui::EndTable();
    }
}

void DrawFriendLobbies(const Snapshot& s) {
    ImGui::SeparatorText(Tr("coop.friends"));
#if QD_DEV
    if (s.udp) {
        ImGui::TextDisabled("UDP 开发模式下没有好友房间列表，请到「调试」页加入。");
        return;
    }
#endif
    const bool idle = IsIdleLike(s.state);
    ImGui::BeginDisabled(!s.coopAllowed);
    if (ImGui::Button(Tr("coop.refresh"))) gamethread::Post([] {
            if (coop::CoopAllowed()) coop::Session().RefreshFriendLobbies();
        });
    ImGui::EndDisabled();

    if (s.pendingInvite != 0 && idle && s.coopAllowed) {
        ImGui::SameLine();
        ImGui::TextColored(kColPink, "%s", Tr("coop.invite"));
        ImGui::SameLine();
        const uint64_t id = s.pendingInvite;
        if (ImGui::SmallButton(Tr("coop.accept"))) gamethread::Post([id] {
                if (coop::CoopAllowed()) coop::Session().JoinLobby(id);
            });
    }

    if (s.lobbies.empty()) {
        ImGui::TextDisabled("%s", Tr("coop.no_lobbies"));
        return;
    }
    if (ImGui::BeginTable("##lobbies", 3, ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingStretchProp)) {
        ImGui::TableSetupColumn(Tr("coop.col.host"), ImGuiTableColumnFlags_WidthStretch);
        ImGui::TableSetupColumn(Tr("coop.col.players"), ImGuiTableColumnFlags_WidthFixed, 70.0f);
        ImGui::TableSetupColumn("", ImGuiTableColumnFlags_WidthFixed, 110.0f);
        for (const auto& l : s.lobbies) {
            ImGui::PushID(static_cast<int>(l.lobbyId & 0x7FFFFFFF));
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::TextUnformatted(l.hostName.empty() ? Tr("coop.unknown_host") : l.hostName.c_str());
            const bool versionOk = l.modVersion == core::kModVersion && l.modAuthor == core::kModAuthor &&
                                   l.gameBuild == core::GameBuild();
            if (!versionOk) {
                ImGui::SameLine();
                ImGui::TextColored(kColErr, "%s", Tr("coop.version_diff"));
            }
            ImGui::TableNextColumn();
            ImGui::Text("%d/%d", l.members, l.maxMembers);
            ImGui::TableNextColumn();
            ImGui::BeginDisabled(!s.coopAllowed || !idle || !versionOk || l.members >= l.maxMembers);
            const uint64_t id = l.lobbyId;
            if (ImGui::SmallButton(Tr("coop.join"))) gamethread::Post([id] {
                    if (coop::CoopAllowed()) coop::Session().JoinLobby(id);
                });
            ImGui::EndDisabled();
            ImGui::PopID();
        }
        ImGui::EndTable();
    }
}

// "a newer version exists" banner with the in-place update button.
void DrawUpdateBanner() {
    const updater::Status u = updater::Get();
    if (u.state != updater::State::Available && u.state != updater::State::Downloading &&
        u.state != updater::State::Installed && !(u.state == updater::State::Failed && !u.latest.empty()))
        return;
    ImGui::PushTextWrapPos(0.0f);
    switch (u.state) {
        case updater::State::Available:
            ImGui::TextColored(kColWarn, "%s", TrF("update.available", u.latest, core::kModVersion).c_str());
            if (ImGui::Button(Tr("update.button"))) updater::BeginUpdate();
            break;
        case updater::State::Downloading:
            ImGui::TextColored(kColWarn, "%s", TrF("update.downloading", u.percent).c_str());
            break;
        case updater::State::Installed:
            ImGui::TextColored(kColWarn, "%s", TrF("update.installed", u.latest).c_str());
            break;
        default:
            ImGui::TextColored(kColErr, "%s", TrF("update.failed", u.error).c_str());
            if (ImGui::Button(Tr("update.retry"))) updater::BeginUpdate();
            break;
    }
    ImGui::PopTextWrapPos();
    ImGui::Separator();
}

// what's-new notice, shown until the player dismisses it once for this version.
void DrawNotice() {
    static int seen = -1;   // -1 unknown, 0 show, 1 dismissed
    if (seen < 0) seen = updater::NoticeSeen() ? 1 : 0;
    if (seen != 0) return;
    ImGui::PushTextWrapPos(0.0f);
    ImGui::TextColored(kColWarn, "%s", TrF("notice.title", core::kModVersion).c_str());
    ImGui::TextUnformatted(Tr("notice.thanks"));
    for (const char* key : {"notice.1", "notice.2", "notice.3", "notice.4", "notice.5", "notice.6", "notice.7"})
        ImGui::TextUnformatted(Tr(key));
    ImGui::PopTextWrapPos();
    ImGui::Spacing();
    // The closing line stands out: framed and coloured.
    ImGui::PushStyleColor(ImGuiCol_Border, kColWarn);
    ImGui::PushStyleVar(ImGuiStyleVar_ChildBorderSize, 1.5f);
    if (ImGui::BeginChild("##notice_disclaimer", ImVec2(0, 0), ImGuiChildFlags_Border | ImGuiChildFlags_AutoResizeY)) {
        ImGui::PushTextWrapPos(0.0f);
        ImGui::TextColored(kColWarn, "%s", Tr("notice.disclaimer"));
        ImGui::PopTextWrapPos();
    }
    ImGui::EndChild();
    ImGui::PopStyleVar();
    ImGui::PopStyleColor();
    if (ImGui::Button(Tr("notice.ok"))) {
        seen = 1;
        updater::MarkNoticeSeen();
    }
    ImGui::Separator();
}

// ---- Waiting room (the lobby on the main menu: ready up, the host starts)

void DrawWaitingRoom() {
    const sync::LobbyView v = sync::LobbyViewNow();
    if (!v.waiting) return;
    ImGui::SeparatorText(Tr("lobby.title"));
    ImGui::PushTextWrapPos(0.0f);
    ImGui::TextUnformatted(Tr(v.isHost ? "lobby.help_host" : "lobby.help_client"));
    ImGui::PopTextWrapPos();
    if (ImGui::BeginTable("##waiting", 2, ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerH | ImGuiTableFlags_SizingStretchProp)) {
        ImGui::TableSetupColumn(Tr("coop.col.name"), ImGuiTableColumnFlags_WidthStretch);
        ImGui::TableSetupColumn(Tr("lobby.col.ready"), ImGuiTableColumnFlags_WidthFixed, 110.0f);
        ImGui::TableHeadersRow();
        for (const auto& r : v.rows) {
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            if (r.isLocal) ImGui::TextColored(kColPink, "%s", TrF("coop.you", r.name).c_str());
            else ImGui::TextUnformatted(r.name.c_str());
            ImGui::TableNextColumn();
            if (r.isHost) ImGui::TextColored(kColGold, "%s", Tr("lobby.state.host"));
            else if (r.ready) ImGui::TextColored(kColOk, "%s", Tr("lobby.state.ready"));
            else ImGui::TextColored(kColWarn, "%s", Tr("lobby.state.waiting"));
        }
        ImGui::EndTable();
    }
    ImGui::Spacing();
    if (v.isHost) {
        ImGui::PushTextWrapPos(0.0f);
        ImGui::TextColored(v.allReady ? kColOk : kColWarn, "%s", Tr(v.allReady ? "lobby.host_go" : "lobby.host_wait"));
        ImGui::PopTextWrapPos();
    } else {
        if (ImGui::Button(Tr(v.localReady ? "lobby.not_ready" : "lobby.ready"))) sync::LobbySetReady(!v.localReady);
        ImGui::SameLine();
        ImGui::TextDisabled("%s", Tr("lobby.client_wait"));
    }
}

// ---- Difficulty (host's choice; clients see what the host picked)

float g_customHp = -1, g_customDamage = -1;   // custom sliders, in % per extra player (-1: not read yet)

int Pct(float mult) { return static_cast<int>(std::lround((mult - 1.0f) * 100.0f)); }

void DrawAutosave();   // below

void DrawDifficulty() {
    ImGui::Spacing();
    ImGui::Separator();
    ImGui::TextUnformatted(Tr("diff.title"));
    const sync::DifficultyInfo d = sync::GetDifficultyInfo();
    const auto& cfg = config::Get();
    if (g_customHp < 0) {
        g_customHp = cfg.hpScale.normal * 100.0f;
        g_customDamage = cfg.damageScale * 100.0f;
    }
    auto pick = [](const char* preset) {
        const std::string p = preset;
        const config::HpScale hp{g_customHp / 100.0f, g_customHp / 100.0f, g_customHp / 100.0f};
        const float dmg = g_customDamage / 100.0f;
        gamethread::Post([p, hp, dmg] {
            config::SetDifficulty(p, hp, dmg);
            sync::DifficultyChanged();
        });
    };
    ImGui::BeginDisabled(!d.isHost);
    std::string cur = cfg.difficulty;
    if (!d.isHost && d.players > 1) {   // a client shows what the host picked
        const float extra = static_cast<float>(d.players - 1);
        const float hp = (d.normal - 1.0f) / extra, dmg = (d.damage - 1.0f) / extra;
        cur = (std::fabs(hp - 0.12f) < 0.01f && dmg < 0.01f)                    ? "normal"
              : (std::fabs(hp - 1.0f) < 0.01f && std::fabs(dmg - 0.25f) < 0.01f) ? "hard"
                                                                                : "custom";
    }
    if (ImGui::RadioButton(Tr("diff.normal"), cur == "normal") && cur != "normal") pick("normal");
    ImGui::SameLine();
    if (ImGui::RadioButton(Tr("diff.hard"), cur == "hard") && cur != "hard") pick("hard");
    ImGui::SameLine();
    if (ImGui::RadioButton(Tr("diff.custom"), cur == "custom") && cur != "custom") pick("custom");
    if (cur == "custom" && d.isHost) {
        ImGui::SliderFloat(Tr("diff.hp_slider"), &g_customHp, 0.0f, 300.0f, "+%.0f %%");
        bool done = ImGui::IsItemDeactivatedAfterEdit();   // saved once the slider is let go
        ImGui::SliderFloat(Tr("diff.dmg_slider"), &g_customDamage, 0.0f, 200.0f, "+%.0f %%");
        done |= ImGui::IsItemDeactivatedAfterEdit();
        if (done) pick("custom");
    }
    ImGui::EndDisabled();
    ImGui::PushTextWrapPos(0.0f);
    if (!d.isHost) ImGui::TextDisabled("%s", Tr("diff.host_only"));
    ImGui::TextDisabled("%s", TrF("diff.effect", d.players, Pct(d.normal), Pct(d.elite), Pct(d.boss), Pct(d.damage)).c_str());
    ImGui::PopTextWrapPos();
}

void DrawCoopTab() {
    DrawLanguageSwitch();
    ImGui::Separator();
    DrawUpdateBanner();
    DrawNotice();

    const Snapshot s = Copy();
    if (!s.taken) {
        ImGui::TextDisabled("%s", Tr("coop.loading"));
        return;
    }
    ImGui::PushTextWrapPos(0.0f);
    if (s.coopDisabled || s.ownership == core::Ownership::Failed) {
        ImGui::TextColored(kColErr, "%s", Tr("own.failed"));   // red text at the top of the co-op page
    } else if (!s.sessionOk) {
        ImGui::TextColored(kColWarn, "%s", Tr("coop.starting"));
    } else if (!s.coopAllowed) {
        ImGui::TextColored(kColWarn, "%s", Tr("coop.verifying"));
    }
    ImGui::PopTextWrapPos();
    StatusLine(s);

    const bool idle = IsIdleLike(s.state);
    ImGui::Spacing();
    ImGui::BeginDisabled(!s.coopAllowed || !idle);
    if (ImGui::Button(Tr("coop.host"))) gamethread::Post([] {
            if (coop::CoopAllowed()) coop::Session().Host();
        });
    ImGui::EndDisabled();
    ImGui::SameLine();
    ImGui::BeginDisabled(!s.sessionOk || s.state == net::SessionState::Idle);
    if (ImGui::Button(Tr("coop.leave"))) {
        gamethread::Post([] {
            if (!coop::SessionReady()) return;
            coop::Session().Leave();
            ui::Toast(Tr("toast.left_session"), ui::ToastKind::Info);
        });
    }
    ImGui::EndDisabled();

    DrawWaitingRoom();
    DrawFriendLobbies(s);
    DrawMembers(s);
    DrawDifficulty();
    DrawAutosave();
}

// ---- My Name

char        g_nameBuf[net::kMaxNameBytes + 1] = {};
std::string g_nameSynced;
bool        g_nameDirty = false;

int NameEditCallback(ImGuiInputTextCallbackData* d) {
    if (d->EventFlag != ImGuiInputTextFlags_CallbackEdit) return 0;
    size_t cps = 0;
    for (int i = 0; i < d->BufTextLen; ++i) {
        if ((static_cast<unsigned char>(d->Buf[i]) & 0xC0) == 0x80) continue;
        if (cps == profiles::kMaxNameChars) {
            d->DeleteChars(i, d->BufTextLen - i);
            break;
        }
        ++cps;
    }
    return 0;
}

void DrawNameTab() {
    const Snapshot s = Copy();
    if (!g_nameDirty && g_nameSynced != s.localName) {
        g_nameSynced = s.localName;
        std::snprintf(g_nameBuf, sizeof(g_nameBuf), "%s", s.localName.c_str());
    }
    ImGui::TextUnformatted(Tr("name.current"));
    ImGui::SameLine(0, 0);
    ImGui::TextColored(kColPink, "%s", s.localName.c_str());
    ImGui::TextDisabled("%s", TrF("name.slot", s.saveSlot).c_str());
    ImGui::Spacing();

    ImGui::SetNextItemWidth(320.0f);
    if (ImGui::InputText("##name", g_nameBuf, sizeof(g_nameBuf), ImGuiInputTextFlags_CallbackEdit, NameEditCallback))
        g_nameDirty = true;
    ImGui::SameLine();
    ImGui::TextDisabled("%zu/%zu", profiles::CountCodepoints(g_nameBuf), profiles::kMaxNameChars);

    if (ImGui::Button(Tr("name.save"))) {
        const std::string name = g_nameBuf;
        g_nameDirty = false;
        gamethread::Post([name] { coop::SetLocalName(name); });
    }
    ImGui::SameLine();
    if (ImGui::Button(Tr("name.reset"))) {
        g_nameDirty = false;
        gamethread::Post([] { coop::SetLocalName(""); });
    }
    ImGui::Spacing();
    ImGui::PushTextWrapPos(0.0f);
    ImGui::TextDisabled("%s", Tr("name.help1"));
    ImGui::TextDisabled("%s", Tr("name.help2"));
    ImGui::PopTextWrapPos();
}

// ---- the lobby window: in the game's colours, opened from the main menu's Co-op button

std::atomic<bool> g_lobbyOpen{false};

void StyledBegin() {
    ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(0.07f, 0.05f, 0.09f, 0.97f));
    ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(0.85f, 0.71f, 0.35f, 1.0f));
    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.96f, 0.92f, 0.82f, 1.0f));
    ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.24f, 0.17f, 0.10f, 1.0f));
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.45f, 0.32f, 0.14f, 1.0f));
    ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4(0.62f, 0.47f, 0.18f, 1.0f));
    ImGui::PushStyleColor(ImGuiCol_FrameBg, ImVec4(0.16f, 0.12f, 0.08f, 1.0f));
    ImGui::PushStyleColor(ImGuiCol_FrameBgHovered, ImVec4(0.26f, 0.19f, 0.11f, 1.0f));
    ImGui::PushStyleColor(ImGuiCol_CheckMark, ImVec4(0.92f, 0.78f, 0.40f, 1.0f));
    ImGui::PushStyleColor(ImGuiCol_SliderGrab, ImVec4(0.85f, 0.71f, 0.35f, 1.0f));
    ImGui::PushStyleColor(ImGuiCol_Separator, ImVec4(0.85f, 0.71f, 0.35f, 0.6f));
    ImGui::PushStyleColor(ImGuiCol_TableRowBgAlt, ImVec4(1.0f, 0.9f, 0.6f, 0.04f));
    ImGui::PushStyleColor(ImGuiCol_TableHeaderBg, ImVec4(0.24f, 0.17f, 0.10f, 1.0f));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 0.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 2.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 0.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(24.0f, 20.0f));
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(10.0f, 9.0f));
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(12.0f, 6.0f));
}
void StyledEnd() {
    ImGui::PopStyleVar(6);
    ImGui::PopStyleColor(13);
}
void Heading(const char* text) {
    ImGui::Spacing();
    ImGui::SetWindowFontScale(1.2f);
    ImGui::TextColored(ImVec4(0.92f, 0.78f, 0.40f, 1.0f), "%s", text);
    ImGui::SetWindowFontScale(1.1f);
    ImGui::Separator();
}

void DrawLobbyPlayers(const sync::LobbyView& v) {
    if (ImGui::BeginTable("##lobby_players", 2, ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingStretchProp)) {
        ImGui::TableSetupColumn("name", ImGuiTableColumnFlags_WidthStretch);
        ImGui::TableSetupColumn("state", ImGuiTableColumnFlags_WidthFixed, 130.0f);
        for (const auto& r : v.rows) {
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            if (r.isLocal) ImGui::TextColored(kColPink, "%s", TrF("coop.you", r.name).c_str());
            else ImGui::TextUnformatted(r.name.c_str());
            ImGui::TableNextColumn();
            if (r.isHost) ImGui::TextColored(kColGold, "%s", Tr("lobby.state.host"));
            else if (!v.onTitle || v.started) ImGui::TextDisabled("%s", Tr("lobby.state.playing"));
            else if (r.ready) ImGui::TextColored(kColOk, "%s", Tr("lobby.state.ready"));
            else ImGui::TextColored(kColWarn, "%s", Tr("lobby.state.waiting"));
        }
        ImGui::EndTable();
    }
}

void DrawLobbyWindow() {
    if (!g_lobbyOpen.load()) return;
    const Snapshot s = Copy();
    const sync::LobbyView v = sync::LobbyViewNow();
    ImGuiIO& io = ImGui::GetIO();
    StyledBegin();
    ImGui::SetNextWindowPos(ImVec2(io.DisplaySize.x * 0.5f, io.DisplaySize.y * 0.5f), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSize(ImVec2(std::min(720.0f, io.DisplaySize.x * 0.9f), std::min(760.0f, io.DisplaySize.y * 0.9f)), ImGuiCond_Always);
    if (ImGui::Begin("##qd_lobby", nullptr, ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove |
                                               ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoSavedSettings)) {
        ImGui::SetWindowFontScale(1.6f);
        ImGui::TextColored(ImVec4(0.92f, 0.78f, 0.40f, 1.0f), "%s", Tr("lobby.window_title"));
        ImGui::SetWindowFontScale(1.1f);
        ImGui::SameLine(ImGui::GetWindowWidth() - 140.0f);
        if (ImGui::Button(Tr("lobby.close"), ImVec2(110, 0)) || ImGui::IsKeyPressed(ImGuiKey_Escape)) ShowLobby(false);
        DrawUpdateBanner();
        DrawNotice();
        ImGui::PushTextWrapPos(0.0f);
        if (s.coopDisabled || s.ownership == core::Ownership::Failed) ImGui::TextColored(kColErr, "%s", Tr("own.failed"));
        else if (!s.sessionOk) ImGui::TextColored(kColWarn, "%s", Tr("coop.starting"));
        else if (!s.coopAllowed) ImGui::TextColored(kColWarn, "%s", Tr("coop.verifying"));
        ImGui::PopTextWrapPos();
        StatusLine(s);

        const bool idle = IsIdleLike(s.state);
        if (idle) {
            ImGui::BeginDisabled(!s.coopAllowed);
            if (ImGui::Button(Tr("coop.host"), ImVec2(200, 0))) gamethread::Post([] {
                    if (coop::CoopAllowed()) coop::Session().Host();
                });
            ImGui::EndDisabled();
            DrawFriendLobbies(s);
        } else {
            Heading(Tr("lobby.players"));
            DrawLobbyPlayers(v);
            if (v.inSession && v.onTitle && !v.started) {
                ImGui::PushTextWrapPos(0.0f);
                ImGui::TextDisabled("%s", Tr(v.isHost ? "lobby.help_host" : "lobby.help_client"));
                ImGui::PopTextWrapPos();
                if (v.isHost) {
                    ImGui::BeginDisabled(!v.allReady);
                    ImGui::SetWindowFontScale(1.3f);
                    if (ImGui::Button(Tr("lobby.play_now"), ImVec2(260, 0))) {
                        sync::LobbyHostPlayNow();
                        ShowLobby(false);
                    }
                    ImGui::SetWindowFontScale(1.1f);
                    ImGui::EndDisabled();
                    if (!v.allReady) {
                        ImGui::SameLine();
                        ImGui::TextColored(kColWarn, "%s", Tr("lobby.host_wait"));
                    }
                } else {
                    ImGui::SetWindowFontScale(1.3f);
                    if (ImGui::Button(Tr(v.localReady ? "lobby.not_ready" : "lobby.ready"), ImVec2(260, 0))) sync::LobbySetReady(!v.localReady);
                    ImGui::SetWindowFontScale(1.1f);
                    ImGui::SameLine();
                    ImGui::TextDisabled("%s", Tr("lobby.client_wait"));
                }
            }
            ImGui::Spacing();
            if (ImGui::Button(Tr("coop.leave"), ImVec2(200, 0))) {
                gamethread::Post([] {
                    if (!coop::SessionReady()) return;
                    coop::Session().Leave();
                    ui::Toast(Tr("toast.left_session"), ui::ToastKind::Info);
                });
            }
        }

        Heading(Tr("lobby.you"));
        DrawNameTab();
        ImGui::Spacing();
        {
            const int head = sync::LookLocalHead();
            ImGui::TextUnformatted(Tr("lobby.head"));
            ImGui::SameLine();
            if (ImGui::ArrowButton("##head_prev", ImGuiDir_Left)) sync::LookSetLocalHead((head + net::kLookHeads - 1) % net::kLookHeads);
            ImGui::SameLine();
            ImGui::Text("%d / %d", head + 1, static_cast<int>(net::kLookHeads));
            ImGui::SameLine();
            if (ImGui::ArrowButton("##head_next", ImGuiDir_Right)) sync::LookSetLocalHead((head + 1) % net::kLookHeads);
            ImGui::SameLine();
            ImGui::TextDisabled("%s", Tr("lobby.head_help"));
        }
        Heading(Tr("diff.title"));
        DrawDifficulty();
        DrawAutosave();
        ImGui::Spacing();
        DrawLanguageSwitch();
        ImGui::TextDisabled("%s %s, %s", core::kModName, core::kModVersion, Tr("about.disclaimer"));
    }
    ImGui::End();
    StyledEnd();
}

// ---- Autosave (1.6.10, host's choice): every two minutes and after big moments, big moments only, or off
void DrawAutosave() {
    ImGui::Spacing();
    ImGui::TextUnformatted(Tr("autosave.title"));
    const bool host = sync::GetDifficultyInfo().isHost;
    const std::string cur = config::Get().autosave;
    auto pick = [](const char* mode) {
        const std::string m = mode;
        gamethread::Post([m] { config::SetAutosave(m); });
    };
    ImGui::BeginDisabled(!host);
    if (ImGui::RadioButton(Tr("autosave.both"), cur == "both") && cur != "both") pick("both");
    ImGui::SameLine();
    if (ImGui::RadioButton(Tr("autosave.moments"), cur == "moments") && cur != "moments") pick("moments");
    ImGui::SameLine();
    if (ImGui::RadioButton(Tr("autosave.off"), cur == "off") && cur != "off") pick("off");
    ImGui::EndDisabled();
    ImGui::PushTextWrapPos(0.0f);
    ImGui::TextDisabled("%s", Tr(host ? "autosave.help" : "autosave.host_only"));
    ImGui::PopTextWrapPos();
    if (ImGui::Button(Tr("save.now"), ImVec2(320, 0))) sync::PartySaveNow();
    ImGui::PushTextWrapPos(0.0f);
    ImGui::TextDisabled("%s", Tr("save.now_help"));
    ImGui::PopTextWrapPos();
}

// ---- F5 > Fix: ways out of a stuck game

void DrawFixTab() {
    const Snapshot s = Copy();
    ImGui::PushTextWrapPos(0.0f);
    ImGui::TextDisabled("%s", Tr("fix.help"));
    ImGui::PopTextWrapPos();
    ImGui::Spacing();
    if (ImGui::Button(Tr("fix.lobby"), ImVec2(320, 0))) {
        SetMenuOpen(false);
        ShowLobby(true);
    }
    const bool client = s.inSession && !s.isHost;
    ImGui::BeginDisabled(!client);
    if (ImGui::Button(Tr("fix.teleport"), ImVec2(320, 0))) gamethread::Post([] { sync::SummonToHost(); });
    if (ImGui::Button(Tr("fix.resync"), ImVec2(320, 0))) {
        gamethread::Post([] { sync::WorldSyncRequestFull(); });
        ui::Toast(Tr("fix.resync_done"), ui::ToastKind::Info);
    }
    ImGui::EndDisabled();
    if (ImGui::Button(Tr("fix.unstuck"), ImVec2(320, 0))) sync::PartyUnstuck();
    ImGui::BeginDisabled(!(s.inSession && s.isHost));
    if (ImGui::Button(Tr("fix.restore"), ImVec2(320, 0))) sync::PartyRestoreItems();
    ImGui::EndDisabled();
    ImGui::BeginDisabled(!s.inSession);
    if (ImGui::Button(Tr("fix.items"), ImVec2(320, 0))) sync::PartyFixItems();
    ImGui::EndDisabled();
    ImGui::BeginDisabled(!s.inSession);
    if (ImGui::Button(Tr("fix.stand_up"), ImVec2(320, 0))) sync::PartyForceStandUp();
    if (ImGui::Button(Tr("coop.leave"), ImVec2(320, 0))) {
        gamethread::Post([] {
            if (!coop::SessionReady()) return;
            coop::Session().Leave();
            ui::Toast(Tr("toast.left_session"), ui::ToastKind::Info);
        });
    }
    ImGui::EndDisabled();
    ImGui::Spacing();
    ImGui::TextDisabled("%s %s", core::kModName, core::kModVersion);
}

// ---- About (no store link)

void DrawAboutTab() {
    ImGui::TextColored(kColPink, "%s", core::kModName);
    ImGui::Text("%s: %s", Tr("about.version"), core::kModVersion);
    ImGui::Text("%s: %s", Tr("about.author"), core::kModAuthor);
    ImGui::Spacing();
    {   // updates: the state, Check for updates, Update now
        const updater::Status u = updater::Get();
        ImGui::PushTextWrapPos(0.0f);
        switch (u.state) {
            case updater::State::Checking: ImGui::TextDisabled("%s", Tr("about.checking")); break;
            case updater::State::UpToDate: ImGui::TextColored(kColOk, "%s", Tr("about.up_to_date")); break;
            case updater::State::Available: ImGui::TextColored(kColWarn, "%s", TrF("update.available", u.latest, core::kModVersion).c_str()); break;
            case updater::State::Downloading: ImGui::TextColored(kColWarn, "%s", TrF("update.downloading", u.percent).c_str()); break;
            case updater::State::Installed: ImGui::TextColored(kColOk, "%s", TrF("update.installed", u.latest).c_str()); break;
            case updater::State::Failed: ImGui::TextColored(kColErr, "%s", TrF("update.failed", u.error).c_str()); break;
            default: break;
        }
        ImGui::PopTextWrapPos();
        const bool busy = u.state == updater::State::Checking || u.state == updater::State::Downloading;
        ImGui::BeginDisabled(busy || u.state == updater::State::Installed);
        if (ImGui::Button(Tr("about.check"))) updater::CheckNow();
        ImGui::EndDisabled();
        if (u.state == updater::State::Available || (u.state == updater::State::Failed && !u.latest.empty())) {
            ImGui::SameLine();
            if (ImGui::Button(Tr("update.button"))) updater::BeginUpdate();
        }
    }
    ImGui::Spacing();
    ImGui::PushTextWrapPos(0.0f);
    ImGui::TextUnformatted(Tr("about.desc"));
    ImGui::Spacing();
    ImGui::TextDisabled("%s", Tr("about.disclaimer"));
    ImGui::PopTextWrapPos();
    ImGui::Spacing();
    ImGui::Separator();
    DrawLanguageSwitch();
}

#if QD_DEV
// ---- 调试 (dev flavour only; lives in the ~ console, see Overlay IsDebugTab)

const char* const kLogLevels[] = {"debug", "info", "warn", "error"};
int  g_logLevelIdx = 1;
char g_traceClass[128] = "FS_PlayerChar_C";
float g_traceSeconds = 10.0f;
int  g_dummyMode = 0;
float g_dummyWalkSpeed = 150.0f;

void ApplyDummyMode() {
    switch (g_dummyMode) {
        case 0: sync::DebugSetDummyAction(0, 0.0f); break;
        case 1: sync::DebugSetDummyAction(0, g_dummyWalkSpeed); break;
        case 2: sync::DebugSetDummyAction(2, 400.0f); break;
        case 3: sync::DebugSetDummyAction(3, 0.0f); break;
        case 4: sync::DebugSetDummyAction(4, 0.0f); break;
        default: break;
    }
}

void DrawDebugTab() {
    const Snapshot s = Copy();
    const auto& cfg = config::Get();
    const bool idle = IsIdleLike(s.state);

    ImGui::TextDisabled("profile %d · transport %s · udp %s:%d · key %s", cfg.profile, cfg.transport.c_str(),
                        cfg.udpHostIp.c_str(), cfg.udpPort, s.profileKey.c_str());

    ImGui::SeparatorText("UDP 回环（同机双开）");
    if (!s.udp) ImGui::TextColored(kColWarn, "当前传输是 Steam。UDP 测试请用 -qdcoop-transport=udp 启动。");
    ImGui::BeginDisabled(!s.udp || !s.sessionOk || !idle);
    char hostLabel[64];
    std::snprintf(hostLabel, sizeof(hostLabel), "UDP 建房（端口 %d）", cfg.udpPort);
    if (ImGui::Button(hostLabel)) gamethread::Post([] { coop::Session().Host(); });
    ImGui::SameLine();
    char joinLabel[96];
    std::snprintf(joinLabel, sizeof(joinLabel), "UDP 加入 %s:%d", cfg.udpHostIp.c_str(), cfg.udpPort);
    if (ImGui::Button(joinLabel)) {
        const std::string ip = cfg.udpHostIp;
        const auto port = static_cast<uint16_t>(cfg.udpPort);
        gamethread::Post([ip, port] { coop::Session().JoinUdp(ip, port); });
    }
    ImGui::EndDisabled();
    ImGui::SameLine();
    ImGui::BeginDisabled(!s.sessionOk || s.state == net::SessionState::Idle);
    if (ImGui::Button("离开##udp")) gamethread::Post([] { coop::Session().Leave(); });
    ImGui::EndDisabled();

    ImGui::SeparatorText("日志");
    ImGui::SetNextItemWidth(160.0f);
    if (ImGui::Combo("日志级别", &g_logLevelIdx, kLogLevels, IM_ARRAYSIZE(kLogLevels))) {
        const int idx = g_logLevelIdx;
        gamethread::Post([idx] {
            log::SetMinLevel(static_cast<log::Level>(idx));
            config::Mutable().logLevel = kLogLevels[idx];
            QD_INFO("menu", "log level -> {}", kLogLevels[idx]);
        });
    }
    ImGui::SetNextItemWidth(260.0f);
    ImGui::InputText("类名##trace", g_traceClass, sizeof(g_traceClass));
    ImGui::SameLine();
    ImGui::SetNextItemWidth(120.0f);
    ImGui::SliderFloat("秒##trace", &g_traceSeconds, 1.0f, 60.0f, "%.0f");
    ImGui::SameLine();
    if (ImGui::Button("TraceClass")) {
        const std::string cls = g_traceClass;
        const float secs = g_traceSeconds;
        gamethread::Post([cls, secs] {
            hooks::TraceClass(cls.c_str(), secs);
            ui::Toast("开始记录 " + cls + " 的函数调用（见日志）", ui::ToastKind::Info);
        });
    }

    ImGui::SeparatorText("化身");
    const auto st = sync::GetPlayerSyncStats();
    const auto as = sync::GetPuppetAssetStatus();
    ImGui::Text("远端玩家 %d · 已生成化身 %d · 区域 %04X · 胶囊半高 %.1f", st.remotes, st.puppets, st.localAreaId,
                st.capsuleHalfHeight);
    if (!as.tried) ImGui::TextDisabled("资产：尚未加载（第一次生成化身时加载）");
    else if (!as.meshOk) ImGui::TextColored(kColErr, "资产：骑士模型加载失败，使用圆柱体");
    else ImGui::TextColored(as.animsOk == 5 ? kColOk : kColWarn, "资产：骑士模型 OK，动画 %d/5", as.animsOk);

    bool dummy = sync::DebugDummyEnabled();
    if (ImGui::Checkbox("在面前 3 米生成测试化身", &dummy)) {
        sync::DebugSetDummy(dummy);
        ApplyDummyMode();
    }
    ImGui::BeginDisabled(!dummy);
    bool changed = false;
    changed |= ImGui::RadioButton("待机", &g_dummyMode, 0); ImGui::SameLine();
    changed |= ImGui::RadioButton("走路", &g_dummyMode, 1); ImGui::SameLine();
    changed |= ImGui::RadioButton("冲刺", &g_dummyMode, 2); ImGui::SameLine();
    changed |= ImGui::RadioButton("死亡", &g_dummyMode, 3); ImGui::SameLine();
    changed |= ImGui::RadioButton("空中", &g_dummyMode, 4);
    if (g_dummyMode == 1) {
        ImGui::SetNextItemWidth(220.0f);
        changed |= ImGui::SliderFloat("走路速度 cm/s", &g_dummyWalkSpeed, 30.0f, 600.0f, "%.0f");
    }
    if (changed) ApplyDummyMode();
    if (ImGui::Button("攻击一次")) sync::DebugSetDummyAction(1, 0.0f);
    ImGui::EndDisabled();

    float yawOffset = sync::MeshYawOffset();
    ImGui::SetNextItemWidth(220.0f);
    if (ImGui::SliderFloat("网格朝向偏移", &yawOffset, -180.0f, 180.0f, "%.0f°")) sync::SetMeshYawOffset(yawOffset);
    ImGui::SameLine();
    if (ImGui::SmallButton("重置")) sync::SetMeshYawOffset(sync::kDefaultMeshYawOffset);
    ImGui::TextDisabled("化身应该面朝你（测试化身朝向 = 你的朝向 + 180°）；把实测值写回 Puppet.h 的 kDefaultMeshYawOffset。");

    // weapon placement on Weapon_R. Values live in Puppet.cpp (mutex-guarded), so reading/writing them from the
    // render thread is fine; puppets pick up changes on the game thread next frame.
    ImGui::SeparatorText("武器挂点");
    const sync::WeaponTuneInfo wt = sync::DebugWeaponTuneInfo();
    if (wt.path.empty()) {
        ImGui::TextDisabled("还没读到你手里的武器（进游戏、拿着武器时再看）。");
        return;
    }
    ImGui::PushTextWrapPos(0.0f);
    ImGui::Text("当前武器：%s", wt.path.c_str());
    ImGui::PopTextWrapPos();
    if (wt.overridden) {
        ImGui::SameLine();
        ImGui::TextColored(kColPink, "（已手动调整）");
    }
    sync::WeaponFit fit = wt.fit;
    bool fitChanged = false;
    ImGui::SetNextItemWidth(360.0f);
    fitChanged |= ImGui::SliderFloat3("位置偏移 cm##wfit", fit.loc, -60.0f, 60.0f, "%.1f");
    ImGui::SetNextItemWidth(360.0f);
    fitChanged |= ImGui::SliderFloat3("旋转 俯仰/偏航/翻滚##wfit", fit.rot, -180.0f, 180.0f, "%.0f°");
    ImGui::SetNextItemWidth(360.0f);
    fitChanged |= ImGui::SliderFloat("缩放##wfit", &fit.scale, 0.1f, 3.0f, "%.2f");
    if (fitChanged) sync::DebugSetWeaponFit(fit);
    if (ImGui::Button("复制为 C++##wfit")) {
        sync::DebugLogWeaponFitCpp();
        ui::Toast("已写进 KnightsDomain.log（搜 weapon fit）", ui::ToastKind::Info);
    }
    ImGui::SameLine();
    if (ImGui::Button("重置##wfit")) sync::DebugResetWeaponFit();
    ImGui::PushTextWrapPos(0.0f);
    ImGui::TextDisabled("调的是你自己手里的武器：测试化身拿的就是它，队友拿同一件武器时也会跟着变。满意后把日志里那行贴进 Puppet.cpp 的 kWeaponFits。");
    ImGui::PopTextWrapPos();
}
#endif   // QD_DEV

}  // namespace

void InitCoopMenu() {
    if (g_ticker) return;
    TakeSnapshot();
    g_ticker = gamethread::AddTicker("coop-menu", [](float dt) {
        g_accum += dt;
        if (g_accum < kSnapshotInterval) return;
        g_accum = 0;
        TakeSnapshot();
    });

    // Titles are i18n keys (translated per frame by the overlay).
    updater::Start();   // background version check
    AddMenuTab("fix", "tab.fix", DrawFixTab, 50);
    AddMenuTab("about", "tab.about", DrawAboutTab, 1000);   // always the last tab
    AddHudDrawer("lobby", DrawLobbyWindow);
#if QD_DEV
    const auto& cfg = config::Get();
    for (int i = 0; i < IM_ARRAYSIZE(kLogLevels); ++i)
        if (cfg.logLevel == kLogLevels[i]) g_logLevelIdx = i;
    AddMenuTab("debug", "调试", DrawDebugTab, 90);   // lives in the ~ console (Overlay IsDebugTab)
#endif
}

void ShowLobby(bool open) {
    g_lobbyOpen = open;
    SetInputCapture("lobby", open);
}

bool LobbyShown() { return g_lobbyOpen.load(); }

void ShutdownCoopMenu() {
    if (g_ticker) {
        gamethread::RemoveTicker(g_ticker);
        g_ticker = 0;
    }
}

}  // namespace qd::ui
