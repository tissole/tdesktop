#include "bot_use/bot_use_peer.h"

namespace BotUse {

bool IsChannel(PeerId id) {
	return peerIsChannel(id);
}

MTPInputPeer InputPeer(const Peer &peer) {
	return peer.channel
		? MTP_inputPeerChannel(
			MTP_long(peerToChannel(peer.id).bare),
			MTP_long(peer.accessHash))
		: MTP_inputPeerChat(MTP_long(peerToChat(peer.id).bare));
}

MTPInputChannel InputChannel(const Peer &peer) {
	return MTP_inputChannel(
		MTP_long(peerToChannel(peer.id).bare),
		MTP_long(peer.accessHash));
}

} // namespace BotUse
