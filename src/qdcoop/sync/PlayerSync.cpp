// QD Coop — player state sync. See PlayerSync.h.
// Include order: SDK headers FIRST (see GameQueries.cpp for why).
#include "SDK/Engine_classes.hpp"
#include "SDK/FS_ItemData_classes.hpp"
#include "SDK/FS_PlayerChar_classes.hpp"
#include "SDK/FS_PlayerChar_parameters.hpp"
#include "SDK/Player_EquipmentLight_classes.hpp"
#include "SDK/Player_HolyAmuletLight_classes.hpp"
#include "SDK/WeaponScriptBase_classes.hpp"

#include "qdcoop/sync/PlayerSync.h"
#include "qdcoop/sync/Look.h"

#include "qdcoop/core/Core.h"
#include "qdcoop/core/Guard.h"
#include "qdcoop/core/Log.h"
#include "qdcoop/core/Unreal.h"
#include "qdcoop/core/Util.h"
#include "qdcoop/sync/Coop.h"
#include "qdcoop/sync/GameQueries.h"
#include "qdcoop/sync/Party.h"
#include "qdcoop/sync/Puppet.h"
#include "qdcoop/sync/SnapBuffer.h"
#include "qdcoop/sync/SyncMath.h"
#include "qdcoop/ui/I18n.h"
#include "qdcoop/ui/Overlay.h"

#include <Windows.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace qd::sync {
namespace {

constexpr const char* kTag = "playersync";

constexpr float  kSendInterval     = 0.05f;    // 20 Hz
constexpr double kInterpDelay      = 0.100;    // render remote players 100 ms in the past
constexpr double kMaxExtrapolate   = 0.250;
constexpr size_t kBufferMax        = 32;
constexpr double kStaleSec         = 2.0;      // no snapshot for this long -> remove the puppet
constexpr double kAttackWindow     = 0.35;     // LastAttackTime changed within this window -> actionId 1
constexpr double kMaxHpRefreshSec  = 1.0;
constexpr double kSpawnRetrySec    = 3.0;
constexpr float  kDefaultHalfHeight = 90.0f;
constexpr float  kLabelHeight      = 200.0f;   // above the puppet's feet
constexpr float  kLabelFadeStart   = 2500.0f;
constexpr float  kLabelMaxDist     = 4000.0f;
constexpr float  kDummyDistance    = 300.0f;
constexpr float  kEquipPollSec     = 0.25f;    // how often the local in-hand weapon is read
constexpr unsigned kHostColor  = 0xFF78D7FFu;  // IM_COL32(255,215,120,255)
constexpr unsigned kOtherColor = 0xFFFFFFFFu;  // IM_COL32(255,255,255,255)
// 1.6.13: pings (middle mouse): the spot the player looks at, shown to everyone for kPingSec, fading out at the end
constexpr double kPingSec      = 5.0;
constexpr double kPingFadeSec  = 1.0;
constexpr double kPingMinGap   = 0.4;
constexpr float  kPingRangeCm  = 20000.0f;
constexpr unsigned kPingFriendColor = 0xFF7FE07Fu;   // IM_COL32(127,224,127,255)
struct Ping { net::Vec3f pos; uint8_t slot = 0; double at = 0; };
std::vector<Ping> g_pings;   // game thread
bool   g_pingHeld = false;
double g_lastPingAt = -1e9;

void AddPing(uint8_t slot, const net::Vec3f& pos, double now) {
    std::erase_if(g_pings, [slot](const Ping& p) { return p.slot == slot; });   // one per player: the newest
    g_pings.push_back({pos, slot, now});
}
constexpr unsigned kDummyColor = 0xFFC3A7F2u;  // IM_COL32(242,167,195,255) — accent pink

using StateBuffer = SnapBuffer<net::MsgPlayerState, kBufferMax>;

struct Remote {
    StateBuffer             buf;
    bool                    hasSeq = false;
    uint16_t                lastSeq = 0;
    std::unique_ptr<Puppet> puppet;
    double                  nextSpawnTry = 0;
    // held weapon
    bool                    hasEquip = false;   // a MsgEquip arrived for this member
    std::string             equipPath;          // its item path ("" = empty-handed)
    bool                    poseValid = false;  // RemotePose(): set every Tick
    net::Vec3f              poseFeet{};
    float                   poseYaw = 0;
};

struct LocalEquip {             // the local player's in-hand weapon
    float       accum = 0;
    bool        known = false;  // read at least once in the game world
    std::string path;
    bool        warnedLong = false;
};

struct LocalState {
    float          sendAccum = 0;
    uint16_t       seq = 0;
    SDK::ACharacter* ch = nullptr;
    bool           isFsChar = false;
    bool           primed = false;          // edge detectors have a previous value
    float          prevAttackTime = 0;
    double         lastAttackChange = -100;
    uint16_t       prevAction = 0;
    bool           prevDead = false;
    bool           prevTeleporting = false;
    float          maxHp = 0;
    double         maxHpAt = -100;
    SDK::UFunction* getMaxHp = nullptr;
    SDK::UWorld*   areaWorld = nullptr;
    uint16_t       areaId = 0;
};

struct Sync {
    std::array<Remote, net::kMaxPlayers> remotes;
    LocalState  local;
    LocalEquip  equip;
    SDK::UWorld* world = nullptr;
    float       halfHeight = kDefaultHalfHeight;
    bool        halfHeightKnown = false;
    gamethread::TickerId ticker = 0;
    std::unique_ptr<Puppet> dummy;
    double      dummyNextTry = 0;
};
Sync& S() {
    static Sync s;
    return s;
}

std::atomic<int>      g_statPuppets{0}, g_statRemotes{0}, g_statArea{0};
std::atomic<float>    g_statHalfHeight{0};
std::atomic<bool>     g_dummyOn{false};
std::atomic<uint16_t> g_dummyAction{0};
std::atomic<float>    g_dummySpeed{0};
std::atomic<bool>     g_dummyAttackPulse{false};

}  // namespace

