// Knights' Domain: enemy projectiles and area attacks (arrows, fireballs, flame breath, puddles ...). The machine
// that runs an enemy tells the others about every actor that enemy's Blueprint spawns; they spawn the same class at
// the same place, so it is visible and can hit the players on every machine. Game thread only.
#pragma once

namespace qd::sync {

void HazardSyncInit();       // after EnemySyncInit
void HazardSyncShutdown();
// 1.6.21: a pickup actor the mod spawned for its own use (a teammate's weapon in their avatar's hand): never loot
void HazardIgnoreActor(const void* actor);

}  // namespace qd::sync
