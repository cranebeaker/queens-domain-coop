// QD Coop — transport contract.
#pragma once
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace qd::net {

// SteamID64 for the Steam transport; for UDP: (0x7F00'0000'0000'0000 | (ipv4 << 16) | port).
using PeerId = uint64_t;
constexpr PeerId kInvalidPeer = 0;

// Largest payload Send() takes per channel. Unreliable stays under a typical path MTU (no IP fragmentation); the
// reliable limit is what both transports can queue as one message.
constexpr size_t kMaxUnreliablePayload = 1100;
constexpr size_t kMaxReliablePayload = 64 * 1024;
// One byte both transports send to open a session with a peer (Steam: so the session auto-accepts). It equals
// MsgType::Heartbeat (250), which Session consumes, so it never reaches the game code.
constexpr uint8_t kProbeByte = 250;

enum class Channel : uint8_t {
    Reliable   = 0,  // ordered + reliable
    Unreliable = 1,  // latest-wins state snapshots
};

struct Packet {
    PeerId               from = kInvalidPeer;
    Channel              channel = Channel::Reliable;
    std::vector<uint8_t> data;
};

class ITransport {
public:
    virtual ~ITransport() = default;

    virtual bool   Init() = 0;
    virtual void   Shutdown() = 0;
    // Thread: game thread only. Returns false if the payload was rejected (too big, peer closed, not initialized).
    // Max payload: kMaxUnreliablePayload on Unreliable, kMaxReliablePayload on Reliable.
    virtual bool   Send(PeerId to, Channel ch, const void* data, size_t size) = 0;
    // Thread: game thread. Appends every received packet since the last call.
    virtual void   Poll(std::vector<Packet>& out) = 0;
    // Make sure a session with this peer exists / is accepted (Steam: pre-send so the session auto-accepts).
    virtual void   OpenPeer(PeerId peer) = 0;
    virtual void   ClosePeer(PeerId peer) = 0;
    virtual PeerId LocalId() const = 0;
    // Round-trip estimate in ms, or -1 if unknown.
    virtual int    PingMs(PeerId peer) const = 0;
};

std::unique_ptr<ITransport> CreateSteamTransport();
// Dev transport for two game instances on one PC. listenPort 0 = pick an ephemeral port.
std::unique_ptr<ITransport> CreateUdpTransport(uint16_t listenPort);
// Builds the synthetic PeerId the UDP transport uses for host:port.
PeerId MakeUdpPeerId(const std::string& ipv4, uint16_t port);

}  // namespace qd::net
