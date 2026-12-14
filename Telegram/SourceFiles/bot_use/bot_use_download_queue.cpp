#include "bot_use/bot_use_download_queue.h"

#include "bot_use/bot_use_download.h"
#include "bot_use/bot_use_manager.h"
#include "logs.h"
#include "settings.h"

#include <algorithm>
#include <limits>
#include <tuple>
#include "crl/crl.h"

namespace BotUse {

DownloadQueue::DownloadQueue(not_null<Manager*> manager)
: _manager(manager)
, _cooldownTimer([=] { pump(); }) {
	_manager->changes() | rpl::on_next([=] { pump(); }, _lifetime);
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
	LOG(("BOTDL enqueue id=%1 peer=%2 msg=%3").arg(id).arg(job.request.peer.id.value).arg(job.request.id.bare));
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
	if (const auto active = _active.find(id); active != _active.end()) {
		download = std::move(active->second.download);
		_active.erase(active);
	}
	if (download) {
		download->cancel();
	}
	auto result = Result();
	result.state = OperationState::Cancelled;
	result.peer = job.request.peer.id;
	result.path = download ? download->path() : QString();
	result.downloaded = download ? download->downloaded() : 0;
	result.total = download ? download->total() : 0;
	_results.fire_copy(result);
	if (const auto done = std::move(job.done)) {
		done(result);
	}
	pump();
}

void DownloadQueue::setPaused(DownloadId id, bool paused) {
	const auto i = _jobs.find(id);
	if (i == _jobs.end()) {
		return;
	}
	i->second.paused = paused;
	if (const auto active = _active.find(id); active != _active.end()) {
		active->second.download->setPaused(paused);
	}
}

void DownloadQueue::setAllPaused(bool paused) {
	for (auto &[id, job] : _jobs) {
		job.paused = paused;
	}
	for (auto &[bot, entry] : _active) {
		entry.download->setPaused(paused);
	}
}

void DownloadQueue::cancelBot(BotId bot) {
	for (auto &[id, entry] : _active) {
		if (entry.bot == bot) {
			cancel(id);
			break;
		}
	}
}

void DownloadQueue::finish() {
	auto active = std::move(_active);
	_active.clear();
	auto jobs = std::move(_jobs);
	_jobs.clear();
	_fallback = nullptr;
	auto captured = std::map<DownloadId, std::tuple<QString, int64, int64>>();
	for (auto &[id, entry] : active) {
		if (const auto download = entry.download.get()) {
			captured[id] = { download->path(), download->downloaded(), download->total() };
		}
	}
	for (auto &[bot, entry] : active) {
		if (const auto download = entry.download.get()) {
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
		if (const auto c = captured.find(id); c != captured.end()) {
			result.path = std::get<0>(c->second);
			result.downloaded = std::get<1>(c->second);
			result.total = std::get<2>(c->second);
		}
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
	const auto now = crl::now();
	auto counts = std::map<BotId, int>();
	for (const auto &[id, entry] : _active) {
		++counts[entry.bot];
	}
	auto best = BotId(0);
	auto bestCount = std::numeric_limits<int>::max();
	auto bestUsed = crl::time(0);
	for (const auto &info : _manager->bots()) {
		if (info.state != State::Ready
			|| job.tried.contains(info.id)) {
			continue;
		}
		const auto i = _cooldownUntil.find(info.id);
		if (i != _cooldownUntil.end() && i->second > now) {
			continue;
		}
		const auto count = counts[info.id];
		const auto usedIt = _lastUsed.find(info.id);
		const auto used = usedIt != _lastUsed.end() ? usedIt->second : crl::time(0);
		if (!best || count < bestCount
			|| (count == bestCount && used < bestUsed)) {
			best = info.id;
			bestCount = count;
			bestUsed = used;
		}
	}
	return best;
}

BotId DownloadQueue::pickAuthenticating(const Job &job) const {
	const auto now = crl::now();
	for (const auto &info : _manager->bots()) {
		if (!info.userId
			|| info.state == State::Unconfigured
			|| info.state == State::NeedsAuthentication
			|| info.state == State::ConfigurationError
			|| info.state == State::Authenticating
			|| info.state == State::Ready
			|| job.tried.contains(info.id)
			|| _authInFlight.contains(info.id)) {
			continue;
		}
		if (const auto failed = _authFailedUntil.find(info.id);
			failed != _authFailedUntil.end() && failed->second > now) {
			continue;
		}
		return info.id;
	}
	return 0;
}

bool DownloadQueue::waitingBot(const Job &job) const {
	for (const auto &info : _manager->bots()) {
		if (!info.userId
			|| info.state == State::Unconfigured
			|| info.state == State::NeedsAuthentication
			|| info.state == State::ConfigurationError
			|| job.tried.contains(info.id)) {
			continue;
		}
		return true;
	}
	return false;
}

void DownloadQueue::scheduleWake(const Job &job) {
	const auto now = crl::now();
	auto wake = crl::time(0);
	for (const auto &info : _manager->bots()) {
		if (job.tried.contains(info.id)) {
			continue;
		}
		for (const auto *map : { &_cooldownUntil, &_authFailedUntil }) {
			if (const auto i = map->find(info.id);
					i != map->end() && i->second > now) {
				wake = wake ? std::min(wake, i->second) : i->second;
			}
		}
	}
	if (wake) {
		_cooldownTimer.callOnce(wake - now);
	}
}

void DownloadQueue::fallbackJob(DownloadId id) {
	const auto i = _jobs.find(id);
	if (i == _jobs.end()) {
		return;
	}
	auto moved = std::move(i->second);
	_jobs.erase(i);
	const auto peerId = moved.request.peer.id;
	const auto triedCount = int(moved.tried.size());
	auto request = std::move(moved.request);
	const auto done = std::move(moved.done);
	const auto fallback = _fallback;
	LOG(("BOTDL fallback id=%1 peer=%2 tried=%3").arg(id).arg(peerId.value).arg(triedCount));
	if (fallback) {
		fallback(std::move(request), crl::guard(this, [=](const Result &result) {
			_results.fire_copy(result);
			if (done) {
				done(result);
			}
		}));
	} else {
		auto result = Result();
		result.state = OperationState::Failed;
		result.error = { u"BOT_ALL_BOTS_EXHAUSTED"_q };
		result.peer = peerId;
		_results.fire_copy(result);
		if (done) {
			done(result);
		}
	}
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
			const auto authBot = pickAuthenticating(i->second);
			if (authBot && !_authInFlight.contains(authBot)) {
				LOG(("BOTDL pump id=%1 auth bot=%2").arg(id).arg(authBot));
				_authInFlight.emplace(authBot);
				const auto authOp = _manager->authenticate(authBot, [=](const Result &result) {
					const auto bot = result.bot ? result.bot : authBot;
					_authInFlight.erase(bot);
					LOG(("BOTDL auth done bot=%1 state=%2 error=%3").arg(bot).arg(int(result.state)).arg(result.error.type));
					if (result.state != OperationState::Completed) {
						_authFailedUntil[bot] = crl::now() + crl::time(30000);
					}
					pump();
				});
				(void)authOp;
			} else if (waitingBot(i->second)) {
				LOG(("BOTDL pump id=%1 wait").arg(id));
				scheduleWake(i->second);
			} else {
				fallbackJob(id);
			}
			continue;
		}
		LOG(("BOTDL pump id=%1 begin bot=%2").arg(id).arg(bot));
		i->second.running = true;
		begin(id, i->second, bot);
	}
}

void DownloadQueue::begin(DownloadId id, Job &job, BotId bot) {
	job.tried.emplace(bot);
	_lastUsed[bot] = crl::now();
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
		job.request.folder,
		job.offset,
		job.path,
		[this](MTP::DcId dcId) {
			auto &pool = _pools[dcId];
			if (!pool) {
				pool = std::make_shared<DownloadPool>();
				const auto learned = GetEnhancedInt(
					u"net_download_bot_dc_"_q + QString::number(dcId));
				pool->rate = learned > 0
					? std::min(float64(learned) / 1048576., 20.)
					: 20.;
			}
			return pool;
		}, [this, bot](BotId botId) {
			auto &pool = _botPools[botId];
			if (!pool) {
				pool = std::make_shared<DownloadPool>();
				pool->rate = 32.;
			}
			return pool;
		});
	if (job.paused) {
		download->setPaused(true);
	}
	const auto raw = download.get();
	_active.emplace(id, ActiveEntry{ bot, std::move(download) });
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
	if (const auto active = _active.find(id); active != _active.end()) {
		_finished.push_back(std::move(active->second.download));
		_active.erase(active);
		if (const auto jobIt = _jobs.find(id);
			jobIt != _jobs.end() && result.uploaded > 0) {
			jobIt->second.offset = result.uploaded;
			jobIt->second.path = result.path;
		}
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
	LOG(("BOTDL finished id=%1 bot=%2 state=%3 error=%4/%5 retryAfter=%6 uploaded=%7 downloaded=%8 total=%9").arg(id).arg(result.bot).arg(int(result.state)).arg(result.error.type).arg(result.error.code).arg(result.error.retryAfter).arg(result.uploaded).arg(result.downloaded).arg(result.total));
	const auto rotate = _manager->option(
		Settings::Option::RotateDownloadsOnFlood);
	const auto flood = result.error.type.startsWith(u"FLOOD_WAIT_"_q)
		|| result.error.type.startsWith(u"FLOOD_PREMIUM_WAIT_"_q);
	if (rotate && flood && result.error.retryAfter > 0) {
		_cooldownUntil[result.bot] = crl::now()
			+ crl::time(result.error.retryAfter) * 1000;
		_cooldownTimer.callOnce(
			crl::time(result.error.retryAfter) * 1000);
	}
	pump();
}

} // namespace BotUse
