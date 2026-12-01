// QD Coop — co-op runtime contract. Owns the Session and the roster; feature modules (PlayerSync, later EnemySync,
// WorldSync) subscribe to messages through this hub. Game thread only.
#pragma once
#include "qdcoop/net/Protocol.h"
#include "qdcoop/net/Session.h"

#include <array>
#include <functional>
#include <optional>
#include <string>

namespace qd::coop {

struct Member {
    bool             present = false;
    uint8_t          slot = 0;               // 0 = host
    net::PeerId      peer = net::kInvalidPeer;
    std::string      name;
    bool             isLocal = false;
};

void Init();       // creates Session from config, registers the per-frame ticker; call from core::OnReady
void Shutdown();

net::Session& Session();
bool InSession();                            // Hosting with >=1 peer, or Connected
bool IsHost();                               // true when Idle too (solo player is the authority of their own world)
int  PlayerCount();                          // members present including local, >= 1
const std::array<Member, net::kMaxPlayers>& Members();
// A member's display name; "Player <slot + 1>" when that slot is empty or has no name.
std::string MemberName(uint8_t slot);
std::optional<uint8_t> LocalSlot();
std::optional<uint8_t> SlotOf(net::PeerId peer);
bool HostKick(uint8_t slot);                 // host only: removes that player from the session (false: nothing to do)

// Local display name for the active save slot (profiles.json), falls back to the Steam persona name.
const std::string& LocalName();
void SetLocalName(const std::string& utf8);   // persists + broadcasts NameChanged

// Message routing. Handlers get the sender's slot (host-relayed messages carry the original slot inside the payload).
using Handler = std::function<void(uint8_t fromSlot, const uint8_t* data, size_t size)>;
void On(net::MsgType type, Handler handler);
void SendToHost(net::Channel ch, const std::vector<uint8_t>& bytes);           // no-op when host
void Broadcast(net::Channel ch, const std::vector<uint8_t>& bytes);            // host: to all clients; client: to host
void SendToSlot(uint8_t slot, net::Channel ch, const std::vector<uint8_t>& bytes);
// Host only: to every remote member except `exceptSlot`.
void RelayExcept(uint8_t exceptSlot, net::Channel ch, const std::vector<uint8_t>& bytes);

// The usual prologue of a message that names its sender in `slotField` and that the host passes on. Host: only from a
// client; the verified sender is written over whatever the client claimed, and (relay) the message goes on to the
// other clients. Client: only from the host, and never our own message echoed back. False: drop the message.
template <class M>
bool AcceptRelayed(uint8_t fromSlot, M& m, uint8_t M::*slotField, net::Channel ch, bool relay = true) {
    if (IsHost()) {
        if (fromSlot == 0 || fromSlot >= net::kMaxPlayers) return false;
        m.*slotField = fromSlot;
        if (relay) RelayExcept(fromSlot, ch, net::Encode(m));
        return true;
    }
    if (fromSlot != 0 || m.*slotField >= net::kMaxPlayers) return false;
    const auto local = LocalSlot();
    return !(local && *local == m.*slotField);
}

// Lifecycle notifications for feature modules.
std::function<void()>& OnSessionStarted();
std::function<void()>& OnSessionEnded();
void AddMemberListener(std::function<void(const Member&, bool joined)> fn);

#if QD_DEV
// Dev console "join <ip>:<port>": join a host over UDP (the lab boots both copies at once and joins when the host is in
// its world). False when the transport is not UDP or the session is not up yet.
bool DevJoinUdp(const std::string& ip, uint16_t port);
#endif

}  // namespace qd::coop