uint16_t AreaIdFor(SDK::UWorld* world) {
    auto& L = S().local;
    if (world != L.areaWorld) {
        L.areaWorld = world;
        L.areaId = world ? static_cast<uint16_t>(ue::Fnv1a64(ue::Name(world)) & 0xFFFF) : 0;
        QD_DEBUG(kTag, "area id for world {} = {:04X}", world ? ue::Name(world) : std::string("<none>"), L.areaId);
    }
    return L.areaId;
}

namespace {

// ------------------------------------------------------------------ local

float QueryMaxHp(SDK::AFS_PlayerChar_C* pc) {
    auto& L = S().local;
    if (!L.getMaxHp) L.getMaxHp = ue::FindFunction(pc, "GetMaxHP");
    if (!L.getMaxHp) return 0;
    SDK::Params::FS_PlayerChar_C_GetMaxHP parms{};
    parms.Recache = false;
    ue::CallFunction(pc, L.getMaxHp, &parms);
    return parms.HP;
}

void SendEvent(net::PlayerEventType type, uint8_t slot, const net::Vec3f& pos, int32_t arg = 0) {
    net::MsgPlayerEvent e;
    e.slot = slot;
    e.type = type;
    e.arg = arg;
    e.pos = pos;
    coop::Broadcast(net::Channel::Reliable, net::Encode(e));
}

// ------------------------------------------------------------------ held weapon

// MsgPlayerState::weaponId: quick-compare hash of the item path; 0 = empty hands.
uint16_t WeaponIdFor(const std::string& itemPath) {
    if (itemPath.empty()) return 0;
    const auto id = static_cast<uint16_t>(ue::Fnv1a64(itemPath) & 0xFFFF);
    return id != 0 ? id : uint16_t{1};
}

// FS_PlayerChar_C::CurrentInHandWeapon -> ItemData -> asset path. `ok` = false when the character is not an
// FS_PlayerChar_C (nothing meaningful to report); "" with ok = true means empty hands.
std::string ReadLocalWeaponPath(SDK::ACharacter* ch, bool& ok) {
    ok = false;
    if (!IsFsPlayer(ch)) return {};
    ok = true;
    SDK::UWeaponScriptBase_C* weapon = static_cast<SDK::AFS_PlayerChar_C*>(ch)->CurrentInHandWeapon;
    if (!weapon || !ue::IsValid(weapon)) return {};
    SDK::UFS_ItemData_C* item = weapon->ItemData;
    if (!item || !ue::IsValid(item)) return {};
    std::string path = ue::PathName(item);
    if (path.size() > net::kMaxItemPathBytes) {
        auto& e = S().equip;
        if (!e.warnedLong) {
            QD_WARN(kTag, "weapon item path is longer than {} bytes, sending empty hands: {}", net::kMaxItemPathBytes, path);
            e.warnedLong = true;
        }
        return {};
    }
    return path;
}

// Our current weapon -> one member (host: direct; client: via the host, which relays) or everyone (toSlot empty).
void SendEquip(std::optional<uint8_t> toSlot) {
    auto& e = S().equip;
    auto slot = coop::LocalSlot();
    if (!e.known || !slot || !coop::InSession()) return;
    net::MsgEquip m;
    m.slot = *slot;
    m.itemPath = e.path;
    const auto bytes = net::Encode(m);
    if (toSlot && coop::IsHost())
        coop::SendToSlot(*toSlot, net::Channel::Reliable, bytes);
    else
        coop::Broadcast(net::Channel::Reliable, bytes);
}

void ApplyRemoteEquip(uint8_t slot, const std::string& path) {
    auto& r = S().remotes[slot];
    if (r.hasEquip && r.equipPath == path) return;
    r.hasEquip = true;
    r.equipPath = path;
    QD_INFO(kTag, "slot {} weapon -> {}", slot, path.empty() ? std::string("<empty hands>") : path);
    if (r.puppet) r.puppet->SetWeapon(path);
}

void OnEquip(uint8_t fromSlot, const uint8_t* data, size_t size) {
    net::MsgEquip e;
    if (!net::Decode(data, size, e)) {
        QD_DEBUG(kTag, "bad Equip from slot {}", fromSlot);
        return;
    }
    // host: from a client, relayed to the others; client: from the host, the payload slot names the original sender
    if (!coop::AcceptRelayed(fromSlot, e, &net::MsgEquip::slot, net::Channel::Reliable)) return;
    ApplyRemoteEquip(e.slot, e.itemPath);
}

// Every 0.25 s while in the game world: read the in-hand weapon; on change, tell everyone (and the debug fit menu).
void PollLocalEquip(float dt, SDK::ACharacter* ch, bool inSession) {
    auto& e = S().equip;
    e.accum += dt;
    if (e.known && e.accum < kEquipPollSec) return;
    e.accum = 0;
    bool              ok = false;
    const std::string path = ReadLocalWeaponPath(ch, ok);
    if (!ok || (e.known && path == e.path)) return;
    e.known = true;
    e.path = path;
    QD_INFO(kTag, "local weapon -> {}", path.empty() ? std::string("<empty hands>") : path);
    SetLocalWeaponPath(path);
    if (inSession) SendEquip(std::nullopt);
}

// ------------------------------------------------------------------ local state

bool IsEquipmentLightOn(SDK::UPlayer_EquipmentLight_C* light) {
    if (!light || !ue::IsValid(light)) return false;
    return light->IsVisible() && light->Intensity > 0.0f && light->AttenuationRadius > 1.0f;
}

uint8_t ReadLocalLights(SDK::ACharacter* ch) {
    if (!IsFsPlayer(ch)) return 0;
    auto* p = static_cast<SDK::AFS_PlayerChar_C*>(ch);
    uint8_t mask = 0;
    if (IsEquipmentLightOn(p->LanternLight))           mask |= net::kPlayerLightLantern;
    if (IsEquipmentLightOn(p->RadiantFruitLight))      mask |= net::kPlayerLightRadiant;
    if (IsEquipmentLightOn(p->Player_HolyAmuletLight)) mask |= net::kPlayerLightHoly;
    return mask;
}

void SampleAndSend(double now, SDK::ACharacter* ch) {
    auto& L = S().local;
    auto slot = coop::LocalSlot();
    if (!slot) return;

    if (ch != L.ch) {
        L.ch = ch;
        L.isFsChar = IsFsPlayer(ch);
        L.primed = false;
        L.maxHpAt = -100;
        L.getMaxHp = nullptr;
        if (!L.isFsChar) QD_WARN(kTag, "local character is a {}, not FS_PlayerChar_C", ue::ClassName(ch));
    }

    net::MsgPlayerState s;
    s.slot = *slot;
    s.seq = ++L.seq;

    const SDK::FVector loc = ch->K2_GetActorLocation();
    s.pos = {loc.X, loc.Y, loc.Z};

    SDK::APlayerController* pc = ue::LocalController();
    SDK::FRotator rot = (pc && ue::IsValid(pc)) ? pc->ControlRotation : ch->K2_GetActorRotation();
    s.yaw = NormalizeAxis(rot.Yaw);
    s.pitch = NormalizeAxis(rot.Pitch);

    uint8_t moveMode = 0;
    if (SDK::UCharacterMovementComponent* cm = ch->CharacterMovement) {
        s.vel = {cm->Velocity.X, cm->Velocity.Y, cm->Velocity.Z};
        moveMode = static_cast<uint8_t>(cm->MovementMode) & net::kMoveModeMask;
    }
    s.moveMode = static_cast<uint8_t>(moveMode | ReadLocalLights(ch));

    bool dead = false, teleporting = false, dashing = false;
    s.hpPct = 100;
    if (L.isFsChar) {
        auto* p = static_cast<SDK::AFS_PlayerChar_C*>(ch);
        dead = p->IsDead || PartyLocalDowned();   // down: shown lying, not a target
        teleporting = p->Teleporting;
        dashing = p->Dashing;

        const float attackTime = p->LastAttackTime;
        if (!L.primed) L.prevAttackTime = attackTime;
        else if (attackTime != L.prevAttackTime) {
            L.prevAttackTime = attackTime;
            L.lastAttackChange = now;
        }

        if (now - L.maxHpAt > kMaxHpRefreshSec) {
            L.maxHpAt = now;
            L.maxHp = QueryMaxHp(p);
        }
        const float maxHp = L.maxHp > 0 ? L.maxHp : p->BaseHealth;
        if (maxHp > 0) {
            const float pct = std::round(p->Health / maxHp * 100.0f);
            s.hpPct = static_cast<uint8_t>(std::clamp(pct, 0.0f, 100.0f));
        }
    }

    const bool falling = moveMode == static_cast<uint8_t>(SDK::EMovementMode::MOVE_Falling);
    uint16_t action = 0;
    if (dead)                                         action = 3;
    else if (teleporting)                             action = 5;
    else if (now - L.lastAttackChange < kAttackWindow) action = 1;
    else if (dashing)                                 action = 2;
    else if (falling)                                 action = 4;
    s.actionId = action;
    s.weaponId = WeaponIdFor(S().equip.path);   // quick-compare only; the path itself travels in MsgEquip
    s.areaId = AreaIdFor(ue::World());

    coop::Broadcast(net::Channel::Unreliable, net::Encode(s));

    if (L.primed) {
        if (action == 1 && L.prevAction != 1)    SendEvent(net::PlayerEventType::Attack, *slot, s.pos);
        if (dead && !L.prevDead)                 SendEvent(net::PlayerEventType::Died, *slot, s.pos);
        if (!dead && L.prevDead)                 SendEvent(net::PlayerEventType::Respawned, *slot, s.pos);
        if (teleporting && !L.prevTeleporting)   SendEvent(net::PlayerEventType::Teleported, *slot, s.pos);
    }
    L.prevAction = action;
    L.prevDead = dead;
    L.prevTeleporting = teleporting;
    L.primed = true;
}

// ------------------------------------------------------------------ remote

struct Interp {
    net::Vec3f pos{}, vel{};
    float      yaw = 0;
    uint16_t   action = 0;
    uint16_t   area = 0;
    uint8_t    lights = 0;
};

void Fill(Interp& out, const net::MsgPlayerState& s) {
    out.pos = s.pos;
    out.vel = s.vel;
    out.yaw = s.yaw;
    out.action = s.actionId;
    out.area = s.areaId;
    out.lights = s.moveMode & net::kPlayerLightMask;
}

// Remote players: the ends of the buffer show the reported state; after the last one the pose runs on along the
// reported velocity for up to kMaxExtrapolate (never for the dead or teleporting).
struct PlayerInterp {
    using Out = Interp;
    static constexpr float kSnapDistance = 1000.0f;   // cm: larger jumps are not interpolated
    static const net::Vec3f& Pos(const net::MsgPlayerState& s) { return s.pos; }
    static void Edge(Interp& out, const StateBuffer& b, bool afterLast, double t) {
        if (!afterLast) {
            Fill(out, b.Front().s);
            return;
        }
        const auto& last = b.Back();
        Fill(out, last.s);
        if (last.s.actionId != 3 && last.s.actionId != 5) {   // never extrapolate the dead or teleporting
            const float ex = static_cast<float>(std::min(t - last.t, kMaxExtrapolate));
            out.pos.x += last.s.vel.x * ex;
            out.pos.y += last.s.vel.y * ex;
            out.pos.z += last.s.vel.z * ex;
        }
    }
    static void Jump(Interp& out, const net::MsgPlayerState& s) { Fill(out, s); }
    static void Blend(Interp& out, const net::MsgPlayerState& a, const net::MsgPlayerState& b, float alpha, double) {
        Fill(out, a);
        out.pos.x = a.pos.x + (b.pos.x - a.pos.x) * alpha;
        out.pos.y = a.pos.y + (b.pos.y - a.pos.y) * alpha;
        out.pos.z = a.pos.z + (b.pos.z - a.pos.z) * alpha;
        out.vel.x = a.vel.x + (b.vel.x - a.vel.x) * alpha;
        out.vel.y = a.vel.y + (b.vel.y - a.vel.y) * alpha;
        out.vel.z = a.vel.z + (b.vel.z - a.vel.z) * alpha;
        out.yaw = LerpAngle(a.yaw, b.yaw, alpha);
    }
};

void ClearRemote(uint8_t slot) {
    if (slot >= net::kMaxPlayers) return;
    auto& r = S().remotes[slot];
    if (r.puppet) r.puppet->Destroy();
    r = Remote{};
}

void ClearAllRemotes() {
    for (uint8_t i = 0; i < net::kMaxPlayers; ++i) ClearRemote(i);
}

void OnPlayerState(uint8_t fromSlot, const uint8_t* data, size_t size) {
    if (fromSlot >= net::kMaxPlayers) return;
    if (auto local = coop::LocalSlot(); local && *local == fromSlot) return;
    net::MsgPlayerState s;
    if (!net::Decode(data, size, s)) return;

    auto& r = S().remotes[fromSlot];
    if (r.hasSeq && static_cast<int16_t>(static_cast<uint16_t>(s.seq - r.lastSeq)) <= 0) return;   // old / duplicate
    r.hasSeq = true;
    r.lastSeq = s.seq;
    r.buf.Push(util::NowSec(), s);
}

void OnPlayerEvent(uint8_t fromSlot, const uint8_t* data, size_t size) {
    if (fromSlot >= net::kMaxPlayers) return;
    net::MsgPlayerEvent e;
    if (!net::Decode(data, size, e)) return;
    auto& r = S().remotes[fromSlot];
    switch (e.type) {
        case net::PlayerEventType::Attack:
            if (r.puppet) r.puppet->TriggerAttack();
            break;
        case net::PlayerEventType::Ping:
            AddPing(fromSlot, e.pos, util::NowSec());
            break;
        case net::PlayerEventType::Died:
        case net::PlayerEventType::Respawned:
        case net::PlayerEventType::Teleported:
            QD_DEBUG(kTag, "slot {} event {}", fromSlot, static_cast<int>(e.type));
            break;   // death/respawn/teleport are reflected by actionId + the snap rule
        default:
            break;
    }
}

// ------------------------------------------------------------------ labels

struct LabelCtx {
    SDK::APlayerController* pc = nullptr;
    SDK::FVector camLoc;
    int vw = 0, vh = 0;
};

void AddLabel(std::vector<ui::WorldLabel>& out, const LabelCtx& ctx, const net::Vec3f& feet, const std::string& text,
              unsigned color) {
    if (!ctx.pc) return;
    const SDK::FVector head(feet.x, feet.y, feet.z + kLabelHeight);
    const float dx = head.X - ctx.camLoc.X, dy = head.Y - ctx.camLoc.Y, dz = head.Z - ctx.camLoc.Z;
    const float dist = std::sqrt(dx * dx + dy * dy + dz * dz);
    if (dist > kLabelMaxDist) return;
    const float alpha = dist <= kLabelFadeStart ? 1.0f : 1.0f - (dist - kLabelFadeStart) / (kLabelMaxDist - kLabelFadeStart);

    SDK::FVector2D scr;
    if (!ctx.pc->ProjectWorldLocationToScreen(head, &scr, false)) return;   // false => behind the camera
    if (scr.X < 0 || scr.Y < 0) return;
    if (ctx.vw > 0 && scr.X > static_cast<float>(ctx.vw)) return;
    if (ctx.vh > 0 && scr.Y > static_cast<float>(ctx.vh)) return;

    ui::WorldLabel l;
    l.screenX = scr.X;
    l.screenY = scr.Y;
    l.alpha = std::clamp(alpha, 0.0f, 1.0f);
    l.text = text;
    l.color = color;
    out.push_back(std::move(l));
}

// ------------------------------------------------------------------ tick

void Tick(float dt) {
    auto& s = S();
    const double now = util::NowSec();

    // World switch: the old world's actors are going away with it; forget them without touching them.
    SDK::UWorld* world = ue::World();
    if (world != s.world) {
        for (auto& r : s.remotes)
            if (r.puppet) r.puppet->Abandon(), r.puppet.reset();
        if (s.dummy) s.dummy->Abandon(), s.dummy.reset();
        s.world = world;
        s.halfHeightKnown = false;
        QD_INFO(kTag, "world changed -> {}", world ? ue::Name(world) : std::string("<none>"));
    }

    SDK::ACharacter* ch = ue::LocalCharacter();
    const bool inGame = ch && ue::IsValid(ch);

    if (inGame && !s.halfHeightKnown && ch->CapsuleComponent && ue::IsValid(ch->CapsuleComponent)) {
        const float hh = ch->CapsuleComponent->GetScaledCapsuleHalfHeight();
        if (hh > 1.0f) {
            s.halfHeight = hh;
            s.halfHeightKnown = true;
            g_statHalfHeight = hh;
            QD_INFO(kTag, "player capsule half height = {:.1f}", hh);
        }
    }

    // ---- local -> network
    const bool inSession = coop::InSession();
    if (inGame) PollLocalEquip(dt, ch, inSession);   // also solo: feeds the debug dummy and the fit sliders
    if (inSession) {
        s.local.sendAccum += dt;
        if (s.local.sendAccum >= kSendInterval) {
            s.local.sendAccum = std::fmod(s.local.sendAccum, kSendInterval);
            if (inGame) SampleAndSend(now, ch);
            else s.local.primed = false;
        }
    } else {
        s.local.sendAccum = 0;
        s.local.primed = false;
    }
    const uint16_t localArea = inGame ? AreaIdFor(world) : 0;
    g_statArea = localArea;

    // ---- label context
    LabelCtx lc;
    if (inGame) {
        SDK::APlayerController* pc = ue::LocalController();
        if (pc && ue::IsValid(pc)) {
            lc.pc = pc;
            if (pc->PlayerCameraManager && ue::IsValid(pc->PlayerCameraManager))
                lc.camLoc = pc->PlayerCameraManager->GetCameraLocation();
            else
                lc.camLoc = ch->K2_GetActorLocation();
            pc->GetViewportSize(&lc.vw, &lc.vh);
        }
    }
    std::vector<ui::WorldLabel> labels;

    // ---- pings: middle mouse (only while the game has the focus and no menu is open)
    {
        bool down = false;
        if (inGame && inSession && lc.pc && !ui::IsMenuOpen()) {
            HWND fg = GetForegroundWindow();
            DWORD pid = 0;
            GetWindowThreadProcessId(fg, &pid);
            down = pid == GetCurrentProcessId() && (GetAsyncKeyState(VK_MBUTTON) & 0x8000) != 0;
        }
        if (down && !g_pingHeld && now - g_lastPingAt >= kPingMinGap) {
            g_lastPingAt = now;
            SDK::FRotator rot = lc.pc->ControlRotation;
            if (lc.pc->PlayerCameraManager && ue::IsValid(lc.pc->PlayerCameraManager)) rot = lc.pc->PlayerCameraManager->GetCameraRotation();
            const float yaw = rot.Yaw * 3.14159265f / 180.0f, pitch = rot.Pitch * 3.14159265f / 180.0f;
            const SDK::FVector dir(std::cos(pitch) * std::cos(yaw), std::cos(pitch) * std::sin(yaw), std::sin(pitch));
            const SDK::FVector end(lc.camLoc.X + dir.X * kPingRangeCm, lc.camLoc.Y + dir.Y * kPingRangeCm,
                                   lc.camLoc.Z + dir.Z * kPingRangeCm);
            SDK::FHitResult hit{};
            SDK::TArray<SDK::AActor*> ignore;
            const bool blocked = SDK::UKismetSystemLibrary::LineTraceSingle(ch, lc.camLoc, end, SDK::ETraceTypeQuery::TraceTypeQuery1, false,
                                                                            ignore, SDK::EDrawDebugTrace::None, &hit, true,
                                                                            SDK::FLinearColor(), SDK::FLinearColor(), 0.0f);
            if (blocked && hit.bBlockingHit) {
                const net::Vec3f at{hit.ImpactPoint.X, hit.ImpactPoint.Y, hit.ImpactPoint.Z};
                if (auto slot = coop::LocalSlot()) {
                    AddPing(*slot, at, now);
                    SendEvent(net::PlayerEventType::Ping, *slot, at);
                }
            }
        }
        g_pingHeld = down;
        std::erase_if(g_pings, [now](const Ping& p) { return now - p.at > kPingSec || !coop::InSession(); });
        if (lc.pc)
            for (const Ping& pg : g_pings) {
                const SDK::FVector w(pg.pos.x, pg.pos.y, pg.pos.z + 30.0f);
                SDK::FVector2D scr;
                if (!lc.pc->ProjectWorldLocationToScreen(w, &scr, false)) continue;
                if (scr.X < 0 || scr.Y < 0 || (lc.vw > 0 && scr.X > lc.vw) || (lc.vh > 0 && scr.Y > lc.vh)) continue;
                const double left = kPingSec - (now - pg.at);
                const float dx = w.X - lc.camLoc.X, dy = w.Y - lc.camLoc.Y, dz = w.Z - lc.camLoc.Z;
                const int meters = static_cast<int>(std::sqrt(dx * dx + dy * dy + dz * dz) / 100.0f);
                std::string who;
                for (const auto& m : coop::Members())
                    if (m.slot == pg.slot) who = m.name;
                if (who.empty()) who = ui::Tr("name.default") + std::to_string(pg.slot + 1);
                ui::WorldLabel l;
                l.screenX = scr.X;
                l.screenY = scr.Y;
                l.alpha = static_cast<float>(std::clamp(left / kPingFadeSec, 0.0, 1.0));
                l.text = who + "  " + std::to_string(meters) + " m";
                l.color = pg.slot == 0 ? kHostColor : kPingFriendColor;   // host gold, friends green
                l.ping = true;
                labels.push_back(std::move(l));
            }
    }

    // ---- network -> puppets
    const auto& members = coop::Members();
    int puppets = 0, remotes = 0;
    for (uint8_t slot = 0; slot < net::kMaxPlayers; ++slot) {
        auto& r = s.remotes[slot];
        const coop::Member& m = members[slot];
        r.poseValid = false;
        if (!m.present || m.isLocal) {
            if (r.puppet || !r.buf.Empty() || r.hasEquip) ClearRemote(slot);
            continue;
        }
        Interp ip;
        bool want = inGame && inSession && !r.buf.Empty() && (now - r.buf.Back().t) < kStaleSec;
        if (want) {
            ++remotes;
            want = r.buf.Sample<PlayerInterp>(now - kInterpDelay, ip) && ip.area == localArea;
        }
        if (!want) {
            if (r.puppet) {
                r.puppet->Destroy();
                r.puppet.reset();
            }
            continue;
        }

        const net::Vec3f feet{ip.pos.x, ip.pos.y, ip.pos.z - s.halfHeight};
        r.poseValid = true;   // RemotePose(): valid even if the puppet below fails to spawn
        r.poseFeet = feet;
        r.poseYaw = ip.yaw;
        if (!r.puppet) {
            r.puppet = std::make_unique<Puppet>(slot);
            if (r.hasEquip) r.puppet->SetWeapon(r.equipPath);   // applied on Spawn
        }
        if (!r.puppet->IsSpawned()) {
            if (now < r.nextSpawnTry) continue;
            if (!r.puppet->Spawn(feet, ip.yaw)) {
                r.nextSpawnTry = now + kSpawnRetrySec;
                continue;
            }
        }
        r.puppet->SetTransform(feet, ip.yaw);
        const float speed2D = std::sqrt(ip.vel.x * ip.vel.x + ip.vel.y * ip.vel.y);
        r.puppet->Update(ip.action, speed2D, dt);
        r.puppet->SetHead(LookHeadOf(slot));
        r.puppet->SetLights(ip.lights);
        ++puppets;

        const std::string name = m.name.empty() ? ui::Tr("name.default") + std::to_string(slot + 1) : m.name;
        AddLabel(labels, lc, feet, name + PartyLabelSuffix(slot), slot == 0 ? kHostColor : kOtherColor);
    }

    // ---- debug dummy
    if (g_dummyOn && inGame) {
        if (!s.dummy) s.dummy = std::make_unique<Puppet>(0xFF);
        if (s.equip.known) s.dummy->SetWeapon(s.equip.path);   // the dummy mirrors our own weapon (no-op if same)
        const SDK::FVector loc = ch->K2_GetActorLocation();
        float yaw = lc.pc ? lc.pc->ControlRotation.Yaw : ch->K2_GetActorRotation().Yaw;
        const float rad = yaw * 3.14159265f / 180.0f;
        const net::Vec3f feet{loc.X + std::cos(rad) * kDummyDistance, loc.Y + std::sin(rad) * kDummyDistance,
                              loc.Z - s.halfHeight};
        const float faceYaw = NormalizeAxis(yaw + 180.0f);
        bool ok = s.dummy->IsSpawned();
        if (!ok && now >= s.dummyNextTry) {
            ok = s.dummy->Spawn(feet, faceYaw);
            if (!ok) s.dummyNextTry = now + kSpawnRetrySec;
        }
        if (ok) {
            s.dummy->SetTransform(feet, faceYaw);
            if (g_dummyAttackPulse.exchange(false)) s.dummy->TriggerAttack();
            s.dummy->Update(g_dummyAction.load(), g_dummySpeed.load(), dt);
            s.dummy->SetLights(ReadLocalLights(ch));
            AddLabel(labels, lc, feet, "测试化身", kDummyColor);
        }
    } else if (s.dummy) {
        s.dummy->Destroy();
        s.dummy.reset();
    }

    g_statPuppets = puppets;
    g_statRemotes = remotes;
    ui::PublishWorldLabels(std::move(labels));
}

}  // namespace

