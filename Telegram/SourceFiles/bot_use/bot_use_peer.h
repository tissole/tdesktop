#pragma once

#include "data/data_peer_id.h"

namespace BotUse {

struct Peer {
	PeerId id;
	bool channel = false;
	uint64 accessHash = 0;

	friend bool operator==(Peer, Peer) = default;
};

[[nodiscard]] bool IsChannel(PeerId id);
[[nodiscard]] MTPInputPeer InputPeer(const Peer &peer);
[[nodiscard]] MTPInputChannel InputChannel(const Peer &peer);

} // namespace BotUse
