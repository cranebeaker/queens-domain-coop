// QD Coop — property reflection helpers. See Reflection.h.
// Include order: SDK headers FIRST (see GameQueries.cpp for why).
#include "SDK/CoreUObject_classes.hpp"

#include "qdcoop/sync/Reflection.h"

#include "qdcoop/core/Unreal.h"

#include <string>
#include <unordered_map>

namespace qd::sync::refl {

// Field classes (FFieldClass) and script structs live for the whole process, so these caches never go stale.
Kind KindOf(const SDK::FField* f) {
    if (!f || !f->ClassPrivate) return Kind::Other;
    static std::unordered_map<const void*, Kind> cache;
    const void* key = f->ClassPrivate;
    if (auto it = cache.find(key); it != cache.end()) return it->second;
    const std::string type = ue::ToString(f->ClassPrivate->Name);
    Kind k = Kind::Other;
    if (type == "BoolProperty") k = Kind::Bool;
    else if (type == "IntProperty") k = Kind::Int;
    else if (type == "FloatProperty") k = Kind::Float;
    else if (type == "ByteProperty") k = Kind::Byte;
    else if (type == "EnumProperty") k = Kind::Enum;
    else if (type == "NameProperty") k = Kind::Name;
    else if (type == "StructProperty") k = Kind::Struct;
    else if (type == "ObjectProperty") k = Kind::Object;
    cache.emplace(key, k);
    return k;
}

bool IsVector12(const SDK::FField* f) {
    if (KindOf(f) != Kind::Struct) return false;
    auto* sp = static_cast<const SDK::FStructProperty*>(f);
    if (sp->ElementSize != 12 || !sp->Struct) return false;
    static std::unordered_map<const void*, bool> cache;
    if (auto it = cache.find(sp->Struct); it != cache.end()) return it->second;
    const std::string n = ue::Name(sp->Struct);
    const bool vec = n == "Vector" || n == "Rotator";
    cache.emplace(sp->Struct, vec);
    return vec;
}

BoolBit FindBool(const SDK::UStruct* st, std::string_view name) {
    for (; st; st = st->SuperStruct)
        for (SDK::FField* f = st->ChildProperties; f; f = f->Next) {
            if (KindOf(f) != Kind::Bool || ue::ToString(f->Name) != name) continue;
            auto* b = static_cast<SDK::FBoolProperty*>(f);
            if (!b->ByteMask) return {};
            return {static_cast<SDK::FProperty*>(f)->Offset + b->ByteOffset, b->ByteMask};
        }
    return {};
}

}  // namespace qd::sync::refl
