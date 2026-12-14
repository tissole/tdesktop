#pragma once

#include "base/timer.h"
#include "base/weak_ptr.h"
#include "rpl/lifetime.h"
#include "bot_use/bot_use_peer.h"
#include "bot_use/bot_use_types.h"
#include "rpl/event_stream.h"

#include <map>
#include <memory>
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

struct DownloadPool {
	crl::time nextAllowedAt = 0;
	float64 rate = 20.;
	crl::time lastFlood = 0;
	crl::time lastRecovery = 0;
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
	void setPaused(DownloadId id, bool paused);
	void setAllPaused(bool paused);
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
		bool paused = false;
		int64 offset = 0;
		QString path;
	};

	void pump();
	[[nodiscard]] BotId pick(const Job &job) const;
	[[nodiscard]] BotId pickAuthenticating(const Job &job) const;
	[[nodiscard]] bool waitingBot(const Job &job) const;
	void scheduleWake(const Job &job);
	void fallbackJob(DownloadId id);
	void begin(DownloadId id, Job &job, BotId bot);
	void finished(DownloadId id, const Result &result);

	const not_null<Manager*> _manager;
	std::map<DownloadId, Job> _jobs;
	struct ActiveEntry {
		BotId bot = 0;
		std::unique_ptr<Download> download;
	};
	std::map<DownloadId, ActiveEntry> _active;
	std::vector<std::unique_ptr<Download>> _finished;
	Fn<void(DownloadRequest, Completion)> _fallback;
	std::map<BotId, crl::time> _cooldownUntil;
	std::map<BotId, crl::time> _lastUsed;
	std::map<MTP::DcId, std::shared_ptr<DownloadPool>> _pools;
	std::map<BotId, std::shared_ptr<DownloadPool>> _botPools;
	std::map<BotId, crl::time> _authFailedUntil;
	std::set<BotId> _authInFlight;
	base::Timer _cooldownTimer;
	rpl::lifetime _lifetime;
	rpl::event_stream<Result> _results;
	DownloadId _nextId = 0;
};

} // namespace BotUse
