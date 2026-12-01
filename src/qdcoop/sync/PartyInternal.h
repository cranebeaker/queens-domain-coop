// Knights' Domain: what the pieces of the party feature share (Party*.cpp, SharedItems.cpp, InventoryTab.cpp,
// TextChat.cpp). Not part of the public contract: other modules use Party.h. Game thread unless noted.
#pragma once
#include <cstdint>
#include <functional>
#include <map>
#include <string>
#include <vector>

#include "qdcoop/core/Core.h"
#include "qdcoop/core/Hooks.h"
#include "qdcoop/net/Protocol.h"
#include "qdcoop/ui/Overlay.h"

namespace SDK {
class UObject; class UFS_Item; class UFS_ItemData_C; class AFS_PlayerChar_C; class ACheckpoint_C; class USaveMenu_C;
}

namespace qd::sync::party {

constexpr const char* kTag = "party";
constexpr const char* kPlayerClass = "/Game/Player/FS_PlayerChar.FS_PlayerChar_C";
constexpr const char* kCoinItem = "/Game/Items/Treasure/Coins/Coin.Coin";

constexpr double kReviveSec      = 3.0;
constexpr float  kReviveFraction = 0.35f;
constexpr float  kTradeRangeCm   = 750.0f;

// ------------------------------------------------------------------ state

enum class TradeStage { None, Outgoing, Incoming, Open };
struct OfferLine { std::string path, name; int count = 0; };
struct InvLine { std::string path, name; int have = 0; };

struct Trade {
    TradeStage stage = TradeStage::None;
    uint32_t   id = 0;
    uint8_t    peer = 0xFF;
    bool       requester = false;
    std::map<std::string, int> mine;     // path -> count offered
    std::vector<OfferLine>     theirs;
    int        myVersion = 0, theirVersion = 0;
    bool       myConfirm = false, theirConfirm = false;
    bool       committing = false;       // requester: commit sent, waiting for Done
    double     openedAt = 0;
};

enum class RestStep { Idle, Travel, FindCheckpoint, OpenMenu, Press, WaitDone, Close };
struct RestJob {
    RestStep step = RestStep::Idle;
    bool     save = false;               // party save (no rest)
    uint8_t  from = 0;
    std::string locPath;
    net::Vec3f  pos;
    double   stepAt = 0;
    bool     sawResting = false;
    SDK::ACheckpoint_C* checkpoint = nullptr;
    SDK::USaveMenu_C*   menu = nullptr;  // the checkpoint's menu once it is open (checked again on every use)
};

struct State {
    bool inited = false;
    gamethread::TickerId ticker = 0;
    std::vector<hooks::HookId> hooks;

    // dev switches
    bool   downEnabled = true;
    bool   forceHold = false;

    // revive
    bool     localDowned = false;
    double   downedAt = 0;
    uint32_t downedLife = 0;             // CharacterLife() of the character that went down (a new one is not down)
    double   noReviverSince = -1;
    bool     allowKill = false;
    double   immuneUntil = 0;
    bool     downed[net::kMaxPlayers]{};
    int8_t   revivingMe = -1;            // slot that is reviving us
    double   revivingSince = 0;          // ... since (our own estimate of their progress)
    int      reviveTarget = -1;          // slot we are reviving
    double   reviveStart = 0;
    float    reviveHpAtStart = 0;
    float    reviveProgress = 0;         // 0..1, for the prompt
    int      reviveCandidate = -1;       // nearest downed teammate in reach
    // 1.6.9: a downed player can give up (hold Interact) instead of waiting for a teammate to come over: they stay
    // down until a teammate rests or saves at a checkpoint, which stands them up there (StartRest)
    bool   givenUp = false;
    double giveUpHoldSince = -1;
    float  giveUpProgress = 0;

    // rest
    uint32_t restSeq = 0;
    bool     driving = false;            // we are pressing a checkpoint menu for a party rest: not a rest of our own
    RestJob  rest;

