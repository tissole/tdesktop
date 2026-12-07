#include "bot_use/bot_use_uploader.h"

#include "base/random.h"
#include "bot_use/bot_use_client.h"

#include <QtCore/QCryptographicHash>
#include <QtCore/QFile>
#include <range/v3/algorithm/remove.hpp>
#include <range/v3/algorithm/remove_if.hpp>

namespace BotUse {
namespace {

namespace Limits = Storage::UploadLimits;

// Same parts, sessions and in-flight size as the user uploader. Only free
// bots are paced; a premium bot is allowed the unpaced stock behaviour.
constexpr auto kPartSize = 512 * 1024;
constexpr auto kBigFile = int64(10) * 1024 * 1024;
constexpr auto kUnpacedRetryInterval = crl::time(250);

} // namespace

struct Uploader::File {
	std::shared_ptr<Operation> operation;
	Core::FileLocation location;
	QFile file;
	QByteArray bytes;
	QString name;
	Fn<void(MTPInputFile)> done;
	QCryptographicHash hash{ QCryptographicHash::Md5 };
	uint64 id = base::RandomValue<uint64>();
	int64 size = 0;
	int64 uploaded = 0;
	uint64 mediaId = 0;
	int next = 0;
	int parts = 0;
	int pending = 0;
	bool photo = false;
	bool access = false;
	bool completed = false;
	~File();
};

Uploader::File::~File() {
	file.close();
	if (access) {
		location.accessDisable();
	}
}

Uploader::Uploader(not_null<Client*> client)
: _client(client)
, _nextTimer([=] { if (const auto file = _waiting.lock()) sendParts(file); }) {
}

void Uploader::upload(
		std::shared_ptr<Operation> operation,
		const MediaSource &source,
		Fn<void(MTPInputMedia)> done) {
	uploadFile(
		operation,
		source.location,
		source.bytes,
		source.name,
		source.id,
		source.photo,
		source.resumeParts,
		source.resumePartSize,
		[=](MTPInputFile file) {
			mediaReady(operation, source, std::move(file), done);
		});
}

void Uploader::uploadFile(
		std::shared_ptr<Operation> operation,
		Core::FileLocation location,
		QByteArray bytes,
		QString name,
		uint64 mediaId,
		bool photo,
		int resumeParts,
		int resumePartSize,
		Fn<void(MTPInputFile)> done) {
	auto state = std::make_shared<File>();
	state->operation = operation;
	state->location = std::move(location);
	state->bytes = std::move(bytes);
	state->name = name.isEmpty() ? u"file"_q : name;
	if (photo && !state->name.endsWith(u".jpg"_q, Qt::CaseInsensitive)) {
		// the server rejects photo uploads whose file name is not a .jpg
		state->name += u".jpg"_q;
	}
	state->mediaId = mediaId;
	state->photo = photo;
	state->done = std::move(done);
	if (mediaId) {
		state->id = mediaId;
	}
	if (!state->bytes.isEmpty()) {
		state->size = state->bytes.size();
	} else {
		state->access = state->location.accessEnable();
		state->file.setFileName(state->location.name());
		if (!state->file.open(QIODevice::ReadOnly)) {
			_client->finish(operation, OperationState::Failed, { u"FILE_OPEN_FAILED"_q });
			return;
		}
		state->size = state->file.size();
	}
	if (state->size <= 0 || state->size > int64(kPartSize) * 4000) {
		_client->finish(operation, OperationState::Failed, { u"FILE_SIZE_INVALID"_q });
		return;
	}
	state->parts = int((state->size + kPartSize - 1) / kPartSize);
	operation->result.total += state->size;
	const auto parts = std::min(resumeParts, state->parts);
	const auto resumeValid = (resumeParts > 0)
		&& (resumePartSize == 0 || resumePartSize == kPartSize);
	if (resumeValid) {
		const auto offset = std::min(
			state->size,
			int64(parts) * kPartSize);
		if (!state->bytes.isEmpty()) {
			state->next = parts;
			state->uploaded = offset;
			operation->result.uploaded += offset;
			if (state->size <= kBigFile) {
				state->hash.addData(
					state->bytes.constData(),
					int(offset));
			}
		} else {
			if (!state->file.seek(offset)) {
				_client->finish(
					operation,
					OperationState::Failed,
					{ u"FILE_CHANGED"_q });
				return;
			}
			if (state->size <= kBigFile) {
				const auto prefix = state->file.read(offset);
				if (prefix.size() != offset) {
					_client->finish(
						operation,
						OperationState::Failed,
						{ u"FILE_CHANGED"_q });
					return;
				}
				state->hash.addData(prefix);
				if (!state->file.seek(offset)) {
					_client->finish(
						operation,
						OperationState::Failed,
						{ u"FILE_CHANGED"_q });
					return;
				}
			}
			state->next = parts;
			state->uploaded = offset;
			operation->result.uploaded += offset;
		}
	}
	_inFlight = { };
	_sessionsUsed = 0;
	_nextSendAt = 0;
	_paceRemainder = 0;
	_files.push_back(state);
	sendParts(state);
}

void Uploader::setPaused(
		const std::shared_ptr<Operation> &operation,
		bool paused) {
	if (paused) {
		_waiting.reset();
		_nextTimer.cancel();
		return;
	}
	const auto matching = [&] {
		auto result = std::vector<std::shared_ptr<File>>();
		for (const auto &file : _files) {
			if (file->operation == operation) {
				result.push_back(file);
			}
		}
		return result;
	}();
	for (const auto &file : matching) {
		sendParts(file);
	}
}

void Uploader::dropFile(const std::shared_ptr<File> &file) {
	_files.erase(ranges::remove(_files, file), end(_files));
}

void Uploader::forget(const std::shared_ptr<Operation> &operation) {
	const auto waiting = _waiting.lock();
	if (waiting && waiting->operation == operation) {
		_waiting.reset();
		_nextTimer.cancel();
	}
	_files.erase(ranges::remove_if(_files, [&](const auto &file) {
		return file->operation == operation;
	}), end(_files));
}

void Uploader::sendParts(std::shared_ptr<File> file) {
	if (!_client->active(file->operation) || file->completed) {
		dropFile(file);
		return;
	}
	if (file->operation->paused) {
		_waiting.reset();
		_nextTimer.cancel();
		return;
	}
	if (file->next == file->parts && !file->pending) {
		file->completed = true;
		_nextTimer.cancel();
		_waiting.reset();
		if (file->mediaId && file->operation->progress) {
			file->operation->progress({
				.id = file->mediaId,
				.photo = file->photo,
				.offset = file->uploaded,
				.size = file->size,
			});
			if (!_client->active(file->operation)) {
				dropFile(file);
				return;
			}
		}
		const auto input = file->size > kBigFile
			? MTPInputFile(MTP_inputFileBig(
				MTP_long(file->id), MTP_int(file->parts), MTP_string(file->name)))
			: MTPInputFile(MTP_inputFile(
				MTP_long(file->id), MTP_int(file->parts), MTP_string(file->name),
				MTP_string(QString::fromLatin1(file->hash.result().toHex()))));
		dropFile(file);
		file->done(input);
		return;
	}
	_waiting.reset();
	const auto now = crl::now();
	const auto paced = !_client->info().premium;
	if (paced) {
		if (_nextSendAt > now) {
			if (file->next < file->parts) {
				_waiting = file;
				_nextTimer.callOnce(_nextSendAt - now);
			}
			return;
		} else if (now - _nextSendAt >= Limits::kPace) {
			_nextSendAt = now; // don't save up a burst after a stall
		}
	}
	while (file->next < file->parts) {
		const auto session = chooseSession();
		if (session < 0) {
			break;
		}
		const auto part = file->next++;
		const auto size = int(std::min(int64(kPartSize), file->size - int64(part) * kPartSize));
		const auto bytes = file->bytes.isEmpty()
			? file->file.read(size)
			: file->bytes.mid(qsizetype(part) * kPartSize, size);
		if (bytes.size() != size) {
			dropFile(file);
			_client->finish(file->operation, OperationState::Failed, { u"FILE_CHANGED"_q });
			return;
		}
		if (file->size <= kBigFile) {
			file->hash.addData(bytes);
		}
		++file->pending;
		_inFlight[session] += size;
		const auto done = Fn<void(const MTPBool &)>([=](const MTPBool &result) {
			partDone(file, session, size, result);
		});
		if (file->size > kBigFile) {
			_client->rpc(file->operation, MTPupload_SaveBigFilePart(
				MTP_long(file->id), MTP_int(part), MTP_int(file->parts), MTP_bytes(bytes)),
				done, MTP::uploadDcId(session));
		} else {
			_client->rpc(file->operation, MTPupload_SaveFilePart(
				MTP_long(file->id), MTP_int(part), MTP_bytes(bytes)),
				done, MTP::uploadDcId(session));
		}
		if (paced) {
			_nextSendAt += Limits::kPace;
			_paceRemainder += Limits::kPaceRemainder;
			if (_paceRemainder >= Limits::kRequestsPerSecond) {
				_paceRemainder -= Limits::kRequestsPerSecond;
				_nextSendAt += crl::time(1);
			}
			if (_nextSendAt > crl::now()) {
				break;
			}
		}
	}
	if (file->next < file->parts) {
		if (paced) {
			if (_nextSendAt > crl::now()) {
				_waiting = file;
				_nextTimer.callOnce(_nextSendAt - crl::now());
			}
		} else {
			_waiting = file;
			_nextTimer.callOnce(kUnpacedRetryInterval);
		}
	}
}

int Uploader::chooseSession() {
	auto result = -1;
	for (auto i = 0; i != _sessionsUsed; ++i) {
		if (_inFlight[i] < Limits::kMaxBytesPerSession
			&& (result < 0 || _inFlight[i] < _inFlight[result])) {
			result = i;
		}
	}
	if (result < 0 && _sessionsUsed < int(Limits::kSessionsCount)) {
		result = _sessionsUsed++;
	}
	return result;
}

void Uploader::partDone(
		std::shared_ptr<File> file,
		int session,
		int size,
		const MTPBool &result) {
	if (result.type() != mtpc_boolTrue) {
		if (session < _sessionsUsed) {
			_inFlight[session] = std::max(_inFlight[session] - size, 0);
		}
		dropFile(file);
		_client->finish(file->operation, OperationState::Failed, { u"UPLOAD_PART_REJECTED"_q });
		return;
	}
	if (session < _sessionsUsed) {
		_inFlight[session] = std::max(_inFlight[session] - size, 0);
	}
	--file->pending;
	file->uploaded += size;
	file->operation->result.uploaded += size;
	if (file->mediaId && file->operation->progress) {
		file->operation->progress({
			.id = file->mediaId,
			.photo = file->photo,
			.offset = file->uploaded,
			.size = file->size,
		});
	}
	_client->notify(file->operation);
	sendParts(file);
}

void Uploader::mediaReady(
		std::shared_ptr<Operation> operation,
		MediaSource source,
		MTPInputFile file,
		Fn<void(MTPInputMedia)> done) {
	if (source.photo) {
		using Flag = MTPDinputMediaUploadedPhoto::Flag;
		done(MTP_inputMediaUploadedPhoto(
			MTP_flags(source.spoiler ? Flag::f_spoiler : Flag()),
			file, MTPVector<MTPInputDocument>(), MTPint(), MTPInputDocument()));
		return;
	}
	const auto finish = [=](std::optional<MTPInputFile> thumb) {
		using Flag = MTPDinputMediaUploadedDocument::Flag;
		done(MTP_inputMediaUploadedDocument(
			MTP_flags((source.spoiler ? Flag::f_spoiler : Flag())
				| (source.forceFile ? Flag::f_force_file : Flag())
				| (thumb ? Flag::f_thumb : Flag())),
			file,
			thumb.value_or(MTPInputFile()),
			MTP_string(source.mime.isEmpty() ? u"application/octet-stream"_q : source.mime),
			MTP_vector<MTPDocumentAttribute>(source.attributes),
			MTPVector<MTPInputDocument>(), MTPInputPhoto(), MTPint(), MTPint()));
	};
	if (source.thumbnail.isEmpty()) {
		finish(std::nullopt);
	} else {
		uploadFile(operation, {}, source.thumbnail, u"thumb.jpg"_q, 0, false, 0, 0,
			[=](MTPInputFile thumb) { finish(std::move(thumb)); });
	}
}

} // namespace BotUse
