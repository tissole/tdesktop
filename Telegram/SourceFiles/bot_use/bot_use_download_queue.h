#pragma once

#include "base/weak_ptr.h"
#include "bot_use/bot_use_peer.h"
#include "bot_use/bot_use_types.h"
#include "rpl/event_stream.h"

#include <map>
#include <set>
#include <vector>

namespace BotUse {

class Download;
class Manager;

using DownloadId = uint64;

struct DownloadRequest {
	Peer peer;
	MsgId id;
	QString folder;
};

class DownloadQueue final : public base::has_weak_ptr {
public:
	explicit DownloadQueue(not_null<Manager*> manager);
	~DownloadQueue();

	[[nodiscard]] DownloadId enqueue(
		DownloadRequest request,
		Completion progress,
		Completion done);
	void cancel(DownloadId id);
	void cancelBot(BotId bot);
	void finish();

	void setFallback(Fn<void(DownloadRequest, Completion)> fallback);
	[[nodiscard]] rpl::producer<Result> results() const;

private:
	struct Job {
		DownloadRequest request;
		Completion progress;
		Completion done;
		std::set<BotId> tried;
		bool running = false;
	};

	void pump();
	[[nodiscard]] BotId pick(const Job &job) const;
	void begin(DownloadId id, Job &job, BotId bot);
	void finished(DownloadId id, const Result &result);

	const not_null<Manager*> _manager;
	std::map<DownloadId, Job> _jobs;
	std::map<BotId, std::pair<DownloadId, std::unique_ptr<Download>>> _active;
	std::vector<std::unique_ptr<Download>> _finished;
	Fn<void(DownloadRequest, Completion)> _fallback;
	rpl::event_stream<Result> _results;
	DownloadId _nextId = 0;
};

} // namespace BotUse
