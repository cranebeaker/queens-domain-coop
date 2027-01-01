// QD Coop — remote player avatar. See Puppet.h.
// Include order: SDK headers FIRST (see GameQueries.cpp for why).
#include "SDK/Engine_classes.hpp"
#include "SDK/FS_ItemData_classes.hpp"
#include "SDK/FS_PlayerChar_classes.hpp"
#include "SDK/Player_EquipmentLight_classes.hpp"
#include "SDK/Player_HolyAmuletLight_classes.hpp"

#include "qdcoop/sync/Puppet.h"
#include "qdcoop/sync/HazardSync.h"

#include "qdcoop/core/Log.h"
#include "qdcoop/core/Unreal.h"
#include "qdcoop/core/Util.h"
#include "qdcoop/sync/GameQueries.h"
#include "qdcoop/ui/I18n.h"
#include "qdcoop/ui/Overlay.h"

#include <cstdio>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <initializer_list>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>

namespace qd::sync {
namespace {

constexpr const char* kTag = "puppet";

// Assets. First path that loads with the right class wins.
constexpr const char* kMeshPath     = "/Game/NPCs/Knight/Knight_mesh.Knight_mesh";
constexpr const char* kHelmetPath   = "/Game/NPCs/Knight/Helmet_00_SM.Helmet_00_SM";
constexpr const char* kSwordPath    = "/Game/Enemies/Boner_00/Equipment/ShinySword.ShinySword";
constexpr const char* kCylinderPath = "/Engine/BasicShapes/Cylinder.Cylinder";
constexpr const char* kHelmetSocket = "Head";
constexpr const char* kSwordSocket  = "Weapon_R";
// the knight's heads (Knight_head_00_MI .. 06): the look players pick for their avatar
std::string HeadMaterialPath(int head) {
    char b[96];
    std::snprintf(b, sizeof(b), "/Game/NPCs/Knight/Knight_head_%02d_MI.Knight_head_%02d_MI", head, head);
    return b;
}

constexpr float kWalkThreshold  = 30.0f;   // cm/s
// Locomotion: the remote speed is sampled at 20 Hz and jitters around the threshold, which used to flip
// idle <-> walk with a hard cut every few frames.
constexpr float kWalkStart      = 45.0f;   // cm/s (filtered): idle -> walk
constexpr float kWalkStop       = 18.0f;   // cm/s (filtered): walk -> idle
constexpr float kSpeedFilterHz  = 10.0f;   // low-pass on the reported speed
constexpr float kMinStateTime   = 0.15f;   // s: no idle <-> walk change sooner than this
constexpr float kAirDelay       = 0.12f;   // s in air before the in-air pose (steps and small drops stay in the walk)
constexpr float kBlendTime      = 0.20f;   // s: cross-fade between locomotion animations
constexpr float kRateFilterHz   = 6.0f;    // walk-cycle rate follows the speed smoothly (walk -> run)
constexpr float kWalkRefSpeed   = 150.0f;  // cm/s at play rate 1
constexpr float kAttackRate     = 1.4f;
constexpr float kDashRate       = 2.5f;
constexpr float kLightHeightCm  = 110.0f;  // chest/lantern height above the puppet's feet

struct LightSpec {
    uint8_t           flag;
    SDK::FLinearColor fallbackColor;
    float             fallbackIntensity;
    float             fallbackRadius;
};

constexpr std::array<LightSpec, 3> kLightSpecs{{
    {net::kPlayerLightLantern, {1.0f, 0.78f, 0.45f, 1.0f}, 5000.0f, 600.0f},
    {net::kPlayerLightRadiant, {1.0f, 0.92f, 0.65f, 1.0f}, 8000.0f, 1200.0f},
    {net::kPlayerLightHoly,    {0.85f, 0.92f, 1.0f, 1.0f}, 6000.0f, 800.0f},
}};

SDK::UPlayer_EquipmentLight_C* LocalEquipmentLight(size_t idx) {
    SDK::ACharacter* ch = ue::LocalCharacter();
    if (!IsFsPlayer(ch)) return nullptr;
    auto* p = static_cast<SDK::AFS_PlayerChar_C*>(ch);
    switch (idx) {
        case 0: return p->LanternLight;
        case 1: return p->RadiantFruitLight;
        case 2: return p->Player_HolyAmuletLight;
        default: return nullptr;
    }
}

void CopyLightSettings(SDK::UPointLightComponent* dst, SDK::UPlayer_EquipmentLight_C* src, const LightSpec& spec) {
    dst->SetMobility(SDK::EComponentMobility::Movable);
    // Disable shadow casting on remote avatar lights: the light sits inside the knight's chest mesh, so shadows
    // would self-occlude the avatar and add dynamic point-light cubemap passes per remote player.
    dst->SetCastShadows(false);
    if (src && ue::IsValid(src)) {
        dst->bUseInverseSquaredFalloff = src->bUseInverseSquaredFalloff;
        dst->SetIntensityUnits(src->IntensityUnits);
        dst->SetLightFalloffExponent(src->LightFalloffExponent);
        dst->SetSourceRadius(src->SourceRadius);
        dst->SetSoftSourceRadius(src->SoftSourceRadius);
        dst->SetLightColor(src->GetLightColor(), true);
        dst->SetIntensity(src->Intensity > 0.0f ? src->Intensity : spec.fallbackIntensity);
        const float radius = src->StartingRadius > 1.0f
                                 ? src->StartingRadius
                                 : (src->AttenuationRadius > 1.0f ? src->AttenuationRadius : spec.fallbackRadius);
        dst->SetAttenuationRadius(radius);
    } else {
        dst->SetLightColor(spec.fallbackColor, true);
        dst->SetIntensity(spec.fallbackIntensity);
        dst->SetAttenuationRadius(spec.fallbackRadius);
    }
}

std::atomic<float> g_yawOffset{kDefaultMeshYawOffset};

struct Assets {
    bool tried = false;
    SDK::USkeletalMesh*     mesh = nullptr;
    SDK::UStaticMesh*       helmet = nullptr;
    SDK::UStaticMesh*       sword = nullptr;
    SDK::UStaticMesh*       cylinder = nullptr;
    SDK::UAnimationAsset*   idle = nullptr;
    SDK::UAnimationAsset*   walk = nullptr;
    SDK::UAnimationAsset*   attack = nullptr;
    SDK::UAnimationAsset*   death = nullptr;
    SDK::UAnimationAsset*   inAir = nullptr;
};
Assets& A() {
    static Assets a;
    return a;
}
std::atomic<bool> g_statTried{false}, g_statMesh{false};
std::atomic<int>  g_statAnims{0};

// Keep a LoadObject'ed asset alive for the rest of the session: nothing else may reference our cached animations, and a
// GC would leave dangling pointers. Equivalent of UObject::AddToRoot(): set EInternalObjectFlags::RootSet (1 << 30,
// UE 4.27) on the object's FUObjectItem (Object @+0x0, Flags @+0x8).
void Pin(SDK::UObject* obj) {
    if (!obj) return;
    SDK::TUObjectArray* objects = SDK::UObject::GObjects.GetTypedPtr();
    if (!objects) return;
    const int32_t idx = obj->Index;
    constexpr int32_t kPerChunk = SDK::TUObjectArray::ElementsPerChunk;
    if (idx < 0 || idx >= objects->NumElements || idx / kPerChunk >= objects->NumChunks) return;
    SDK::FUObjectItem* chunk = objects->GetDecrytedObjPtr()[idx / kPerChunk];
    if (!chunk) return;
    SDK::FUObjectItem* item = &chunk[idx % kPerChunk];
    if (item->Object != obj) return;
    auto* flags = reinterpret_cast<int32_t*>(reinterpret_cast<uint8_t*>(item) + 0x8);
    std::atomic_ref<int32_t>(*flags).fetch_or(1 << 30);
}

SDK::UObject* LoadFirst(std::initializer_list<const char*> paths, SDK::UClass* cls, const char* what) {
    for (const char* p : paths) {
        SDK::UObject* o = ue::LoadObject(p);
        if (!o) continue;
        if (cls && !o->IsA(cls)) {
            QD_WARN(kTag, "{}: {} loaded but is a {}, skipping", what, p, ue::ClassName(o));
            continue;
        }
        Pin(o);
        QD_INFO(kTag, "{}: {}", what, p);
        return o;
    }
    QD_WARN(kTag, "{}: none of the candidate assets could be loaded", what);
    return nullptr;
}

// LoadAsset_Blocking can fail while the engine is mid level-load (our pump runs inside ProcessEvent),
// so missing animations are retried every 10 s, up to 12 times, instead of only once.
struct AnimSlots {
    SDK::UAnimationAsset *idle = nullptr, *walk = nullptr, *inAir = nullptr, *attack = nullptr, *death = nullptr;
    int retries = 0;
    uint64_t lastTryMs = 0;
};
AnimSlots& Loaded() { static AnimSlots s; return s; }

int LoadMissingAnims() {
    auto& l = Loaded();
    SDK::UClass* animCls = SDK::UAnimSequenceBase::StaticClass();
    auto load = [&](SDK::UAnimationAsset*& slot, std::initializer_list<const char*> paths, const char* what) {
        if (!slot) slot = static_cast<SDK::UAnimationAsset*>(LoadFirst(paths, animCls, what));
    };
    load(l.idle, {"/Game/NPCs/Knight/Knight_Idle_Standing.Knight_Idle_Standing"}, "anim idle");
    load(l.walk, {"/Game/Enemies/UndeadKnight/Animations/Knight_Undead_Walk.Knight_Undead_Walk"}, "anim walk");
    load(l.inAir, {"/Game/Enemies/UndeadKnight/Animations/Knight_Undead_InAir.Knight_Undead_InAir"}, "anim inair");
    // Plain AnimSequences are preferred; the montages are a fallback (single-node mode can play them).
    load(l.attack, {"/Game/Enemies/UndeadKnight/Animations/Knight_Undead_Attack.Knight_Undead_Attack",
                    "/Game/Enemies/UndeadKnight/Animations/Knight_Undead_Attack_Montage.Knight_Undead_Attack_Montage"}, "anim attack");
    load(l.death, {"/Game/Enemies/UndeadKnight/Animations/Knight_Undead_Death.Knight_Undead_Death",
                   "/Game/Enemies/UndeadKnight/Animations/Knight_Undead_Death_Montage.Knight_Undead_Death_Montage"}, "anim death");
    l.lastTryMs = util::NowMs();

    auto& a = A();
    a.idle = l.idle ? l.idle : l.walk;
    a.walk = l.walk ? l.walk : a.idle;
    a.inAir = l.inAir ? l.inAir : a.idle;
    a.attack = l.attack;
    a.death = l.death;
    return (l.idle != nullptr) + (l.walk != nullptr) + (l.inAir != nullptr) + (l.attack != nullptr) + (l.death != nullptr);
}

void RetryMissingAnims() {
    auto& l = Loaded();
    if (g_statAnims >= 5 || l.retries >= 12 || util::NowMs() - l.lastTryMs < 10000) return;
    ++l.retries;
    const int before = g_statAnims;
    g_statAnims = LoadMissingAnims();
    if (g_statAnims != before) QD_INFO(kTag, "anim retry {}: {}/5 animations loaded", l.retries, static_cast<int>(g_statAnims));
}

void EnsureAssets() {
    auto& a = A();
    if (a.tried) { RetryMissingAnims(); return; }
    a.tried = true;

    a.mesh   = static_cast<SDK::USkeletalMesh*>(LoadFirst({kMeshPath}, SDK::USkeletalMesh::StaticClass(), "mesh"));
    a.helmet = nullptr;   // the knight mesh already has a mail coif; the extra helmet floated off the Head bone
    a.sword  = static_cast<SDK::UStaticMesh*>(LoadFirst({kSwordPath}, SDK::UStaticMesh::StaticClass(), "sword"));
    const int anims = LoadMissingAnims();

    if (!a.mesh) {
        a.cylinder = static_cast<SDK::UStaticMesh*>(LoadFirst({kCylinderPath}, SDK::UStaticMesh::StaticClass(), "fallback"));
        ui::Toast(ui::Tr("puppet.mesh_failed"), ui::ToastKind::Warning, 8.0f);
    } else if (anims < 5) {
        ui::Toast(ui::Tr("puppet.anims_failed"), ui::ToastKind::Warning, 6.0f);
    }
    g_statMesh = a.mesh != nullptr;
    g_statAnims = anims;
    g_statTried = true;
}

SDK::UStaticMeshComponent* AddStaticMesh(SDK::AActor* actor, SDK::UStaticMesh* mesh, bool manualAttach,
                                         const SDK::FTransform& rel) {
    if (!actor || !mesh) return nullptr;
    SDK::UActorComponent* c = actor->AddComponentByClass(SDK::UStaticMeshComponent::StaticClass(), manualAttach, rel, false);
    if (!c || !c->IsA(SDK::UStaticMeshComponent::StaticClass())) {
        QD_WARN(kTag, "AddComponentByClass(StaticMeshComponent) failed");
        return nullptr;
    }
    auto* smc = static_cast<SDK::UStaticMeshComponent*>(c);
    smc->SetMobility(SDK::EComponentMobility::Movable);
    smc->SetStaticMesh(mesh);
    smc->SetCollisionEnabled(SDK::ECollisionEnabled::NoCollision);
    smc->SetGenerateOverlapEvents(false);
    return smc;
}

void AttachToSocket(SDK::UStaticMeshComponent* comp, SDK::USkeletalMeshComponent* parent, const char* socket) {
    if (!comp || !parent) return;
    const bool ok = comp->K2_AttachToComponent(parent, ue::MakeName(socket), SDK::EAttachmentRule::SnapToTarget,
                                               SDK::EAttachmentRule::SnapToTarget, SDK::EAttachmentRule::KeepRelative, false);
    if (!ok) QD_WARN(kTag, "attach to socket failed");
}

float AnimLength(SDK::UAnimationAsset* anim) {
    if (anim && anim->IsA(SDK::UAnimSequenceBase::StaticClass())) {
        const float len = static_cast<SDK::UAnimSequenceBase*>(anim)->SequenceLength;
        if (len > 0.01f) return len;
    }
    return 1.0f;
}

// ------------------------------------------------------------------ held weapon

// Placement of the weapon visual relative to the Weapon_R socket. The first entry whose `match` occurs in the item path
// wins, so keep the "" catch-all LAST. Tune live in F5 → 调试 → 武器挂点, then paste the "复制为 C++" log line above it.
//   { item path substring, {{loc x, y, z cm}, {pitch, yaw, roll deg}, scale} }
struct WeaponFitEntry {
    const char* match;
    WeaponFit   fit;
};
const WeaponFitEntry kWeaponFits[] = {
    // In-game side-view tuning: these first-person visuals have their origin near the blade/head, so
    // the knight's hand ended up holding the wrong end. Shift along the visual's local -Y to put the grip in the hand.
    {"/HagDagger/", {{0.0f, -30.0f, 0.0f}, {0.0f, 0.0f, 0.0f}, 1.0f}},
    {"/Axe/SimpleAxe", {{0.0f, -40.0f, 0.0f}, {0.0f, 0.0f, 0.0f}, 1.0f}},
    {"", {{0.0f, 0.0f, 0.0f}, {0.0f, 0.0f, 0.0f}, 1.0f}},
};

constexpr uint64_t kWeaponRetryMs = 10000;   // item / visual load failed (e.g. mid level-load): retry after this
constexpr int      kWeaponMaxTries = 3;      // per item path, then give up and keep the knight sword

// Shared with the menu (render thread).
std::mutex            g_fitMx;
std::string           g_localWeapon;           // guarded by g_fitMx
bool                  g_fitOverridden = false; // guarded by g_fitMx
std::string           g_fitOverridePath;       // guarded by g_fitMx
WeaponFit             g_fitOverride;           // guarded by g_fitMx
std::atomic<uint32_t> g_fitVersion{1};         // bumped on every override change; puppets re-apply when it moves

WeaponFit TableFit(std::string_view path) {
    for (const auto& e : kWeaponFits)
        if (e.match[0] == '\0' || path.find(e.match) != std::string_view::npos) return e.fit;
    return WeaponFit{};
}

WeaponFit FitFor(const std::string& path) {
    std::lock_guard lk(g_fitMx);
    if (g_fitOverridden && g_fitOverridePath == path) return g_fitOverride;
    return TableFit(path);
}

bool IsClassObject(SDK::UObject* o) { return o && ue::IsValid(o) && o->IsA(SDK::UClass::StaticClass()); }

// Item path -> resolved (and pinned) visual class, or the failure count.
struct VisualEntry {
    SDK::UClass* cls = nullptr;
    int          tries = 0;
    uint64_t     lastTryMs = 0;
};
std::unordered_map<std::string, VisualEntry>& VisualCache() {
    static std::unordered_map<std::string, VisualEntry> m;
    return m;
}

// Game thread. FS_ItemData_C -> Default_Visual_BP (soft class: already-loaded first, else load its path) ->
// _Fallback_Visual_BP. nullptr when nothing usable; `permanent` = do not retry this item again.
SDK::UClass* ResolveVisualClass(const std::string& itemPath, bool& permanent) {
    permanent = false;
    VisualEntry& e = VisualCache()[itemPath];
    if (e.cls) {
        if (ue::IsValid(e.cls)) return e.cls;
        e.cls = nullptr;   // pinned, so this should never happen; load again
    }
    if (e.tries >= kWeaponMaxTries) {
        permanent = true;
        return nullptr;
    }
    const uint64_t now = util::NowMs();
    if (e.tries > 0 && now - e.lastTryMs < kWeaponRetryMs) return nullptr;
    ++e.tries;
    e.lastTryMs = now;

    SDK::UObject* obj = ue::LoadObject(itemPath);
    if (!obj) {
        QD_WARN(kTag, "weapon: item {} could not be loaded (try {}/{}); keeping the knight sword", itemPath, e.tries,
                kWeaponMaxTries);
        permanent = e.tries >= kWeaponMaxTries;
        return nullptr;
    }
    if (!obj->IsA(SDK::UFS_ItemData_C::StaticClass())) {
        QD_WARN(kTag, "weapon: {} is a {}, not FS_ItemData_C; keeping the knight sword", itemPath, ue::ClassName(obj));
        e.tries = kWeaponMaxTries;
        permanent = true;
        return nullptr;
    }
    auto* item = static_cast<SDK::UFS_ItemData_C*>(obj);
    Pin(item);

    SDK::UClass* cls = nullptr;
    std::string  source;
    if (SDK::UObject* o = item->Default_Visual_BP.Get(); IsClassObject(o)) {   // soft pointer already resolved
        cls = static_cast<SDK::UClass*>(o);
        source = "Default_Visual_BP";
    }
    if (!cls) {
        const auto& id = item->Default_Visual_BP.ObjectID;
        if (!id.AssetPathName.IsNone()) {
            std::string visualPath = id.AssetPathName.GetRawString();
            const std::string sub = id.SubPathString.ToString();
            if (!sub.empty()) visualPath += ":" + sub;
            SDK::UObject* o = ue::LoadObject(visualPath);
            if (IsClassObject(o)) {
                cls = static_cast<SDK::UClass*>(o);
                source = "Default_Visual_BP " + visualPath;
            } else {
                QD_WARN(kTag, "weapon: Default_Visual_BP {} of {} did not load as a class", visualPath, itemPath);
            }
        }
    }
    if (!cls && IsClassObject(item->_Fallback_Visual_BP)) {
        cls = item->_Fallback_Visual_BP;
        source = "_Fallback_Visual_BP";
    }
    if (!cls) {
        QD_WARN(kTag, "weapon: {} has no loadable visual class (try {}/{}); keeping the knight sword", itemPath, e.tries,
                kWeaponMaxTries);
        permanent = e.tries >= kWeaponMaxTries;
        return nullptr;
    }
    if (!cls->IsSubclassOf(SDK::AActor::StaticClass())) {
        QD_WARN(kTag, "weapon: visual {} of {} is not an Actor class; keeping the knight sword", ue::PathName(cls),
                itemPath);
        e.tries = kWeaponMaxTries;
        permanent = true;
        return nullptr;
    }
    Pin(cls);
    e.cls = cls;
    QD_INFO(kTag, "weapon: {} -> {} ({})", itemPath, ue::PathName(cls), source);
    return cls;
}

// A display-only copy of the weapon: no collision, no ticking (actor and every component), nothing beyond rendering.
// Shadow casting is left as authored. Everything is made Movable so the root can be attached to the moving avatar.
void QuietWeaponActor(SDK::AActor* a) {
    a->SetActorEnableCollision(false);
    a->SetActorTickEnabled(false);
    // K2_GetComponentsByClass returns an engine-allocated TArray the SDK container never frees: a few bytes leak per
    // weapon spawn (only on weapon changes), accepted.
    auto comps = a->K2_GetComponentsByClass(SDK::UActorComponent::StaticClass());
    for (int i = 0; i < comps.Num(); ++i) {
        SDK::UActorComponent* c = comps[i];
        if (!c || !ue::IsValid(c)) continue;
        c->SetComponentTickEnabled(false);
        if (c->IsA(SDK::USceneComponent::StaticClass()))
            static_cast<SDK::USceneComponent*>(c)->SetMobility(SDK::EComponentMobility::Movable);
        if (c->IsA(SDK::UPrimitiveComponent::StaticClass())) {
            auto* p = static_cast<SDK::UPrimitiveComponent*>(c);
            p->SetCollisionEnabled(SDK::ECollisionEnabled::NoCollision);
            p->SetGenerateOverlapEvents(false);
            p->SetSimulatePhysics(false);
            p->SetReceivesDecals(false);
            p->SetRenderCustomDepth(false);
        }
    }
}

}  // namespace

// ------------------------------------------------------------------ weapon fit API (thread-safe)

void SetLocalWeaponPath(const std::string& itemPath) {
    std::lock_guard lk(g_fitMx);
    g_localWeapon = itemPath;
}

WeaponTuneInfo DebugWeaponTuneInfo() {
    std::lock_guard lk(g_fitMx);
    WeaponTuneInfo info;
    info.path = g_localWeapon;
    info.overridden = g_fitOverridden && g_fitOverridePath == g_localWeapon;
    info.fit = info.overridden ? g_fitOverride : TableFit(g_localWeapon);
    return info;
}

void DebugSetWeaponFit(const WeaponFit& fit) {
    {
        std::lock_guard lk(g_fitMx);
        if (g_localWeapon.empty()) return;
        g_fitOverridden = true;
        g_fitOverridePath = g_localWeapon;
        g_fitOverride = fit;
    }
    g_fitVersion.fetch_add(1);
}

void DebugResetWeaponFit() {
    {
        std::lock_guard lk(g_fitMx);
        g_fitOverridden = false;
        g_fitOverridePath.clear();
    }
    g_fitVersion.fetch_add(1);
}

void DebugLogWeaponFitCpp() {
    const WeaponTuneInfo info = DebugWeaponTuneInfo();
    if (info.path.empty()) {
        QD_INFO(kTag, "weapon fit: no local weapon to print");
        return;
    }
    const WeaponFit& f = info.fit;
    QD_INFO(kTag, "weapon fit for {} -> paste into kWeaponFits (Puppet.cpp), above the \"\" entry:", info.path);
    QD_INFO(kTag, "    {{\"{}\", {{{{{:.1f}f, {:.1f}f, {:.1f}f}}, {{{:.1f}f, {:.1f}f, {:.1f}f}}, {:.2f}f}}}},",
            ShortAssetName(info.path), f.loc[0], f.loc[1], f.loc[2], f.rot[0], f.rot[1], f.rot[2], f.scale);
}

float MeshYawOffset() { return g_yawOffset.load(std::memory_order_relaxed); }
void SetMeshYawOffset(float degrees) { g_yawOffset.store(degrees, std::memory_order_relaxed); }

PuppetAssetStatus GetPuppetAssetStatus() {
    PuppetAssetStatus s;
    s.tried = g_statTried;
    s.meshOk = g_statMesh;
    s.animsOk = g_statAnims;
    return s;
}

Puppet::Puppet(uint8_t slot) : slot_(slot) {}

Puppet::~Puppet() {
    Abandon();
}

bool Puppet::IsSpawned() const {
    if (!actor_ || !world_) return false;
    if (ue::World() != world_) return false;
    return ue::IsValid(actor_);
}

bool Puppet::Spawn(const net::Vec3f& feet, float yaw) {
    if (IsSpawned()) return true;
    Abandon();
    EnsureAssets();

    SDK::UWorld* world = ue::World();
    if (!world) return false;

    const SDK::FVector loc(feet.x, feet.y, feet.z);
    const SDK::FRotator rot(0.0f, yaw + MeshYawOffset(), 0.0f);
    SDK::AActor* spawned = ue::SpawnActor(SDK::ASkeletalMeshActor::StaticClass(), loc, rot);
    if (!spawned || !spawned->IsA(SDK::ASkeletalMeshActor::StaticClass())) {
        QD_WARN(kTag, "slot {}: SpawnActor(SkeletalMeshActor) failed", slot_);
        return false;
    }
    actor_ = static_cast<SDK::ASkeletalMeshActor*>(spawned);
    world_ = world;
    actor_->SetActorEnableCollision(false);

    auto& a = A();
    skel_ = actor_->SkeletalMeshComponent;
    animated_ = false;
    if (skel_) {
        skel_->SetMobility(SDK::EComponentMobility::Movable);
        skel_->SetCollisionEnabled(SDK::ECollisionEnabled::NoCollision);
        skel_->SetGenerateOverlapEvents(false);
    }
    if (skel_ && a.mesh) {
        // Original materials, no transparency/ghost effect. Shadows stay on.
        skel_->SetSkeletalMesh(a.mesh, true);
        skel_->SetAnimationMode(SDK::EAnimationMode::AnimationSingleNode);
        animated_ = true;
        AttachToSocket(AddStaticMesh(actor_, a.helmet, true, motion::IdentityTransform()), skel_, kHelmetSocket);
        // M1 knight sword: shown until the first MsgEquip arrives, and whenever the real weapon cannot be shown.
        sword_ = AddStaticMesh(actor_, a.sword, true, motion::IdentityTransform());
        AttachToSocket(sword_, skel_, kSwordSocket);
        // visible PoseableMesh on top of the (hidden, still animating) source; moves the sword onto it.
        pose_.SetMeshForwardYaw(-MeshYawOffset());
        if (!pose_.Attach(actor_, skel_)) QD_WARN(kTag, "slot {}: procedural attacks unavailable (PoseDriver::Attach failed)", slot_);
        headShown_ = -1;
        ApplyHead();
    } else {
        // Fallback: a scaled engine cylinder standing on the feet point (cylinder is 100 cm tall, centred on its origin).
        AddStaticMesh(actor_, a.cylinder, false, motion::MakeTransform(SDK::FVector(0, 0, 90), SDK::FVector(0.6f, 0.6f, 1.8f)));
    }

    state_ = Anim::None;
    curAnim_ = nullptr;
    curLoop_ = false;
    curRate_ = 1.0f;
    attackLeft_ = 0;
    sinceAttack_ = 100.0f;
    lastAction_ = 0;
    feet_ = feet;
    yaw_ = yaw;
    QD_INFO(kTag, "slot {}: spawned at ({:.0f}, {:.0f}, {:.0f}){}", slot_, feet.x, feet.y, feet.z,
            animated_ ? "" : " [fallback]");
    if (weaponWanted_) {   // respawn (area change, world change): put the last known weapon back in the hand
        weaponRetryMs_ = 0;
        ApplyWeapon();
    }
    lightShown_ = 0;
    if (lightMask_ != 0) ApplyLights();
    return true;
}

void Puppet::Destroy() {
    DestroyWeaponActor();   // attached actors are NOT destroyed with their parent: do it explicitly
    if (IsSpawned()) {
        actor_->K2_DestroyActor();
        QD_INFO(kTag, "slot {}: destroyed", slot_);
    }
    Abandon();
}

void Puppet::Abandon() {
    // Same world still running (we only *thought* it changed): destroy the actors instead of leaking them. A different
    // world means the old one is being torn down with our actors in it; calling into them then crashed right after a
    // death reload, so they are only forgotten.
    if (world_ && ue::World() == world_) {
        DestroyWeaponActor();
        if (actor_ && ue::IsValid(actor_)) {
            actor_->K2_DestroyActor();
            QD_INFO(kTag, "slot {}: destroyed stale actor", slot_);
        }
    }
    Forget();
}

void Puppet::Forget() {
    weapon_ = nullptr;
    pose_.Forget();
    actor_ = nullptr;
    skel_ = nullptr;
    sword_ = nullptr;
    lights_.fill(nullptr);
    lightShown_ = 0;
    world_ = nullptr;
    curAnim_ = nullptr;
    animated_ = false;
    state_ = Anim::None;
    // weaponPath_ / weaponWanted_ / lightMask_ survive: the next Spawn() re-applies them.
}

SDK::AActor* Puppet::Actor() const {
    return IsSpawned() ? actor_ : nullptr;
}

// ---- held weapon

void Puppet::SetWeapon(const std::string& rawPath) {
    // The game models bare hands as /Game/Items/Weapons/NullWeapon (no visual): treat it as empty-handed (fists).
    const std::string itemPath = rawPath.find("NullWeapon") != std::string::npos ? std::string() : rawPath;
    if (weaponWanted_ && itemPath == weaponPath_) return;
    weaponWanted_ = true;
    weaponPath_ = itemPath;
    weaponDirty_ = true;
    weaponRetryMs_ = 0;
    if (IsSpawned()) ApplyWeapon();
}

void Puppet::DestroyWeaponActor() {
    if (weapon_ && ue::IsValid(weapon_)) weapon_->K2_DestroyActor();
    weapon_ = nullptr;
}

void Puppet::ShowSword(bool show) {
    if (sword_ && ue::IsValid(sword_)) sword_->SetVisibility(show, false);
}

void Puppet::ApplyWeapon() {
    weaponDirty_ = false;
    DestroyWeaponActor();
    if (!IsSpawned() || !animated_ || !skel_) return;   // the fallback cylinder has no hand to hold anything

    if (weaponPath_.empty()) {
        ShowSword(false);
        QD_INFO(kTag, "slot {}: empty-handed", slot_);
        return;
    }

    bool         permanent = false;
    SDK::UClass* cls = ResolveVisualClass(weaponPath_, permanent);
    if (!cls) {
        ShowSword(true);
        if (!permanent) {
            weaponDirty_ = true;
            weaponRetryMs_ = util::NowMs() + kWeaponRetryMs;
        }
        return;
    }

    SDK::AActor* a = ue::SpawnActor(cls, SDK::FVector(feet_.x, feet_.y, feet_.z), SDK::FRotator(0.0f, yaw_, 0.0f));
    if (!a || !ue::IsValid(a)) {
        QD_WARN(kTag, "slot {}: SpawnActor({}) failed; keeping the knight sword", slot_, ue::Name(cls));
        ShowSword(true);
        return;
    }
    weapon_ = a;
    HazardIgnoreActor(a);   // a weapon in the avatar's hand is not loot (1.6.21)
    QuietWeaponActor(a);

    SDK::USceneComponent* root = a->K2_GetRootComponent();
    SDK::USceneComponent* hand = pose_.VisibleMesh() ? pose_.VisibleMesh() : static_cast<SDK::USceneComponent*>(skel_);
    const bool attached = root && root->K2_AttachToComponent(hand, ue::MakeName(kSwordSocket), SDK::EAttachmentRule::SnapToTarget,
                                                             SDK::EAttachmentRule::SnapToTarget,
                                                             SDK::EAttachmentRule::KeepRelative, false);
    if (!attached) {
        QD_WARN(kTag, "slot {}: could not attach {} to Weapon_R; keeping the knight sword", slot_, ue::Name(cls));
        DestroyWeaponActor();
        ShowSword(true);
        return;
    }
    weaponBaseScale_[0] = root->RelativeScale3D.X;
    weaponBaseScale_[1] = root->RelativeScale3D.Y;
    weaponBaseScale_[2] = root->RelativeScale3D.Z;
    ApplyWeaponFit();
    ShowSword(false);
    QD_INFO(kTag, "slot {}: holding {} ({})", slot_, ShortAssetName(weaponPath_), ue::Name(cls));
}

void Puppet::ApplyWeaponFit() {
    weaponFitVersion_ = g_fitVersion.load();
    if (!weapon_ || !ue::IsValid(weapon_)) return;
    SDK::USceneComponent* root = weapon_->K2_GetRootComponent();
    if (!root) return;
    const WeaponFit f = FitFor(weaponPath_);
    root->K2_SetRelativeLocationAndRotation(SDK::FVector(f.loc[0], f.loc[1], f.loc[2]),
                                            SDK::FRotator(f.rot[0], f.rot[1], f.rot[2]), false, nullptr, true);
    root->SetRelativeScale3D(SDK::FVector(weaponBaseScale_[0] * f.scale, weaponBaseScale_[1] * f.scale,
                                          weaponBaseScale_[2] * f.scale));
}

void Puppet::SetTransform(const net::Vec3f& feet, float yaw) {
    if (!IsSpawned()) return;
    const SDK::FVector loc(feet.x, feet.y, feet.z);
    const SDK::FRotator rot(0.0f, yaw + MeshYawOffset(), 0.0f);
    actor_->K2_SetActorLocationAndRotation(loc, rot, false, nullptr, true);
    feet_ = feet;
    yaw_ = yaw;
}

void Puppet::Play(SDK::UAnimationAsset* anim, bool loop, float rate, bool restart) {
    if (!skel_ || !anim) return;
    if (!restart && anim == curAnim_ && loop == curLoop_) {
        if (std::fabs(rate - curRate_) > 0.05f) {
            skel_->SetPlayRate(rate);
            curRate_ = rate;
        }
        return;
    }
    if (curAnim_ && pose_.IsAttached()) pose_.BlendBase(kBlendTime);   // must run before the switch (reads the old pose)
    skel_->PlayAnimation(anim, loop);
    skel_->SetPlayRate(rate);
    curAnim_ = anim;
    curLoop_ = loop;
    curRate_ = rate;
}

void Puppet::StartAttack() {
    auto& a = A();
    if (!animated_ || state_ == Anim::Dead) return;
    if (sinceAttack_ < 0.2f) return;   // the state edge and the PlayerEvent usually both fire for one swing
    if (pose_.IsAttached()) {
        // per-weapon procedural swing layered over locomotion (walk keeps playing underneath).
        combo_ = sinceAttack_ < 1.2f ? (combo_ + 1) % 3 : 0;
        sinceAttack_ = 0;
        pose_.PlayAttack(weaponWanted_ ? weaponPath_ : std::string("/Knight/Sword"), combo_);
        return;
    }
    if (!a.attack) return;
    sinceAttack_ = 0;
    state_ = Anim::Attack;
    attackLeft_ = AnimLength(a.attack) / kAttackRate;
    Play(a.attack, false, kAttackRate, true);
}

void Puppet::TriggerAttack() {
    if (IsSpawned()) StartAttack();
}

void Puppet::Update(uint16_t actionId, float speed2D, float dt) {
    if (!IsSpawned() || !animated_) return;
    EnsureAssets();   // cheap; retries animations that failed to load during level streaming
    pose_.SetMeshForwardYaw(-MeshYawOffset());
    pose_.Tick(dt);

    // Held weapon: retry a failed load, respawn a visual that vanished, follow the debug fit sliders.
    if (weaponWanted_) {
        const uint64_t nowMs = util::NowMs();
        if (weapon_ && !ue::IsValid(weapon_)) {
            weapon_ = nullptr;
            weaponDirty_ = true;
            weaponRetryMs_ = nowMs + 2000;
        }
        if (weaponDirty_ && nowMs >= weaponRetryMs_) ApplyWeapon();
        if (weapon_ && weaponFitVersion_ != g_fitVersion.load(std::memory_order_relaxed)) ApplyWeaponFit();
    }

    auto& a = A();
    sinceAttack_ += dt;
    if (attackLeft_ > 0) attackLeft_ -= dt;

    // 3: dead -> death anim once, hold the last frame (non-looping single node stops at the end)
    if (actionId == 3) {
        if (state_ != Anim::Dead) {
            state_ = Anim::Dead;
            attackLeft_ = 0;
            pose_.StopAttack();
            if (a.death) Play(a.death, false, 1.0f, true);
        }
        lastAction_ = actionId;
        return;
    }
    if (state_ == Anim::Dead) state_ = Anim::None;   // respawned

    if (actionId == 1 && lastAction_ != 1) StartAttack();
    lastAction_ = actionId;
    if (attackLeft_ > 0 && state_ == Anim::Attack) return;   // let the swing finish, then fall back to locomotion

    // ---- locomotion state machine
    if (!(dt > 0.0f) || !std::isfinite(dt)) dt = 0.0f;
    if (!std::isfinite(speed2D) || speed2D < 0) speed2D = 0;
    smoothSpeed_ += (speed2D - smoothSpeed_) * (1.0f - std::exp(-kSpeedFilterHz * dt));
    airTime_ = actionId == 4 ? airTime_ + dt : 0.0f;
    stateTime_ += dt;
    const Anim prev = state_;

    Anim want = prev;
    if (actionId == 4 && airTime_ >= kAirDelay) {
        want = Anim::InAir;
    } else if (actionId == 2) {
        want = Anim::Walk;   // dashing: the walk cycle, fast
    } else if (prev == Anim::Walk) {
        // stay in the walk until the filtered speed is clearly low, and never flip back within kMinStateTime
        if (smoothSpeed_ < kWalkStop && stateTime_ >= kMinStateTime) want = Anim::Idle;
    } else if (prev == Anim::Idle) {
        if (smoothSpeed_ > kWalkStart && stateTime_ >= kMinStateTime) want = Anim::Walk;
    } else {
        // from in-air / attack / spawn: pick by speed right away (landing while running keeps running)
        want = std::max(smoothSpeed_, speed2D) > kWalkThreshold ? Anim::Walk : Anim::Idle;
    }
    if (want != prev) stateTime_ = 0;
    state_ = want;

    switch (want) {
        case Anim::InAir:
            Play(a.inAir, true, 1.0f);
            return;
        case Anim::Walk: {
            // one cycle for walking and running: the rate follows the speed, filtered so walk -> run ramps up
            const float target = actionId == 2 ? kDashRate : std::clamp(smoothSpeed_ / kWalkRefSpeed, 0.7f, 2.5f);
            if (prev != Anim::Walk) walkRate_ = target;
            else walkRate_ += (target - walkRate_) * (1.0f - std::exp(-kRateFilterHz * dt));
            Play(a.walk, true, walkRate_);
            return;
        }
        default:
            Play(a.idle, true, 1.0f);
            return;
    }
}

void Puppet::SetHead(int head) {
    if (head < 0 || head >= net::kLookHeads || head == head_) return;
    head_ = head;
    ApplyHead();
}

// The head is one material slot of the knight mesh (the one using a Knight_head_* material); the visible poseable copy
// gets the same material.
void Puppet::ApplyHead() {
    if (head_ < 0 || head_ == headShown_ || !skel_ || !ue::IsValid(skel_) || !animated_) return;
    SDK::UObject* mat = ue::LoadObject(HeadMaterialPath(head_));
    if (!mat || !mat->IsA(SDK::UMaterialInterface::StaticClass())) {
        QD_WARN(kTag, "slot {}: head {} material not found", slot_, head_);
        headShown_ = head_;
        return;
    }
    int index = -1;
    for (int i = 0; i < skel_->GetNumMaterials(); ++i) {
        SDK::UMaterialInterface* m = skel_->GetMaterial(i);
        if (m && ue::Name(m).rfind("Knight_head", 0) == 0) {
            index = i;
            break;
        }
    }
    if (index < 0) {
        QD_WARN(kTag, "slot {}: no head material slot on the knight mesh", slot_);
        headShown_ = head_;
        return;
    }
    auto* mi = static_cast<SDK::UMaterialInterface*>(mat);
    skel_->SetMaterial(index, mi);
    if (SDK::UPoseableMeshComponent* p = pose_.Mesh(); p && ue::IsValid(p)) p->SetMaterial(index, mi);
    headShown_ = head_;
    QD_INFO(kTag, "slot {}: head {}", slot_, head_);
}

void Puppet::SetLights(uint8_t lightMask) {
    const uint8_t masked = lightMask & net::kPlayerLightMask;
    if (masked == lightMask_ && masked == lightShown_) return;
    lightMask_ = masked;
    ApplyLights();
}

void Puppet::ApplyLights() {
    if (!IsSpawned()) return;
    uint8_t shown = 0;
    for (size_t i = 0; i < kLightSpecs.size(); ++i) {
        const bool want = (lightMask_ & kLightSpecs[i].flag) != 0;
        if (lights_[i] && !ue::IsValid(lights_[i])) lights_[i] = nullptr;
        if (want && !lights_[i]) {
            const SDK::FTransform rel = motion::MakeTransform(SDK::FVector(0.0f, 0.0f, kLightHeightCm),
                                                              SDK::FVector(1.0f, 1.0f, 1.0f));
            SDK::UActorComponent* c = actor_->AddComponentByClass(SDK::UPointLightComponent::StaticClass(), false, rel, false);
            if (c && c->IsA(SDK::UPointLightComponent::StaticClass())) {
                auto* plc = static_cast<SDK::UPointLightComponent*>(c);
                CopyLightSettings(plc, LocalEquipmentLight(i), kLightSpecs[i]);
                lights_[i] = plc;
            } else {
                QD_WARN(kTag, "slot {}: AddComponentByClass(PointLightComponent) failed", slot_);
            }
        }
        if (lights_[i]) {
            lights_[i]->SetVisibility(want, false);
            if (want) shown |= kLightSpecs[i].flag;
        }
    }
    lightShown_ = shown;
}

}  // namespace qd::sync
