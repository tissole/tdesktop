#include "bot_use/bot_use_download_queue.h"

#include "bot_use/bot_use_download.h"
#include "bot_use/bot_use_manager.h"
#include "crl/crl.h"

namespace BotUse {

DownloadQueue::DownloadQueue(not_null<Manager*> manager) : _manager(manager) {
}

DownloadQueue::~DownloadQueue() = default;

DownloadId DownloadQueue::enqueue(
		DownloadRequest request,
		Completion progress,
		Completion done) {
	const auto id = ++_nextId;
	auto &job = _jobs[id];
	job.request = std::move(request);
	job.progress = std::move(progress);
	job.done = std::move(done);
	pump();
	return id;
}

void DownloadQueue::cancel(DownloadId id) {
	const auto i = _jobs.find(id);
	if (i == _jobs.end()) {
		return;
	}
	auto job = std::move(i->second);
	_jobs.erase(i);
	auto download = std::unique_ptr<Download>();
	for (auto &[bot, entry] : _active) {
		if (entry.first == id) {
			download = std::move(entry.second);
			_active.erase(bot);
			break;
		}
	}
	auto result = Result();
	result.state = OperationState::Cancelled;
	result.peer = job.request.peer.id;
	_results.fire_copy(result);
	if (const auto done = std::move(job.done)) {
		done(result);
	}
	if (download) {
		download->cancel();
	}
	pump();
}

void DownloadQueue::cancelBot(BotId bot) {
	const auto i = _active.find(bot);
	if (i != _active.end()) {
		cancel(i->second.first);
	}
}

void DownloadQueue::finish() {
	auto active = std::move(_active);
	_active.clear();
	auto jobs = std::move(_jobs);
	_jobs.clear();
	_fallback = nullptr;
	for (auto &[bot, entry] : active) {
		if (const auto download = entry.second.get()) {
			download->cancel();
		}
	}
	active.clear();
	for (auto &[id, job] : jobs) {
		const auto done = std::move(job.done);
		if (!done) {
			continue;
		}
		auto result = Result();
		result.state = OperationState::Cancelled;
		result.peer = job.request.peer.id;
		done(result);
	}
}

void DownloadQueue::setFallback(Fn<void(DownloadRequest, Completion)> fallback) {
	_fallback = std::move(fallback);
}

rpl::producer<Result> DownloadQueue::results() const {
	return _results.events();
}

BotId DownloadQueue::pick(const Job &job) const {
	for (const auto &info : _manager->bots()) {
		if (info.state != State::Ready
			|| job.tried.contains(info.id)
			|| _active.contains(info.id)) {
			continue;
		}
		return info.id;
	}
	return 0;
}

void DownloadQueue::pump() {
	auto ids = std::vector<DownloadId>();
	for (const auto &[id, job] : _jobs) {
		if (!job.running) {
			ids.push_back(id);
		}
	}
	for (const auto id : ids) {
		const auto i = _jobs.find(id);
		if (i == _jobs.end() || i->second.running) {
			continue;
		}
		const auto bot = pick(i->second);
		if (!bot) {
			continue;
		}
		i->second.running = true;
		begin(id, i->second, bot);
	}
}

void DownloadQueue::begin(DownloadId id, Job &job, BotId bot) {
	job.tried.emplace(bot);
	const auto client = _manager->client(bot);
	if (!client) {
		job.running = false;
		pump();
		return;
	}
	auto download = std::make_unique<Download>(
		client,
		job.request.peer,
		job.request.id,
		job.request.folder);
	const auto raw = download.get();
	_active.emplace(bot, std::make_pair(id, std::move(download)));
	raw->start(
		crl::guard(this, [=](const Result &result) {
			const auto i = _jobs.find(id);
			if (i != _jobs.end() && i->second.progress) {
				i->second.progress(result);
			}
		}),
		crl::guard(this, [=](const Result &result) {
			finished(id, result);
		}));
}

void DownloadQueue::finished(DownloadId id, const Result &result) {
	if (const auto active = _active.find(result.bot); active != _active.end()) {
		_finished.push_back(std::move(active->second.second));
		_active.erase(active);
		if (_finished.size() == 1) {
			crl::on_main(this, [=] { _finished.clear(); });
		}
	}
	const auto i = _jobs.find(id);
	if (i == _jobs.end()) {
		pump();
		return;
	} else if (result.state == OperationState::Completed) {
		auto job = std::move(i->second);
		_jobs.erase(i);
		_results.fire_copy(result);
		if (const auto done = std::move(job.done)) {
			done(result);
		}
		pump();
		return;
	}
	auto &job = i->second;
	job.running = false;
	job.tried.emplace(result.bot);
	if (pick(job)) {
		pump();
		return;
	}
	auto moved = std::move(job);
	_jobs.erase(i);
	auto request = std::move(moved.request);
	const auto done = std::move(moved.done);
	const auto fallback = _fallback;
	if (fallback) {
		fallback(std::move(request), crl::guard(this, [=](const Result &result) {
			_results.fire_copy(result);
			if (done) {
				done(result);
			}
		}));
	} else {
		_results.fire_copy(result);
		if (done) {
			done(result);
		}
	}
	pump();
}

} // namespace BotUse
