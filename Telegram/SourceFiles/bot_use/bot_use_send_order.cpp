#include "bot_use/bot_use_send_order.h"

#include <utility>

namespace BotUse {

uint64 SendOrderQueue::enqueue(PeerId peer) {
	const auto id = ++_nextId;
	_entries[id].peer = peer;
	_order[peer].push_back(id);
	return id;
}

void SendOrderQueue::wait(uint64 ticket, Fn<void()> proceed) {
	const auto i = _entries.find(ticket);
	if (i == _entries.end()) {
		return;
	}
	i->second.proceed = std::move(proceed);
	i->second.waited = true;
	pump(i->second.peer);
}

void SendOrderQueue::advance(uint64 ticket) {
	const auto i = _entries.find(ticket);
	if (i == _entries.end()) {
		return;
	}
	const auto peer = i->second.peer;
	_entries.erase(i);
	const auto j = _order.find(peer);
	if (j == _order.end()) {
		return;
	}
	auto &queue = j->second;
	for (auto k = queue.begin(); k != queue.end(); ++k) {
		if (*k == ticket) {
			queue.erase(k);
			break;
		}
	}
	if (queue.empty()) {
		_order.erase(peer);
	} else {
		pump(peer);
	}
}

void SendOrderQueue::pump(PeerId peer) {
	const auto i = _order.find(peer);
	if (i == _order.end() || i->second.empty()) {
		return;
	}
	const auto j = _entries.find(i->second.front());
	if (j == _entries.end() || !j->second.waited || !j->second.proceed) {
		return;
	}
	auto proceed = std::move(j->second.proceed);
	j->second.proceed = nullptr;
	proceed();
}

BotId SendOrderQueue::pickBot(
		const std::vector<BotId> &bots,
		BotId preferred) {
	auto best = BotId(0);
	auto bestLoad = 0;
	for (const auto bot : bots) {
		const auto i = _load.find(bot);
		const auto load = (i == _load.end()) ? 0 : i->second;
		if (!best
			|| load < bestLoad
			|| (load == bestLoad && bot == preferred)) {
			best = bot;
			bestLoad = load;
		}
	}
	return best ? best : preferred;
}

void SendOrderQueue::botStarted(BotId bot) {
	if (bot) {
		++_load[bot];
	}
}

void SendOrderQueue::botFinished(BotId bot) {
	const auto i = _load.find(bot);
	if (i == _load.end()) {
		return;
	}
	if (--i->second <= 0) {
		_load.erase(i);
	}
}

} // namespace BotUse
