#include "bot_use/bot_use_download.h"
#include "bot_use/bot_use_download_queue.h"

#include "bot_use/bot_use_client.h"
#include "core/file_utilities.h"
#include "logs.h"
#include "settings.h"
#include "core/enhanced_settings.h"
#include <cmath>
#include "base/call_delayed.h"
#include "mtproto/core_types.h"
#include "mtproto/facade.h"
#include "mtproto/sender.h"

#include <QtCore/QDir>
#include <QtCore/QFileInfo>

namespace BotUse {
namespace {

constexpr auto kChunkSize = 1024 * 1024;
constexpr auto kPerSessionWindow = 12;
constexpr auto kMaxSessions = 6;
constexpr auto kMaxRefreshes = 2;
constexpr auto kMaxRetries = 3;
constexpr auto kMaxConsecutiveTimeouts = 3;
constexpr auto kRotateFloodThreshold = 5;

[[nodiscard]] QString SanitizeName(QString name) {
	for (auto &ch : name) {
		if (ch == u'/' || ch == u'\\' || ch == u':' || ch.unicode() < 32) {
			ch = u'_';
		}
	}
	return name;
}

[[nodiscard]] QString ExtensionForMime(const QString &mime) {
	if (mime == u"image/jpeg"_q) { return u"jpg"_q; }
	if (mime == u"image/png"_q) { return u"png"_q; }
	if (mime == u"image/webp"_q) { return u"webp"_q; }
	if (mime == u"image/gif"_q) { return u"gif"_q; }
	if (mime == u"video/mp4"_q) { return u"mp4"_q; }
	if (mime == u"video/webm"_q) { return u"webm"_q; }
	if (mime == u"audio/mpeg"_q) { return u"mp3"_q; }
	if (mime == u"audio/ogg"_q) { return u"ogg"_q; }
	if (mime == u"application/pdf"_q) { return u"pdf"_q; }
	if (mime == u"application/zip"_q) { return u"zip"_q; }
	return QString();
}

} // namespace

Download::Download(
	not_null<Client*> client,
	Peer peer,
	MsgId id,
	QString folder,
	int64 resumeOffset,
	QString resumePath,
	std::function<std::shared_ptr<DownloadPool>(MTP::DcId)> poolForDc,
	std::function<std::shared_ptr<DownloadPool>(BotId)> botPoolForBot)
: _client(client)
, _peer(peer)
, _id(id)
, _folder(std::move(folder))
, _offset(resumeOffset)
, _resumePath(std::move(resumePath))
, _poolForDc(std::move(poolForDc))
, _botPoolForBot(std::move(botPoolForBot)) {
	_nextOffset = _offset;
	_downloaded = _offset;
	_sessionInFlight.assign(_sessions, 0);
}

Download::~Download() = default;

BotId Download::bot() const {
	return _client->record().info.id;
}

PeerId Download::peer() const {
	return _peer.id;
}

bool Download::active() const {
	return _active;
}

void Download::start(Completion progress, Completion done) {
	if (_active) {
		return;
	}
	_progress = std::move(progress);
	_done = std::move(done);
	_active = true;
	requestMessage();
}

void Download::cancel() {
	if (!_active) {
		return;
	}
	finish(OperationState::Cancelled);
}

void Download::setPaused(bool paused) {
	if (!_active || _paused == paused) {
		return;
	}
	_paused = paused;
	if (_paused) {
		report(OperationState::Waiting);
	} else {
		report(OperationState::Running);
		if (_location) {
			pumpParts();
		} else {
			requestMessage();
		}
	}
}

void Download::requestMessage() {
	_client->fetchMessage(
		_peer,
		_id,
		crl::guard(this, [=](const MTPmessages_Messages &result) {
			messageReceived(result);
		}),
		crl::guard(this, [=](const MTP::Error &error) {
			partFailed(_offset, error);
		}));
}

void Download::messageReceived(const MTPmessages_Messages &result) {
	auto values = std::vector<MTPMessage>();
	result.match(
		[&](const MTPDmessages_messagesNotModified &) {
		},
		[&](const auto &data) {
			values.assign(data.vmessages().v.begin(), data.vmessages().v.end());
		});
	if (values.empty()) {
		finish(OperationState::Failed, { u"MESSAGE_NOT_FOUND"_q });
		return;
	}
	extract(values.front());
}

void Download::extract(const MTPMessage &message) {
	if (message.type() != mtpc_message) {
		finish(OperationState::Failed, { u"MESSAGE_NOT_FOUND"_q });
		return;
	}
	const auto &data = message.c_message();
	const auto media = data.vmedia();
	if (!media) {
		finish(OperationState::Failed, { u"MEDIA_EMPTY"_q });
		return;
	}
	media->match(
		[&](const MTPDmessageMediaPhoto &media) {
			if (media.vttl_seconds()) {
				finish(OperationState::Failed, { u"MEDIA_TTL"_q });
				return;
			}
			const auto photo = media.vphoto();
			if (!photo) {
				finish(OperationState::Failed, { u"MEDIA_EMPTY"_q });
				return;
			}
			photo->match(
				[&](const MTPDphoto &photo) {
					extract(photo);
				},
				[&](const MTPDphotoEmpty &) {
					finish(OperationState::Failed, { u"MEDIA_EMPTY"_q });
				});
		},
		[&](const MTPDmessageMediaDocument &media) {
			if (media.vttl_seconds()) {
				finish(OperationState::Failed, { u"MEDIA_TTL"_q });
				return;
			}
			const auto document = media.vdocument();
			if (!document) {
				finish(OperationState::Failed, { u"MEDIA_EMPTY"_q });
				return;
			}
			document->match(
				[&](const MTPDdocument &document) {
					extract(document);
				},
				[&](const MTPDdocumentEmpty &) {
					finish(OperationState::Failed, { u"MEDIA_EMPTY"_q });
				});
		},
		[&](const auto &) {
			finish(OperationState::Failed, { u"MEDIA_INVALID"_q });
		});
}

void Download::extract(const MTPDphoto &photo) {
	auto size = int64();
	auto thumb = QString();
	for (const auto &entry : photo.vsizes().v) {
		entry.match(
			[&](const MTPDphotoSize &data) {
				if (int64(data.vsize().v) > size) {
					size = data.vsize().v;
					thumb = qs(data.vtype());
				}
			},
			[&](const MTPDphotoSizeProgressive &data) {
				if (data.vsizes().v.empty()) {
					return;
				}
				const auto last = int64(data.vsizes().v.back().v);
				if (last > size) {
					size = last;
					thumb = qs(data.vtype());
				}
			},
			[&](const auto &) {
			});
	}
	if (size <= 0 || thumb.isEmpty()) {
		finish(OperationState::Failed, { u"MEDIA_INVALID"_q });
		return;
	}
	_dc = photo.vdc_id().v;
	_total = size;
	_name = QFileInfo(filedialogDefaultName(
		u"photo"_q,
		u".jpg"_q,
		_folder)).fileName();
	_location = MTP_inputPhotoFileLocation(
		MTP_long(photo.vid().v),
		MTP_long(photo.vaccess_hash().v),
		MTP_bytes(photo.vfile_reference().v),
		MTP_string(thumb));
	if (!prepareFile()) {
		return;
	}
	pumpParts();
}

void Download::extract(const MTPDdocument &document) {
	auto name = QString();
	for (const auto &attribute : document.vattributes().v) {
		attribute.match(
			[&](const MTPDdocumentAttributeFilename &data) {
				name = qs(data.vfile_name());
			},
			[&](const auto &) {
			});
	}
	if (name.isEmpty()) {
		const auto extension = ExtensionForMime(qs(document.vmime_type()));
		name = extension.isEmpty()
			? u"file"_q
			: (u"file."_q + extension);
	}
	_dc = document.vdc_id().v;
	_total = document.vsize().v;
	_name = SanitizeName(name);
	_location = MTP_inputDocumentFileLocation(
		MTP_long(document.vid().v),
		MTP_long(document.vaccess_hash().v),
		MTP_bytes(document.vfile_reference().v),
		MTP_string(QString()));
	if (!prepareFile()) {
		return;
	}
	pumpParts();
}

bool Download::prepareFile() {
	if (_file.isOpen()) {
		return true;
	} else if (_dc <= 0 || !_location) {
		finish(OperationState::Failed, { u"MEDIA_INVALID"_q });
		return false;
	}
	if (!_resumePath.isEmpty() && _offset > 0) {
		const auto info = QFileInfo(_resumePath);
		const auto sequential = info.size() == _offset;
		const auto ranged = info.size() == _total;
		if (sequential || ranged) {
			_path = _resumePath;
			_file.setFileName(_path);
			const auto mode = sequential && !ranged
				? QIODevice::Append
				: QIODevice::ReadWrite;
			if (!_file.open(mode)) {
				finish(OperationState::Failed, { u"FILE_OPEN_FAILED"_q });
				return false;
			}
			return true;
		}
		_offset = 0;
		_downloaded = 0;
		_nextOffset = 0;
	}
	QDir().mkpath(_folder);
	_path = choosePath();
	_file.setFileName(_path);
	if (!_file.open(QIODevice::WriteOnly)) {
		finish(OperationState::Failed, { u"FILE_OPEN_FAILED"_q });
		return false;
	}
	if (_total > 0 && !_file.resize(_total)) {
		finish(OperationState::Failed, { u"FILE_OPEN_FAILED"_q });
		return false;
	}
	return true;
}

QString Download::choosePath() const {
	const auto folder = QDir(_folder);
	auto info = QFileInfo(folder.filePath(_name));
	if (!info.exists()) {
		return info.absoluteFilePath();
	}
	const auto stem = info.completeBaseName();
	const auto suffix = info.suffix();
	for (auto i = 1; i != 1000; ++i) {
		auto name = stem + u" ("_q + QString::number(i) + u")"_q;
		if (!suffix.isEmpty()) {
			name = name + u'.' + suffix;
		}
		auto next = QFileInfo(folder.filePath(name));
		if (!next.exists()) {
			return next.absoluteFilePath();
		}
	}
	return info.absoluteFilePath();
}

MTP::ShiftedDcId Download::shiftedDc(int sessionIndex) const {
	return MTP::downloadDcId(_dc, sessionIndex);
}

int Download::pickSession() {
	auto best = -1;
	auto bestCount = kPerSessionWindow;
	for (auto i = 0; i != _sessions; ++i) {
		const auto count = (i < int(_sessionInFlight.size()))
			? _sessionInFlight[i]
			: 0;
		if (count < bestCount) {
			best = i;
			bestCount = count;
		}
	}
	if (best < 0 && _sessions < kMaxSessions) {
		best = _sessions;
		++_sessions;
		_sessionInFlight.push_back(0);
		LOG(("BOTDL sessions grow bot=%1 dc=%2 sessions=%3").arg(bot()).arg(_dc).arg(_sessions));
	}
	return best;
}

void Download::releaseSession(int64 partOffset) {
	if (const auto i = _partSession.find(partOffset); i != _partSession.end()) {
		if (i->second >= 0 && i->second < int(_sessionInFlight.size())) {
			--_sessionInFlight[i->second];
		}
		_partSession.erase(i);
	}
}

bool Download::requestPart() {
	if (!_active || _paused || !_location) {
		return false;
	}
	const auto sender = _client->sender();
	if (!sender) {
		finish(OperationState::Failed, { u"NOT_READY"_q });
		return false;
	}
	const auto now = crl::now();
	if (!_pool) {
		_pool = _poolForDc(_dc);
	}
		if (!_botPool && _botPoolForBot) {
			_botPool = _botPoolForBot(bot());
		}
		if (_pool->rate < 20.
			&& (!_pool->lastFlood
				|| now - _pool->lastFlood > crl::time(30000))
			&& now - _pool->lastRecovery >= crl::time(30000)) {
			_pool->rate = std::min(20., _pool->rate + 1.);
			_pool->lastRecovery = now;
			SetEnhancedValue(
				u"net_download_bot_dc_"_q + QString::number(_dc),
				int(_pool->rate * kChunkSize));
			EnhancedSettings::Write();
		}
		if (_botPool && _botPool->rate < 32.
			&& (!_botPool->lastFlood
				|| now - _botPool->lastFlood > crl::time(30000))
			&& now - _botPool->lastRecovery >= crl::time(30000)) {
			_botPool->rate = std::min(32., _botPool->rate + 1.);
			_botPool->lastRecovery = now;
		}
	if (now < _pool->nextAllowedAt) {
		if (!_pacingWaiting) {
			_pacingWaiting = true;
			base::call_delayed(std::max<crl::time>(1, _pool->nextAllowedAt - now), this, [=] {
				_pacingWaiting = false;
				if (_active) {
					pumpParts();
				}
			});
		}
		return false;
	}
	if (_botPool && now < _botPool->nextAllowedAt) {
		if (!_pacingWaiting) {
			_pacingWaiting = true;
			base::call_delayed(std::max<crl::time>(
				1,
				_botPool->nextAllowedAt - now), this, [=] {
				_pacingWaiting = false;
				if (_active) {
					pumpParts();
				}
			});
		}
		return false;
	}
	const auto sessionIndex = pickSession();
	if (sessionIndex < 0) {
		return false;
	}
	_pool->nextAllowedAt = now + std::max<crl::time>(1, crl::time(1000.0 / _pool->rate));
	if (_botPool) {
		_botPool->nextAllowedAt = now
			+ std::max<crl::time>(1, crl::time(1000.0 / _botPool->rate));
	}
	const auto partOffset = _nextOffset;
	_nextOffset += kChunkSize;
	_inFlight.insert(partOffset);
	_partSession[partOffset] = sessionIndex;
	++_sessionInFlight[sessionIndex];
	sender->request(MTPupload_GetFile(
		MTP_flags(0),
		*_location,
		MTP_long(partOffset),
		MTP_int(kChunkSize)
	)).done(crl::guard(this, [=](const MTPupload_File &result) {
		partReceived(partOffset, result);
	})).fail(crl::guard(this, [=](const MTP::Error &error) {
		partFailed(partOffset, error);
	})).handleAllErrors().toDC(shiftedDc(sessionIndex)).send();
	return true;
}

void Download::pumpParts() {
	while (_active && !_paused && _location && _nextOffset < _total) {
		if (int(_inFlight.size())
			>= _sessions * kPerSessionWindow) {
			if (_sessions >= kMaxSessions) {
				break;
			}
			const auto now = crl::now();
			if (_lastSessionGrowAt
				&& now - _lastSessionGrowAt < crl::time(1000)) {
				break;
			}
			++_sessions;
			_sessionInFlight.push_back(0);
			_lastSessionGrowAt = now;
			LOG(("BOTDL sessions grow bot=%1 dc=%2 sessions=%3")
				.arg(bot()).arg(_dc).arg(_sessions));
		}
		if (!requestPart()) {
			break;
		}
	}
}

void Download::partReceived(int64 partOffset, const MTPupload_File &result) {
	_inFlight.erase(partOffset);
	releaseSession(partOffset);
	if (result.type() != mtpc_upload_file) {
		finish(OperationState::Failed, { u"CDN_UNSUPPORTED"_q });
		return;
	}
	const auto &data = result.c_upload_file();
	const auto bytes = data.vbytes().v;
	if (bytes.isEmpty()) {
		if (_downloaded < _total) {
			finish(OperationState::Failed, { u"FILE_PART_EMPTY"_q });
		} else {
			finish(OperationState::Completed);
		}
		return;
	}
	if (!_file.seek(partOffset)
		|| _file.write(bytes) != bytes.size()) {
		finish(OperationState::Failed, { u"FILE_WRITE_FAILED"_q });
		return;
	}
	if (partOffset >= _offset
		&& _completed.insert(partOffset).second) {
		_downloaded += bytes.size();
		++_rateWindowChunks;
	}
	const auto rateNow = crl::now();
	if (!_rateWindowStart) {
		_rateWindowStart = rateNow;
	} else if (rateNow - _rateWindowStart >= crl::time(5000)) {
		const auto windowMs = rateNow - _rateWindowStart;
		const auto rateTenths = _rateWindowChunks * 10000 / int(windowMs);
		LOG(("BOTDL rate bot=%1 dc=%2 sessions=%3 inFlight=%4 chunks=%5 rate=%6/s")
			.arg(bot())
			.arg(_dc)
			.arg(_sessions)
			.arg(int(_inFlight.size()))
			.arg(_downloaded / kChunkSize)
			.arg(QString::number(rateTenths / 10., 'f', 1)));
		_rateWindowStart = rateNow;
		_rateWindowChunks = 0;
	}
	while (true) {
		const auto i = _completed.find(_offset);
		if (i == _completed.end()) {
			break;
		}
		_completed.erase(i);
		_offset += kChunkSize;
	}
	_retries = 0;
	_timeouts = 0;
	if (_paused) {
		return;
	}
	report(OperationState::Running);
	if (_downloaded >= _total) {
		finish(OperationState::Completed);
	} else if (bytes.size() < kChunkSize
		&& partOffset + kChunkSize >= _nextOffset) {
		_nextOffset = partOffset + bytes.size();
	} else {
		pumpParts();
	}
}

void Download::partFailed(int64 partOffset, const MTP::Error &error) {
	_inFlight.erase(partOffset);
	releaseSession(partOffset);
	if (!_active) {
		return;
	}
	const auto type = error.type();
	const auto code = error.code();
	LOG(("BOTDL partFailed bot=%1 offset=%2 type=%3 code=%4").arg(bot()).arg(partOffset).arg(type).arg(code));
	auto wait = 0;
	for (const auto &prefix : { u"FLOOD_WAIT_"_q, u"FLOOD_PREMIUM_WAIT_"_q }) {
		if (type.startsWith(prefix)) {
			wait = type.mid(prefix.size()).toInt();
		}
	}
	const auto isTimeout = (code == MTP::Error::TimeoutError);
	if (isTimeout) {
		++_timeouts;
	} else if (type.isEmpty() || code < 500) {
		_timeouts = 0;
	}
	if (_timeouts >= kMaxConsecutiveTimeouts) {
		_floodWait = 0;
		finish(OperationState::Failed, { u"FLOOD_WAIT_0"_q, code });
	} else if (wait > 0) {
		const auto floodNow = crl::now();
		if (!_pool->lastFlood || floodNow - _pool->lastFlood >= crl::time(1000)) {
			const auto repeatedFlood = _pool->lastFlood
				&& floodNow - _pool->lastFlood < crl::time(10000);
			_pool->rate = repeatedFlood
				? std::max(1.0, _pool->rate * 0.85)
				: std::max(1.0, _pool->rate - 1.0);
			_pool->lastFlood = floodNow;
			SetEnhancedValue(u"net_download_bot_dc_"_q + QString::number(_dc), int(_pool->rate * kChunkSize));
			LOG(("BOTDL pacing flood bot=%1 wait=%2 rate=%3").arg(bot()).arg(wait).arg(_pool->rate));
			if (_botPool && (!_botPool->lastFlood
				|| floodNow - _botPool->lastFlood >= crl::time(1000))) {
				_botPool->rate = std::max(1.0, _botPool->rate - 1.0);
				_botPool->lastFlood = floodNow;
			}
		}
		if (wait >= kRotateFloodThreshold) {
			_floodWait = wait;
			finish(OperationState::Failed, { type, code });
		} else {
			retry(crl::time(wait) * 1000 + crl::time(250));
		}
	} else if (type.startsWith(u"FILE_MIGRATE_"_q)) {
		_dc = type.mid(13).toInt();
		_retries = 0;
		_nextOffset = std::min(_nextOffset, partOffset);
		pumpParts();
	} else if (type.startsWith(u"FILE_REFERENCE_"_q)
		|| type == u"OFFSET_INVALID"_q) {
		if (++_refreshes > kMaxRefreshes) {
			finish(OperationState::Failed, { type, code });
		} else {
			requestMessage();
		}
	} else if (code == 401) {
		finish(OperationState::Failed, { u"NEEDS_AUTHENTICATION"_q, code });
	} else if ((code < 0
		|| code >= 500
		|| code == MTP::Error::TimeoutError
		|| type.isEmpty())
		&& ++_retries <= kMaxRetries) {
		retry((crl::time(1) << _retries) * 1000);
	} else {
		finish(OperationState::Failed, { type, code });
	}
}

void Download::retry(crl::time delay) {
	if (!_active || _retryPending) {
		return;
	}
	_retryPending = true;
	report(OperationState::Waiting);
	base::call_delayed(delay, this, [=] {
		_retryPending = false;
		if (_active) {
			_nextOffset = std::min(_nextOffset, _offset);
			_inFlight.clear();
			_partSession.clear();
			std::fill(_sessionInFlight.begin(), _sessionInFlight.end(), 0);
			pumpParts();
		}
	});
}

Result Download::makeResult(OperationState state) const {
	auto result = Result();
	result.error.retryAfter = _floodWait;
	result.bot = bot();
	result.peer = _peer.id;
	result.state = state;
	result.uploaded = _offset;
	result.downloaded = _downloaded;
	result.total = _total;
	result.path = _path;
	return result;
}

void Download::report(OperationState state, Error error) {
	auto result = makeResult(state);
	const auto retryAfter = result.error.retryAfter;
	result.error = std::move(error);
	if (!result.error.retryAfter) {
		result.error.retryAfter = retryAfter;
	}
	if (!result.terminal()) {
		if (_progress) {
			_progress(result);
		}
		return;
	}
	_active = false;
	LOG(("BOTDL terminal bot=%1 state=%2 error=%3/%4 downloaded=%5 total=%6 path=%7 dc=%8 sessions=%9").arg(result.bot).arg(int(result.state)).arg(result.error.type).arg(result.error.code).arg(result.downloaded).arg(result.total).arg(result.path).arg(_dc).arg(_sessions));
	if (result.state != OperationState::Completed) {
		if (_file.isOpen()) {
			_file.close();
		}
		if (!_path.isEmpty()
			&& (_downloaded == 0 || result.error.type == u"FILE_WRITE_FAILED"_q)) {
			QFile::remove(_path);
		}
	}
	_progress = nullptr;
	if (const auto done = std::move(_done)) {
		done(result);
	}
}

void Download::finish(OperationState state, Error error) {
	if (!_active) {
		return;
	}
	if (state == OperationState::Completed) {
		_file.close();
		if (_file.error() != QFileDevice::NoError) {
			report(OperationState::Failed, { u"FILE_WRITE_FAILED"_q });
			return;
		}
	}
	report(state, std::move(error));
}

} // namespace BotUse