    // trade
    Trade  trade;
    std::vector<InvLine> inv;            // tradeable items, read only while a trade is open
    double invAt = 0;
};
State& S();

// ------------------------------------------------------------------ messages (PartyCommon.cpp)

std::string NameOf(uint8_t slot);
void Send(net::MsgParty m);
void SendTo(uint8_t to, net::PartyKind kind, uint32_t id = 0, int32_t arg = 0, int32_t a = 0);
// Sends `items` as messages of `kind`/`arg` to `toSlot`, kMaxPartyItems at a time.
void SendItemsChunked(uint8_t toSlot, net::PartyKind kind, int32_t arg, const std::vector<net::PartyItem>& items);

// Gift `arg` (wire values; never renumber).
enum class GiftArg : int32_t {
    Share = 0,         // the sender got these items: everyone gets them (text = the pickup's key, may be empty)
    AskList = 1,       // friend -> host: send me the shared items I may have missed
    TopUp = 3,         // host -> friend: bring yours up to these amounts
    MyAmounts = 4,     // friend -> host: my amounts of the same items (the host brings its own up to them)
    Lowered = 5,       // friend -> host: I removed shared items in F5 > Inventory; count = what I have left
    Claim = 6,         // friend -> host: I took this pickup (text = its key)
    ClaimYours = 7,    // host -> friend: the pickup is yours, share it
    ClaimTaken = 8,    // host -> friend: someone else has it already
};
// Saved `arg` (wire values).
enum class SavedArg : int32_t { HostSaved = 0, AskSave = 1, SaveDone = 2, SaveNotNow = 3 };

// ------------------------------------------------------------------ the game's own state (PartyCommon.cpp)

// What keeps the game out of normal play, read from the game each tick (UpdateGameState).
struct GameState {
    bool noPlayer = true;      // title screen, loading
    bool uiMode = false;       // a game menu, the shop, a sign or a modal is on the screen
    const char* uiWhy = nullptr;   // which one (for the log)
    bool dialogue = false;
    bool inputLocked = false;  // move and look input both ignored (loading, a cutscene, a teleport)
    bool cutscene = false;
    bool loading = false;
    bool Busy() const { return noPlayer || uiMode || dialogue || inputLocked || cutscene || loading; }
};
// Once per tick, first thing: reads the game's state for the local player and notes a new character.
void UpdateGameState(SDK::AFS_PlayerChar_C* p);
const GameState& Game();
// The game itself is not in normal play (this tick). GameBusy adds the overlay's own windows (F5, trade, chat).
bool GameUiBusy();
bool GameBusy();
// Changes whenever the local character is a new one (a load, a reload, the title screen in between).
uint32_t CharacterLife();
// The widget is on the screen (UUserWidget::IsInViewport); false for null or stale pointers.
bool InViewport(SDK::UObject* widget);

// ------------------------------------------------------------------ inventory (PartyCommon.cpp)

// The live inventory (the active save's InventoryContents), every item data entry with a count above zero.
void ForEachItem(const std::function<void(SDK::UFS_ItemData_C* item, int count)>& fn);
// The item data asset at `path`, loaded if needed; nullptr when it is not an item.
SDK::UFS_ItemData_C* LoadItem(const std::string& path);
// The item's own (translated) name; its asset name when it has none.
std::string ItemName(const SDK::UFS_ItemData_C* item);
std::string ItemName(const std::string& path);
int  CountOf(const SDK::UFS_Item* item);
int  CountOf(const std::string& path);
// AddItemToInventory / TryConsumingItemFromInventory, marked as our own (never shared again, never a used-up key).
bool GiveItem(const std::string& path, int count);
bool TakeItem(const std::string& path, int count);
// True during our own GiveItem / TakeItem.
bool Giving();
#if QD_DEV
// AddItemToInventory as the game calls it (not marked as ours: shared as usual). Dev "party grant".
bool GrantItemAsGame(const std::string& path, int count);
#endif

// ------------------------------------------------------------------ revive (PartyRevive.cpp)

void AddReviveHooks(std::vector<hooks::HookId>& out);
void SetDowned(bool down);
void GetUp(SDK::AFS_PlayerChar_C* p);   // up where we lie, at the revive health
void StandUp(uint8_t by);
void StopReviving();
bool InteractHeld(SDK::AFS_PlayerChar_C* p);
bool LookingAt(SDK::AFS_PlayerChar_C* p, float x, float y, float z, float radius);
void TickRevive(double now);
void TickDownedView(double now);

// ------------------------------------------------------------------ checkpoints (PartyCheckpoint.cpp)

void AddCheckpointHooks(std::vector<hooks::HookId>& out);
void StartRest(const net::MsgParty& m);
void TickRest(double now);
void NoteBigMoment();
void TickAutosave(double now);
void HostSaveNow(uint8_t askedBy);

// ------------------------------------------------------------------ trading (PartyTrade.cpp)

bool TeammateNear(uint8_t slot, float cm);
void TradeReset(const char* toastKey = nullptr, ui::ToastKind kind = ui::ToastKind::Info);
void ReleaseTradeCapture();             // the trade window lets go of the input (taken again next tick if still open)
void TradeRequest(uint8_t peer);
void TradeAnswer(bool accept);
void TradeCancel();
void TradeSetCount(const std::string& path, int count);
void TradeConfirm(bool yes);
std::vector<InvLine> ReadInventory();   // tradeable items, by name
void TickTrade(double now);
void TickTradePrompt(double now);
void OnTradeMsg(const net::MsgParty& m);
void PublishTradeUi(double now);        // after the other ticks: the prompt and the trade window's data
void DrawTradeHud();                    // render thread

// ------------------------------------------------------------------ watchdogs (PartyWatchdogs.cpp)

void AddWatchdogHooks(std::vector<hooks::HookId>& out);
void TickWatchdogs(double now);
// The game's pick-up pause is on; the pickup actor it belongs to.
bool PickupPauseActive();
SDK::UObject* PickupPauseOwner();
// The pickup the local player interacted with in the last `withinSec` seconds, or nullptr.
SDK::UObject* RecentInteractPickup(double withinSec);

// ------------------------------------------------------------------ shared items (SharedItems.cpp)

void AddSharedItemHooks(std::vector<hooks::HookId>& out);
bool Shared(const SDK::UFS_ItemData_C* item, const std::string& path);
bool IsSharedItem(const std::string& path);   // an item the party shares (loads it)
void ReceiveGift(const net::MsgParty& m);
void ReceiveKeyUsed(const net::MsgParty& m);
void TickCatchUp(double now);
void TickClaims(double now);
void SharedItemsWorldChanged();   // a new character: nested consume calls of the old one are gone
// Host: the agreed amount of `path` goes down to `left` (a removal in F5 > Inventory).
void LedgerLower(const std::string& path, int left);

// ------------------------------------------------------------------ F5 > Inventory (InventoryTab.cpp)

void TickInventoryView(double now);
void MarkInventoryDirty();        // an item was added or used up: read the list again
void DrawInventoryTab();          // render thread

// ------------------------------------------------------------------ text chat (TextChat.cpp)

void AddChatLine(const std::string& who, const std::string& text, bool self);
void SendChat(std::string text);
void TickChat(double now);
void DrawChatHud();               // render thread

}  // namespace qd::sync::party
