#include "bot_use/bot_use_download.h"

#include "bot_use/bot_use_client.h"
#include "base/call_delayed.h"
#include "mtproto/core_types.h"
#include "mtproto/facade.h"
#include "mtproto/sender.h"

#include <QtCore/QDir>
#include <QtCore/QFileInfo>

namespace BotUse {
namespace {

constexpr auto kChunkSize = 1024 * 1024;
constexpr auto kMaxRefreshes = 2;
constexpr auto kMaxRetries = 3;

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
	QString folder)
: _client(client)
, _peer(peer)
, _id(id)
, _folder(std::move(folder)) {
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

void Download::requestMessage() {
	_client->fetchMessage(
		_peer,
		_id,
		crl::guard(this, [=](const MTPmessages_Messages &result) {
			messageReceived(result);
		}),
		crl::guard(this, [=](const MTP::Error &error) {
			partFailed(error);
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
	_name = u"photo.jpg"_q;
	_location = MTP_inputPhotoFileLocation(
		MTP_long(photo.vid().v),
		MTP_long(photo.vaccess_hash().v),
		MTP_bytes(photo.vfile_reference().v),
		MTP_string(thumb));
	if (!prepareFile()) {
		return;
	}
	requestPart();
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
	requestPart();
}

bool Download::prepareFile() {
	if (_file.isOpen()) {
		return true;
	} else if (_dc <= 0 || !_location) {
		finish(OperationState::Failed, { u"MEDIA_INVALID"_q });
		return false;
	}
	_path = choosePath();
	_file.setFileName(_path);
	if (!_file.open(QIODevice::WriteOnly)) {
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

MTP::ShiftedDcId Download::shiftedDc() const {
	return MTP::downloadDcId(_dc, 0);
}

void Download::requestPart() {
	if (!_active || !_location) {
		return;
	}
	const auto sender = _client->sender();
	if (!sender) {
		finish(OperationState::Failed, { u"NOT_READY"_q });
		return;
	}
	sender->request(MTPupload_GetFile(
		MTP_flags(0),
		*_location,
		MTP_long(_offset),
		MTP_int(kChunkSize)
	)).done(crl::guard(this, [=](const MTPupload_File &result) {
		partReceived(result);
	})).fail(crl::guard(this, [=](const MTP::Error &error) {
		partFailed(error);
	})).handleAllErrors().toDC(shiftedDc()).send();
}

void Download::partReceived(const MTPupload_File &result) {
	if (result.type() != mtpc_upload_file) {
		finish(OperationState::Failed, { u"CDN_UNSUPPORTED"_q });
		return;
	}
	const auto &data = result.c_upload_file();
	const auto bytes = data.vbytes().v;
	if (bytes.isEmpty()) {
		if (_offset < _total) {
			finish(OperationState::Failed, { u"FILE_PART_EMPTY"_q });
		} else {
			finish(OperationState::Completed);
		}
		return;
	}
	if (_file.write(bytes) != bytes.size()) {
		finish(OperationState::Failed, { u"FILE_WRITE_FAILED"_q });
		return;
	}
	_offset += bytes.size();
	_retries = 0;
	report(OperationState::Running);
	if (_offset >= _total || bytes.size() < kChunkSize) {
		finish(OperationState::Completed);
	} else {
		requestPart();
	}
}

void Download::partFailed(const MTP::Error &error) {
	const auto type = error.type();
	const auto code = error.code();
	auto wait = 0;
	for (const auto &prefix : { u"FLOOD_WAIT_"_q, u"FLOOD_PREMIUM_WAIT_"_q }) {
		if (type.startsWith(prefix)) {
			wait = type.mid(prefix.size()).toInt();
		}
	}
	if (wait > 0) {
		retry(crl::time(wait) * 1000);
	} else if (type.startsWith(u"FILE_MIGRATE_"_q)) {
		_dc = type.mid(13).toInt();
		_retries = 0;
		requestPart();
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
	if (!_active) {
		return;
	}
	report(OperationState::Waiting);
	base::call_delayed(delay, this, [=] {
		if (_active) {
			requestPart();
		}
	});
}

Result Download::makeResult(OperationState state) const {
	auto result = Result();
	result.bot = bot();
	result.peer = _peer.id;
	result.state = state;
	result.uploaded = _offset;
	result.total = _total;
	result.path = _path;
	return result;
}

void Download::report(OperationState state, Error error) {
	auto result = makeResult(state);
	result.error = std::move(error);
	if (!result.terminal()) {
		if (_progress) {
			_progress(result);
		}
		return;
	}
	_active = false;
	if (result.state != OperationState::Completed) {
		if (_file.isOpen()) {
			_file.close();
		}
		if (!_path.isEmpty()) {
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