void PlayerSyncInit() {
    auto& s = S();
    if (s.ticker) return;
    coop::On(net::MsgType::PlayerState, OnPlayerState);
    coop::On(net::MsgType::PlayerEvent, OnPlayerEvent);
    coop::On(net::MsgType::Equip, OnEquip);
    coop::AddMemberListener([](const coop::Member& m, bool joined) {
        if (m.isLocal) return;
        ClearRemote(m.slot);                  // fresh buffer on join, puppet removed on leave
        if (joined) SendEquip(m.slot);        // the newcomer learns what we are holding
    });
    // OnSessionEnded() is a single slot: chain whatever was there before.
    auto prev = coop::OnSessionEnded();
    coop::OnSessionEnded() = [prev]() {
        if (prev) prev();
        ClearAllRemotes();
    };
    // A structured exception inside the tick (seen right after a death reload, when the game thread had stalled and
    // the old world's actors were already gone) used to remove the ticker for the rest of the run, leaving every
    // player invisible. It is caught here instead: the puppets are dropped without being touched and rebuilt from
    // the next snapshots.
    s.ticker = gamethread::AddTicker("playersync", [](float dt) {
        const auto r = detail::GuardedCall(kTag, "tick", [&] { Tick(dt); });
        if (r != detail::GuardResult::SehException) return;
        auto& st = S();
        for (auto& rem : st.remotes)
            if (rem.puppet) rem.puppet->Forget(), rem.puppet.reset();
        if (st.dummy) st.dummy->Forget(), st.dummy.reset();
        st.world = nullptr;
        st.halfHeightKnown = false;
        QD_WARN(kTag, "tick failed; puppets dropped and rebuilt");
    });
    QD_INFO(kTag, "initialized");
}

