// QD Coop — small game-state queries that need SDK headers, kept out of SDK-free modules. Game thread only.
#pragma once
#include <string>
#include <string_view>

namespace SDK {
class UObject; class AFS_PlayerChar_C; class UFS_SaveSlot_C; class UTitleScreenUI_C;
}

namespace qd::sync {

// UFS_GameInstance_C::GetActiveSaveSlotIndex() through reflection. -1 when there is no FS game instance / function.
int QueryActiveSaveSlot();

// The game's player character class (FS_PlayerChar_C).
bool IsFsPlayer(const SDK::UObject* o);
// The local FS_PlayerChar_C, or nullptr (title screen, loading).
SDK::AFS_PlayerChar_C* LocalPlayer();

// The active save slot, or nullptr (title screen, a map loading, no FS game instance).
SDK::UFS_SaveSlot_C* ActiveSave();

// SaveFunctions_C's default object (the game's save library), or nullptr.
SDK::UObject* SaveFunctions();
// The game's own save of the active save to disk (what a checkpoint does). False when the library is not there.
bool SaveGameToDisk(SDK::UObject* worldContext);

// The title screen's menu once Play Game exists, or nullptr. Cached; always nullptr while a player character exists
// (in game), so it costs nothing during play.
SDK::UTitleScreenUI_C* TitleScreen();

// "/Game/Items/Foo/Bar_Data.Bar_Data" -> "Bar_Data": an asset path's last part, for logs and fallbacks.
std::string ShortAssetName(std::string_view path);

}  // namespace qd::sync
