// QD Coop — difficulty (the host's enemy HP / damage scaling, see config::Scaling). Implemented in EnemyScaling.cpp;
// kept apart from EnemySync.h so the menus need nothing else from enemy sync. Game thread unless noted.
#pragma once

namespace qd::sync {

// Call after the host changes the difficulty: the new values go to everyone and the host's own enemies follow.
void DifficultyChanged();
// What is in effect here (a client: what the host sent; solo: shown for 2 players).
struct DifficultyInfo { bool inSession = false, isHost = true; int players = 1; float normal = 1, elite = 1, boss = 1, damage = 1; };
DifficultyInfo GetDifficultyInfo();

}  // namespace qd::sync