void PlayerSyncShutdown() {
    auto& s = S();
    if (s.ticker) {
        gamethread::RemoveTicker(s.ticker);
        s.ticker = 0;
    }
    ClearAllRemotes();
    if (s.dummy) {
        s.dummy->Destroy();
        s.dummy.reset();
    }
    ui::PublishWorldLabels({});
}

PlayerSyncStats GetPlayerSyncStats() {
    PlayerSyncStats st;
    st.puppets = g_statPuppets;
    st.remotes = g_statRemotes;
    st.localAreaId = static_cast<uint16_t>(g_statArea.load());
    st.capsuleHalfHeight = g_statHalfHeight;
    return st;
}

void DebugSetDummy(bool enabled) { g_dummyOn = enabled; }

void DebugSetDummyAction(uint16_t actionId, float speed2D) {
    if (actionId == 1) {   // attack is a one-shot: pulse it, then keep idling
        g_dummyAttackPulse = true;
        g_dummyAction = 0;
        g_dummySpeed = 0;
        return;
    }
    g_dummyAction = actionId;
    g_dummySpeed = speed2D;
}

bool DebugDummyEnabled() { return g_dummyOn; }
uint16_t DebugDummyAction() { return g_dummyAction; }
float DebugDummySpeed() { return g_dummySpeed; }

}  // namespace qd::sync

// ================================================================== enemy sync queries

namespace qd::playersync {

SDK::AActor* PuppetActor(uint8_t slot) {
    if (slot >= net::kMaxPlayers) return nullptr;
    const auto& r = sync::S().remotes[slot];
    return r.puppet ? r.puppet->Actor() : nullptr;
}

#if QD_DEV
void DebugTriggerAttack(uint8_t slot) {
    if (slot >= net::kMaxPlayers) return;
    auto& r = sync::S().remotes[slot];
    if (r.puppet) r.puppet->TriggerAttack();
}
#endif

bool RemotePose(uint8_t slot, net::Vec3f& feet, float& yaw) {
    if (slot >= net::kMaxPlayers) return false;
    const auto& r = sync::S().remotes[slot];
    if (!r.poseValid) return false;
    feet = r.poseFeet;
    yaw = r.poseYaw;
    return true;
}

bool LatestState(uint8_t slot, net::MsgPlayerState& state, double& receivedAt) {
    if (slot >= net::kMaxPlayers) return false;
    const auto& r = sync::S().remotes[slot];
    if (r.buf.Empty()) return false;
    state = r.buf.Back().s;
    receivedAt = r.buf.Back().t;
    return true;
}

}  // namespace qd::playersync
