// QD Coop — small helpers over the engine's property reflection (FField / FProperty), shared by BossSync's call
// marshalling and EnemySync's per-class flag lookups. The type of a field is decided once per field class (and the
// shape of a struct once per struct), so walking a function's parameters builds no strings. Game thread only.
// Include after the SDK headers.
#pragma once
#include <cstdint>
#include <string_view>

namespace SDK { class FField; class UStruct; }

namespace qd::sync::refl {

enum class Kind : uint8_t { Other, Bool, Int, Float, Byte, Enum, Name, Struct, Object };

// What kind of property `f` is (by its field class: BoolProperty, IntProperty, ...). Other for anything else.
Kind KindOf(const SDK::FField* f);

// A StructProperty holding an FVector or FRotator (12 bytes of floats).
bool IsVector12(const SDK::FField* f);

// A bool property: the byte to test and its bit. offset < 0 = not found.
struct BoolBit { int32_t offset = -1; uint8_t mask = 0; };
// The bool property `name` declared on `st` or one of its super structs.
BoolBit FindBool(const SDK::UStruct* st, std::string_view name);

}  // namespace qd::sync::refl
