// Knights' Domain: startup check that the running game still has the memory layout the mod was compiled for.
//
// EngineOffsets finds the engine's addresses at run time, but the offsets of a class's variables are compiled in from
// the SDK headers. A game update that adds one variable moves the ones after it, and the mod then reads and writes the
// wrong memory (16 Dec 2026: EnemyBase_C.HP landed on TargetPlayer, a crash on the next hit). LayoutMatches() compares
// the variables the mod uses with the game's own reflection data, so an update that moves none of them keeps working.
#pragma once

namespace qd::core {

// Game thread, once, before any module starts. Logs every difference.
bool LayoutMatches();

// Tells the player co-op is off and offers the update when there is one. Returns at once.
void ReportLayoutMismatch();

}  // namespace qd::core
