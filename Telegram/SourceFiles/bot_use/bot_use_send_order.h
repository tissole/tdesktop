#pragma once

#include "bot_use/bot_use_types.h"
#include "data/data_peer_id.h"

#include <deque>
#include <map>
#include <vector>

namespace BotUse {

class SendOrderQueue final {
public:
	[[nodiscard]] uint64 enqueue(PeerId peer);
	void wait(uint64 ticket, Fn<void()> proceed);
	void advance(uint64 ticket);

	[[nodiscard]] BotId pickBot(
		const std::vector<BotId> &bots,
		BotId preferred);
	void botStarted(BotId bot);
	void botFinished(BotId bot);

private:
	struct Entry {
		PeerId peer;
		Fn<void()> proceed;
		bool waited = false;
	};

	void pump(PeerId peer);

	std::map<uint64, Entry> _entries;
	std::map<PeerId, std::deque<uint64>> _order;
	std::map<BotId, int> _load;
	uint64 _nextId = 0;

};

} // namespace BotUse
