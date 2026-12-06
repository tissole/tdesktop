/*
This file is part of Telegram Desktop,
the official desktop application for the Telegram messaging service.

For license and copyright information please follow this link:
https://github.com/telegramdesktop/tdesktop/blob/master/LEGAL
*/
#include "storage/file_upload.h"

#include "storage/file_upload_limits.h"
#include "api/api_editing.h"
#include "api/api_sending.h"
#include "api/api_send_progress.h"
#include "base/random.h"
#include "base/unixtime.h"
#include "boxes/abstract_box.h"
#include "boxes/premium_limits_box.h"
#include "storage/localimageloader.h"
#include "storage/file_download.h"
#include "storage/storage_folder_archive.h"
#include "data/data_document.h"
#include "data/data_document_media.h"
#include "data/data_media_types.h"
#include "data/data_photo.h"
#include "data/data_session.h"
#include "data/data_msg_id.h"
#include "data/data_channel.h"
#include "data/data_changes.h"
#include "data/data_dedup_db.h"
#include "ui/image/image_location_factory.h"
#include "ui/layers/generic_box.h"
#include "ui/widgets/buttons.h"
#include "ui/widgets/labels.h"
#include "ui/chat/attach/attach_prepare.h"
#include "history/history_item.h"
#include "history/history.h"
#include "history/history_item_helpers.h"
#include "core/file_location.h"
#include "core/application.h"
#include "core/mime_type.h"
#include "core/enhanced_settings.h"
#include "enhanced_forward.h"
#include "data/data_download_manager.h"
#include "media/media_video_encode.h"
#include "platform/platform_file_utilities.h"
#include "window/window_controller.h"
#include "main/main_session.h"
#include "main/main_account.h"
#include "storage/storage_account.h"
#include "apiwrap.h"
#include "lang/lang_keys.h"
#include "styles/style_layers.h"
#include "ui/toast/toast.h"

#include "storage/serialize_common.h"

#include <QFile>
#include <QFileInfo>

#include <QtCore/QFileInfo>

namespace Storage {
namespace {

bool IsEnhancedForwardTempPath(const QString &path) {
	return path.contains("ForwardTemp");
}

// The resume table is shared by every logged-in session, but each session
// has its own uploader queue. Guard the in-flight file paths so a record
// is only re-queued by the first session that picks it up - otherwise each
// session would create its own copy of the same upload (duplicate rows in
// the Uploads tab).
base::flat_set<QString> &ResumeActivePaths() {
	static auto paths = base::flat_set<QString>();
	return paths;
}

bool IsResumeActive(const QString &path) {
	return ResumeActivePaths().contains(path);
}

constexpr auto kDocumentMaxPartsCountDefault = 4000;

// 32kb for tiny document ( < 1mb )
constexpr auto kDocumentUploadPartSize0 = 32 * 1024;

// 64kb for little document ( <= 32mb )
constexpr auto kDocumentUploadPartSize1 = 64 * 1024;

// 128kb for small document ( <= 375mb )
constexpr auto kDocumentUploadPartSize2 = 128 * 1024;

// 256kb for medium document ( <= 750mb )
constexpr auto kDocumentUploadPartSize3 = 256 * 1024;

// 512kb for large document ( <= 1500mb )
constexpr auto kDocumentUploadPartSize4 = 512 * 1024;

constexpr auto kUnpacedRetryInterval = crl::time(250);

// How much time without upload causes additional session kill.
constexpr auto kKillSessionTimeout = 15 * crl::time(1000);

// How much wait after session kill before killing another one.
constexpr auto kWaitForNormalizeTimeout = 8 * crl::time(1000);

constexpr auto kFastRequestThreshold = 1 * crl::time(1000);
constexpr auto kSlowRequestThreshold = 8 * crl::time(1000);

// Request is 'fast' if it was done in less than 1s and
// (it-s size + queued before size) >= 512kb.
constexpr auto kAcceptAsFastIfTotalAtLeast = 512 * 1024;

[[nodiscard]] const char *ThumbnailFormat(const QString &mime) {
	return Core::IsMimeSticker(mime) ? "WEBP" : "JPG";
}

[[nodiscard]] uint64 UploadBatchId(
		const std::shared_ptr<FilePrepareResult> &file) {
	const auto batch = file ? file->batch : nullptr;
	return (batch && batch->total > 1) ? batch->id : uint64(0);
}

} // namespace

struct Uploader::Entry {
	Entry(
		FullMsgId itemId,
		const std::shared_ptr<FilePrepareResult> &file,
		int startPartsSent = 0);

	void setDocSize(int64 size);
	bool setPartSize(int partSize);

	// const, but non-const for the move-assignment in the
	FullMsgId itemId;
	std::shared_ptr<FilePrepareResult> file;
	not_null<std::vector<QByteArray>*> parts;
	uint64 partsOfId = 0;

	int jobIndex = 0;

	int64 sentSize = 0;
	ushort partsSent = 0;
	ushort partsWaiting = 0;

	HashMd5 md5Hash;

	std::unique_ptr<QFile> docFile;
	int64 docSize = 0;
	int64 docSentSize = 0;
	int docPartSize = 0;
	ushort docPartsSent = 0;
	ushort docPartsCount = 0;
	ushort docPartsWaiting = 0;
	bool preparing = false;
	std::shared_ptr<std::atomic<bool>> cancelPreparing;

	// Per-item pause: paused entries are skipped by the send loop and stay
	// visible in the Uploads tab until the user resumes them explicitly.
	bool paused = false;
	bool skipThumb = false;
	bool finishOnRestore = false;

	int64 lastProgressUiStep = -1;
};

struct Uploader::Request {
	FullMsgId itemId;
	crl::time sent = 0;
	QByteArray bytes;
	int queued = 0;
	ushort part = 0;
	uchar dcIndex = 0;
	bool docPart = false;
	bool bigPart = false;
	bool nonPremiumDelayed = false;
};

Uploader::Entry::Entry(
	FullMsgId itemId,
	const std::shared_ptr<FilePrepareResult> &file,
	int startPartsSent)
: itemId(itemId)
, file(file)
, parts((file->type == SendMediaType::Photo
	|| file->type == SendMediaType::Secure
	|| file->type == SendMediaType::SecondaryFile)
		? &file->fileparts
		: &file->thumbparts)
, partsOfId((file->fileId != 0)
		? file->fileId
		: ((file->type == SendMediaType::Photo
			|| file->type == SendMediaType::Secure
			|| file->type == SendMediaType::SecondaryFile)
			? file->id
			: file->thumbId)) {
	if (file->type == SendMediaType::File
		|| file->type == SendMediaType::ThemeFile
		|| file->type == SendMediaType::Audio
		|| file->type == SendMediaType::Round) {
		setDocSize(file->filesize);
		if (file->resumePartSize > 0
			&& file->resumePartSize != docPartSize) {
			docPartsSent = 0;
			docSentSize = 0;
		} else {
			docPartsSent = ushort(startPartsSent);
			docSentSize = file->resumeSentSize;
			partsSent = ushort(std::min(
				file->resumeThumbPartsSent,
				int(parts->size())));
			sentSize = file->resumeThumbSentSize;
			if (docSize > 0 && docSentSize >= docSize) {
				// Fully sent already; finish without re-sending while paused.
				docPartsSent = docPartsCount;
				docSentSize = docSize;
				partsSent = ushort(parts->size());
				skipThumb = !file->resumeThumbValid;
				finishOnRestore = true;
			}
		}
	} else if (file->type == SendMediaType::Photo) {
		if (file->resumePartSize > 0
			&& file->resumePartSize != UploadLimits::kPhotoPartSize) {
			partsSent = 0;
			sentSize = 0;
		} else {
			partsSent = ushort(startPartsSent);
			sentSize = file->resumeSentSize;
			finishOnRestore = (partsSent >= parts->size());
		}
	}
}

void Uploader::Entry::setDocSize(int64 size) {
	docSize = size;
	if (GetEnhancedInt("net_speed_boost") == 3) {
		setPartSize(kDocumentUploadPartSize4);
	} else if (GetEnhancedInt("net_speed_boost") == 2) {
		setPartSize(kDocumentUploadPartSize3);
	} else if (GetEnhancedInt("net_speed_boost") == 1) {
		setPartSize(kDocumentUploadPartSize2);
	} else {
		constexpr auto limit0 = 1024 * 1024;
		constexpr auto limit1 = 32 * limit0;
		if (docSize >= limit0 || !setPartSize(kDocumentUploadPartSize0)) {
			if (docSize > limit1 || !setPartSize(kDocumentUploadPartSize1)) {
				if (!setPartSize(kDocumentUploadPartSize2)) {
					if (!setPartSize(kDocumentUploadPartSize3)) {
						setPartSize(kDocumentUploadPartSize4);
					}
				}
			}
		}
	}
}

bool Uploader::Entry::setPartSize(int partSize) {
	docPartSize = partSize;
	docPartsCount = (docSize + docPartSize - 1) / docPartSize;
	return (docPartsCount <= kDocumentMaxPartsCountDefault);
}

Uploader::Uploader(not_null<ApiWrap*> api)
: _api(api)
, _nextTimer([=] { maybeSend(); })
, _stopSessionsTimer([=] { stopSessions(); }) {
	const auto session = &_api->session();
	photoReady(
	) | rpl::on_next([=](UploadedMedia &&data) {
		if (data.edit) {
			const auto item = session->data().message(data.fullId);
			Api::EditMessageWithUploadedPhoto(
				item,
				std::move(data.info),
				data.options);
		} else {
			_api->sendUploadedPhoto(
				data.fullId,
				std::move(data.info),
				data.options);
		}
	}, _lifetime);

	documentReady(
	) | rpl::on_next([=](UploadedMedia &&data) {
		if (data.edit) {
			const auto item = session->data().message(data.fullId);
			Api::EditMessageWithUploadedDocument(
				item,
				std::move(data.info),
				data.options);
		} else {
			_api->sendUploadedDocument(
				data.fullId,
				std::move(data.info),
				data.options);
		}
	}, _lifetime);

	photoProgress(
	) | rpl::on_next([=](const FullMsgId &fullId) {
		processPhotoProgress(fullId);
	}, _lifetime);

	photoFailed(
	) | rpl::on_next([=](const FullMsgId &fullId) {
		processPhotoFailed(fullId);
	}, _lifetime);

	documentProgress(
	) | rpl::on_next([=](const FullMsgId &fullId) {
		processDocumentProgress(fullId);
	}, _lifetime);

	documentFailed(
	) | rpl::on_next([=](const FullMsgId &fullId) {
		processDocumentFailed(fullId);
	}, _lifetime);

	_api->instance().nonPremiumDelayedRequests(
	) | rpl::on_next([=](mtpRequestId id) {
		const auto i = _requests.find(id);
		if (i != end(_requests)) {
			i->second.nonPremiumDelayed = true;
		}
	}, _lifetime);

}

void Uploader::finishInit() {
	const auto session = &_api->session();
	loadFinishedUploadsFromAccount();
	session->account().local().updateUploads(serializeFinishedUploads());
session->data().itemIdChanged(
	) | rpl::on_next([=](const Data::Session::IdChange &change) {
		const auto oldFullId = FullMsgId(change.newId.peer, change.oldId);
		if (const auto i = _awaitingFinishedUploads.find(oldFullId);
			i != _awaitingFinishedUploads.end()) {
			auto awaiting = std::move(i->second);
			_awaitingFinishedUploads.erase(i);
			if (EnhancedForward::isEnhancedUpload(oldFullId)) {
				// EF uploads are tracked by the forward pipeline itself;
				// keep them out of the finished-uploads bookkeeping so the
				// transfer-manager Upload tab never shows them.
			} else if (IsServerMsgId(change.newId.msg)) {
				awaiting.itemId = change.newId;
				clearResumeState(
					awaiting.itemId.peer,
					awaiting.resumeTransferId,
					awaiting.filename);
				commitFinishedUpload(std::move(awaiting));
			} else {
				awaiting.itemId = change.newId;
				_awaitingFinishedUploads.emplace(
					change.newId,
					std::move(awaiting));
			}
		}
		if (EnhancedForward::isEnhancedUpload(oldFullId)) {
			// EF uploads are tracked by the forward pipeline itself; they must
			// never enter the finished-uploads bookkeeping (the Upload tab and
			// the "Delete all items" gate key off that bookkeeping).
			return;
		}
		_finishedUploads.remove(oldFullId);
		_finishedUploads.emplace(change.newId);
		for (auto &info : _finishedUploadsList) {
			if (info.itemId == oldFullId) {
				info.itemId = change.newId;
				break;
			}
		}
session->account().local().updateUploads(serializeFinishedUploads());
	}, _lifetime);
}

void Uploader::processPhotoProgress(FullMsgId itemId) {
	if (const auto item = session().data().message(itemId)) {
		sendProgressUpdate(item, Api::SendProgressType::UploadPhoto);
	}
}

void Uploader::processDocumentProgress(FullMsgId itemId) {
	if (const auto item = session().data().message(itemId)) {
		const auto media = item->media();
		const auto document = media ? media->document() : nullptr;
		const auto sendAction = (document && document->isVoiceMessage())
			? Api::SendProgressType::UploadVoice
			: (document && document->isVideoMessage())
			? Api::SendProgressType::UploadRound
			: Api::SendProgressType::UploadFile;
		const auto progress = (document && document->uploading())
			? ((document->uploadingData->offset * 100)
				/ document->uploadingData->size)
			: 0;
		sendProgressUpdate(item, sendAction, progress);
	}
}

void Uploader::processPhotoFailed(FullMsgId itemId) {
	if (const auto item = session().data().message(itemId)) {
		sendProgressUpdate(item, Api::SendProgressType::UploadPhoto, -1);
	}
}

void Uploader::processDocumentFailed(FullMsgId itemId) {
	if (const auto item = session().data().message(itemId)) {
		const auto media = item->media();
		const auto document = media ? media->document() : nullptr;
		const auto sendAction = (document && document->isVoiceMessage())
			? Api::SendProgressType::UploadVoice
			: (document && document->isVideoMessage())
			? Api::SendProgressType::UploadRound
			: Api::SendProgressType::UploadFile;
		sendProgressUpdate(item, sendAction, -1);
	}
}

void Uploader::sendProgressUpdate(
		not_null<HistoryItem*> item,
		Api::SendProgressType type,
		int progress) {
	const auto history = item->history();
	if (!item->isEphemeral()) {
		auto &manager = _api->session().sendProgressManager();
		manager.update(history, type, progress);
		if (const auto replyTo = item->replyToTop()) {
			if (history->peer->isMegagroup()) {
				manager.update(history, replyTo, type, progress);
			}
		} else if (history->isForum()) {
			manager.update(history, item->topicRootId(), type, progress);
		}
	}
	_api->session().data().requestItemRepaint(item);
}

Uploader::~Uploader() {
	clear();
}

Main::Session &Uploader::session() const {
	return _api->session();
}

FullMsgId Uploader::currentUploadId() const {
	return _queue.empty() ? FullMsgId() : _queue.front().itemId;
}

bool Uploader::checkUploadDuplicate(
		FullMsgId itemId,
		const std::shared_ptr<FilePrepareResult> &file) {
	if (!IsDedupUploadType(file->type)) {
		return false;
	}
	const auto batch = file->batch;
	const auto batchId = (batch && batch->total > 1) ? batch->id : 0;
	const auto dedupOff = !GetEnhancedBool("prevent_upload_duplicates");
	const auto allPeers = !dedupOff;
	const auto isPhoto = (file->type == SendMediaType::Photo);
	const auto hash = DedupUploadHash(*file);
	if (hash.isEmpty()) {
		return false;
	}
	auto &dedupDb = Core::App().downloadManager().dedupDb();
	const auto sessionId = session().uniqueId();
	if (dedupDb.isOpen()
		&& dedupDb.chatTableContainsHash(itemId.peer, hash, allPeers)) {
		return true;
	}
	if (dedupOff) {
		if (dedupDb.isOpen()
			&& (dedupDb.containsUlTmpHash(sessionId, batchId, hash)
				|| (file->id
					&& dedupDb.containsUlTmpDocId(
						sessionId,
						batchId,
						file->id,
						isPhoto)))) {
			return true;
		}
		if (dedupDb.isOpen() && batchId && file->id) {
			dedupDb.insertUlTmp(
				sessionId,
				batchId,
				file->id,
				isPhoto,
				hash);
		}
		_uploadPendingHashes.insert(hash, file->filesize);
		_uploadPendingByItem.emplace(itemId, PendingUpload{
			.hash = hash,
			.documentId = file->id,
			.isPhoto = isPhoto,
		});
		if (dedupDb.isOpen() && file->id) {
			dedupDb.insert(Data::DedupDb::Table::Uploads, {
				.hash = hash,
				.documentId = file->id,
				.isPhoto = isPhoto,
				.status = u"u"_q,
			});
		}
		return false;
	}
	if (batchId
		&& dedupDb.isOpen()
		&& ((file->id
				&& dedupDb.containsUlTmpDocId(
					sessionId,
					batchId,
					file->id,
					isPhoto))
			|| dedupDb.containsUlTmpHash(sessionId, batchId, hash))) {
		return true;
	}
	if (dedupDb.containsHash(Data::DedupDb::Table::Uploads, hash)
		|| _uploadPendingHashes.contains(hash)) {
		return true;
	}
	_uploadPendingHashes.insert(hash, file->filesize);
	_uploadPendingByItem.emplace(itemId, PendingUpload{
		.hash = hash,
		.documentId = file->id,
		.isPhoto = isPhoto,
	});
	if (dedupDb.isOpen() && batchId && file->id) {
		dedupDb.insertUlTmp(
			sessionId,
			batchId,
			file->id,
			isPhoto,
			hash);
	}
	// Register the content as an in-progress upload ('u') immediately, so a
	// second batch of files (or an EF job running in parallel) dedups against
	// it while we are uploading. The row is re-keyed to the real server id
	// and marked 'f' once the upload completes.
	if (dedupDb.isOpen() && file->id) {
		dedupDb.insert(Data::DedupDb::Table::Uploads, {
			.hash = hash,
			.documentId = file->id,
			.isPhoto = isPhoto,
			.status = u"u"_q,
		});
	}
	return false;
}

void Uploader::documentIdWriteback(uint64 localId, uint64 realId) {
	if (!realId || realId == localId) {
		return;
	}
	const auto hashIt = _uploadPendingDocIds.find(localId);
	if (hashIt == _uploadPendingDocIds.end()) {
		return;
	}
	auto &dedup = Core::App().downloadManager().dedupDb();
	if (dedup.isOpen()) {
		const auto hash = hashIt.value();
		dedup.rekey(
			Data::DedupDb::Table::Uploads,
			localId,
			realId,
			false);
		dedup.insert(Data::DedupDb::Table::Uploads, {
			.hash = hash,
			.documentId = realId,
			.isPhoto = false,
			.status = u"f"_q,
		});
	}
	_uploadPendingDocIds.erase(hashIt);
}

void Uploader::photoIdWriteback(uint64 localId, uint64 realId) {
	if (!realId || realId == localId) {
		return;
	}
	const auto hashIt = _uploadPendingDocIds.find(localId);
	if (hashIt == _uploadPendingDocIds.end()) {
		return;
	}
	auto &dedup = Core::App().downloadManager().dedupDb();
	if (dedup.isOpen()) {
		const auto hash = hashIt.value();
		dedup.rekey(
			Data::DedupDb::Table::Uploads,
			localId,
			realId,
			true);
		dedup.insert(Data::DedupDb::Table::Uploads, {
			.hash = hash,
			.documentId = realId,
			.isPhoto = true,
			.status = u"f"_q,
		});
	}
	_uploadPendingDocIds.erase(hashIt);
}

void Uploader::upload(
		FullMsgId itemId,
		const std::shared_ptr<FilePrepareResult> &file,
		int resumeFromParts,
		bool startPaused) {
	Core::App().downloadManager().noteUploadActivity();
	auto preparing = false;
	auto uploadState = (Data::UploadState*)nullptr;
	if (file->type == SendMediaType::Photo) {
		const auto photo = session().data().processPhoto(
			file->photo,
			file->photoThumbs);
		photo->uploadingData = std::make_unique<Data::UploadState>(
			file->partssize);
		uploadState = photo->uploadingData.get();
	} else if (file->type == SendMediaType::File
		|| file->type == SendMediaType::ThemeFile
		|| file->type == SendMediaType::Audio
		|| file->type == SendMediaType::Round) {
		const auto document = file->thumb.isNull()
			? session().data().processDocument(file->document)
			: session().data().processDocument(
				file->document,
				Images::FromImageInMemory(
					file->thumb,
					ThumbnailFormat(file->filemime),
					file->thumbbytes));
		document->uploadingData = std::make_unique<Data::UploadState>(
			document->size);
		uploadState = document->uploadingData.get();
		preparing = (file->animationJob != nullptr)
			|| (file->videoSource != nullptr)
			|| (file->archive != nullptr);
		if (preparing) {
			document->uploadingData->preparing = true;
		}
		if (const auto active = document->activeMediaView()) {
			if (!file->goodThumbnail.isNull()) {
				active->setGoodThumbnail(std::move(file->goodThumbnail));
			}
			if (!file->thumb.isNull()) {
				active->setThumbnail(file->thumb);
			}
		}
		if (!file->goodThumbnailBytes.isEmpty()) {
			document->owner().cache().putIfEmpty(
				document->goodThumbnailCacheKey(),
				Storage::Cache::Database::TaggedValue(
					std::move(file->goodThumbnailBytes),
					Data::kImageCacheTag));
		}
		if (!preparing && !file->content.isEmpty()) {
			document->setDataAndCache(file->content);
		}
		if (!preparing
			&& !file->filepath.isEmpty()
			&& !file->filepath.contains("ForwardTemp")) {
			document->setLocation(Core::FileLocation(file->filepath));
		} else if (!preparing
			&& !file->content.isEmpty()
			&& !document->saveToCache()
			&& !document->forbidsFileSave()
			&& !document->useStreamingLoader()
			&& Core::App().canSaveFileWithoutAskingForPath()) {
			const auto path = DocumentFileNameForSave(document);
			if (!path.isEmpty()) {
				auto f = QFile(path);
				if (f.open(QIODevice::WriteOnly)
					&& f.write(file->content) == file->content.size()) {
					f.close();
					document->setLocation(Core::FileLocation(path));
					session().local().writeFileLocation(
						document->mediaKey(),
						Core::FileLocation(path));
				}
			}
		}
		if (file->type == SendMediaType::ThemeFile) {
			document->checkWallPaperProperties();
		}
		if (file->videoCover) {
			session().data().processPhoto(
				file->videoCover->photo,
				file->videoCover->photoThumbs);
		}
	}
	const auto newJob = _queue.empty();
	_queue.push_back(Entry(itemId, file, resumeFromParts));
	if (uploadState) {
		const auto uploaded = (file->type == SendMediaType::Photo)
			? _queue.back().sentSize
			: _queue.back().docSentSize;
		const auto total = (uploadState->size > 0)
			? uploadState->size
			: uploaded;
		uploadState->offset = std::min(uploaded, total);
	}
	if (startPaused) {
		_queue.back().paused = true;
	}
	setPausedState(itemId, startPaused);
	if (newJob) {
		++_jobId;
	}
	_queue.back().jobIndex = _jobId;
	if (file->batch) {
		const auto name = !file->filename.isEmpty()
			? file->filename
			: QFileInfo(file->filepath).fileName();
		if (!name.isEmpty()) {
			file->batch->displayName = name;
		}
	}
	if (!EnhancedForward::isEnhancedUpload(itemId)) {
		_jobCounterChanged.fire({});
	}
	if (preparing) {
		_queue.back().preparing = true;
		startTranscode(itemId);
	} else if (_queue.back().finishOnRestore) {
		// The local placeholder is added right after this call returns.
		crl::on_main(this, [=] {
			maybeFinishFront();
			if (!_nextTimer.isActive()) {
				maybeSend();
			}
		});
	} else {
		maybeFinishFront();
		if (!_nextTimer.isActive()) {
			maybeSend();
		}
	}
	saveResumeState(true);
	_uploadListChanges.fire(rpl::empty_value{});
}

bool Uploader::restartUpload(
		not_null<HistoryItem*> item,
		not_null<DocumentData*> document) {
	const auto itemId = item->fullId();
	if (ranges::find(_queue, itemId, &Entry::itemId) != end(_queue)) {
		return false;
	}
	const auto path = document->filepath(true);
	if (path.isEmpty() || !QFileInfo::exists(path)) {
		return false;
	}
	const auto size = document->size;
	if (size <= 0 || QFileInfo(path).size() < size) {
		return false;
	}
	auto file = MakePreparedFile(FilePrepareDescriptor{
		kEmptyTaskId,
		document->id,
		SendMediaType::File,
		FileLoadTo(
			item->history()->peer->id,
			Api::SendOptions{ .silent = item->isSilent() },
			FullReplyTo{ .topicRootId = item->topicRootId() },
			MsgId()),
	});
	file->filepath = path;
	file->filesize = size;
	file->filename = document->filename().isEmpty()
		? QFileInfo(path).fileName()
		: document->filename();
	file->filemime = document->mimeString();
	file->document = MTP_documentEmpty(MTP_long(document->id));
	upload(itemId, file, 0, false);
	return true;
}

void Uploader::startTranscode(FullMsgId itemId) {
	const auto i = ranges::find(_queue, itemId, &Entry::itemId);
	Assert(i != end(_queue));
	auto &queue = i->file->archive ? _archiveQueue : _transcodeQueue;
	queue.list.push_back(itemId);
	maybeStartTranscode(queue);
}

void Uploader::maybeStartTranscode() {
	maybeStartTranscode(_transcodeQueue);
	maybeStartTranscode(_archiveQueue);
}

void Uploader::maybeStartTranscode(PrepareQueue &queue) {
	if (queue.running) {
		return;
	}
	while (!queue.list.empty()) {
		const auto itemId = queue.list.front();
		queue.list.pop_front();
		const auto i = ranges::find(_queue, itemId, &Entry::itemId);
		if (i == end(_queue) || !i->preparing) {
			continue;
		}
		queue.running = true;
		runTranscode(itemId);
		return;
	}
}

void Uploader::runTranscode(FullMsgId itemId) {
	const auto i = ranges::find(_queue, itemId, &Entry::itemId);
	Assert(i != end(_queue));
	auto &entry = *i;
	const auto file = entry.file;
	const auto source = file->videoSource;
	const auto job = file->animationJob;
	const auto archiveWork = (file->archive != nullptr);
	const auto archiveLimit = session().premium()
		? kFileSizePremiumLimit
		: kFileSizeLimit;
	const auto cancel = std::make_shared<std::atomic<bool>>(false);
	entry.cancelPreparing = cancel;
	crl::async([
		=,
		entries = base::take(file->archiveEntries),
		weak = base::make_weak(this)]() mutable {
		auto lastReported = -1.;
		const auto progress = [&](float64 value) {
			if (value - lastReported >= 0.01 || value >= 1.) {
				lastReported = value;
				crl::on_main(weak, [=] {
					updatePrepareProgress(itemId, value);
				});
			}
			return !cancel->load();
		};
		auto bytes = QByteArray();
		auto path = QString();
		auto archiveStatus = ArchiveWriteResult::Status::Done;
		auto archiveSize = int64();
		if (job) {
			auto result = Media::Encode::Run(
				Media::Encode::Job(*job),
				progress);
			if (result.bytes.isEmpty() && !cancel->load()) {
				auto fallback = Media::Encode::Job(*job);
				fallback.overlay.erase(
					ranges::remove_if(
						fallback.overlay,
						[](const Media::Encode::Layer &layer) {
							return !std::get_if<QImage>(&layer);
						}),
					end(fallback.overlay));
				using StillSource = Media::Encode::StillSource;
				if (const auto still = std::get_if<StillSource>(
						&fallback.source)) {
					still->music.clear();
				}
				result = Media::Encode::Run(std::move(fallback), nullptr);
			}
			bytes = std::move(result.bytes);
		} else if (source) {
			path = Media::Encode::TranscodeVideo(*source, progress).path;
		} else if (entries) {
			const auto written = WriteArchive(
				std::move(*entries),
				archiveLimit,
				progress);
			archiveStatus = written.status;
			archiveSize = written.size;
			path = written.path;
		}
		crl::on_main([=, bytes = std::move(bytes)]() mutable {
			const auto strong = weak.get();
			if (!strong) {
				if (!path.isEmpty()) {
					QFile::remove(path);
				}
				return;
			}
			auto &prepareQueue = archiveWork
				? strong->_archiveQueue
				: strong->_transcodeQueue;
			prepareQueue.running = false;
			using Status = ArchiveWriteResult::Status;
			if (cancel->load() || archiveStatus == Status::Cancelled) {
				if (!path.isEmpty()) {
					QFile::remove(path);
				}
			} else if (archiveStatus != Status::Done) {
				if (archiveStatus == Status::TooLarge) {
					Ui::show(
						Box(
							FileSizeLimitBox,
							&strong->session(),
							uint64(archiveSize),
							nullptr),
						Ui::LayerOption::KeepOther);
				} else {
					Ui::Toast::Show(tr::lng_folder_archive_failed(tr::now));
				}
				strong->failed(itemId);
			} else {
				strong->finishTranscode(itemId, std::move(bytes), path);
			}
			strong->maybeStartTranscode();
		});
	});
}

void Uploader::updatePrepareProgress(FullMsgId itemId, float64 progress) {
	const auto i = ranges::find(_queue, itemId, &Entry::itemId);
	if (i == end(_queue) || !i->preparing) {
		return;
	}
	const auto document = session().data().document(i->file->id);
	if (document->uploadingData) {
		document->uploadingData->prepareProgress = progress;
	}
	_documentProgress.fire_copy(itemId);
}

void Uploader::finishTranscode(
		FullMsgId itemId,
		QByteArray bytes,
		const QString &path) {
	const auto i = ranges::find(_queue, itemId, &Entry::itemId);
	if (i == end(_queue) || !i->preparing) {
		if (!path.isEmpty()) {
			QFile::remove(path);
		}
		return;
	}
	auto &entry = *i;
	const auto file = entry.file;
	const auto document = session().data().document(file->id);
	auto size = int64();
	if (!path.isEmpty()) {
		size = QFileInfo(path).size();
		file->content = QByteArray();
		file->filepath = path;
		file->transcodedTempPath = path;
		document->setLocation(Core::FileLocation(path));
	} else if (!bytes.isEmpty()) {
		size = int64(bytes.size());
		file->content = bytes;
		file->filepath = QString();
		document->setDataAndCache(bytes);
	}
	if (size <= 0) {
		failed(itemId);
		return;
	}
	file->filesize = size;
	document->size = size;
	if (document->uploadingData) {
		document->uploadingData->size = size;
		document->uploadingData->offset = 0;
		document->uploadingData->preparing = false;
		document->uploadingData->prepareProgress = 1.;
	}

	entry.preparing = false;
	entry.cancelPreparing = nullptr;
	entry.setDocSize(size);

	_documentProgress.fire_copy(itemId);
	if (!_nextTimer.isActive()) {
		maybeSend();
	}
}

void Uploader::failed(FullMsgId itemId) {
	const auto i = ranges::find(_queue, itemId, &Entry::itemId);
	QString failedFilePath;
	uint64 failedFileId = 0;
	uint64 failedTransferId = 0;
	if (i != end(_queue)) {
		if (i->cancelPreparing) {
			i->cancelPreparing->store(true);
		}
		const auto entry = std::move(*i);
		_queue.erase(i);
		_uploadListChanges.fire(rpl::empty_value{});
		failedFilePath = entry.file ? entry.file->filepath : QString();
		failedFileId = entry.file ? entry.file->id : 0;
		failedTransferId = entry.file ? entry.file->resumeTransferId : 0;
		notifyFailed(entry);
	} else if (const auto coverId = _videoIdToCoverId.take(itemId)) {
		if (const auto video = _videoWaitingCover.take(*coverId)) {
			const auto document = session().data().document(video->id);
			if (document->uploading()) {
				document->uploadingData->preparing = false;
				document->status = FileUploadFailed;
			}
			_documentFailed.fire_copy(video->fullId);
		}
		failed(*coverId);
	} else if (const auto video = _videoWaitingCover.take(itemId)) {
		_videoIdToCoverId.remove(video->fullId);
		const auto document = session().data().document(video->id);
		if (document->uploading()) {
			document->uploadingData->preparing = false;
			document->status = FileUploadFailed;
		}
		_documentFailed.fire_copy(video->fullId);
	}
	if (!failedFilePath.isEmpty()) {
		clearResumeState(itemId.peer, failedTransferId, failedFilePath);
	}
	cancelRequests(itemId);
	maybeFinishFront();

	crl::on_main(this, [=] {
		maybeSend();
	});

	const auto it = _uploadPendingByItem.find(itemId);
	if (it != _uploadPendingByItem.end()) {
		const auto pending = it.value();
		if (!pending.hash.isEmpty()) {
			_uploadPendingHashes.remove(pending.hash);
			// Upload cancelled/failed: drop the exact 'u' record so a later
			// retry is not treated as a duplicate of a file that never
			// uploaded, without touching other in-flight copies.
			if (pending.documentId) {
				Core::App().downloadManager().dedupDb().removePending(
					Data::DedupDb::Table::Uploads,
					pending.documentId,
					pending.isPhoto);
			}
		}
		_uploadPendingByItem.erase(it);
	}
	resetPauseIfIdle();
}

void Uploader::notifyFailed(const Entry &entry) {
	const auto type = entry.file->type;
	if (type == SendMediaType::Photo) {
		_photoFailed.fire_copy(entry.itemId);
	} else if (type == SendMediaType::File
		|| type == SendMediaType::ThemeFile
		|| type == SendMediaType::Audio
		|| type == SendMediaType::Round) {
		const auto document = session().data().document(entry.file->id);
		if (document->uploading()) {
			document->uploadingData->preparing = false;
			document->status = FileUploadFailed;
		}
		_documentFailed.fire_copy(entry.itemId);
	} else if (type == SendMediaType::SecondaryFile) {
		_secondaryFileFailed.fire_copy(entry.itemId);
	} else if (type == SendMediaType::Secure) {
		_secureFailed.fire_copy(entry.itemId);
	} else {
		Unexpected("Type in Uploader::failed.");
	}
}

void Uploader::stopSessions() {
	if (ranges::any_of(_sentPerDcIndex, rpl::mappers::_1 != 0)) {
		_stopSessionsTimer.callOnce(kKillSessionTimeout);
	} else {
		for (auto i = 0; i != int(_sentPerDcIndex.size()); ++i) {
			_api->instance().stopSession(MTP::uploadDcId(i));
		}
		_sentPerDcIndex.clear();
		_dcIndicesWithFastRequests.clear();
	}
}

QByteArray Uploader::readDocPart(not_null<Entry*> entry) {
	const auto checked = [&](QByteArray result) {
		if ((entry->file->type == SendMediaType::File
			|| entry->file->type == SendMediaType::ThemeFile
			|| entry->file->type == SendMediaType::Audio
			|| entry->file->type == SendMediaType::Round)
			&& entry->docSize <= kUseBigFilesFrom) {
			entry->md5Hash.feed(result.data(), result.size());
		}
		if (result.isEmpty()
			|| (result.size() > entry->docPartSize)
			|| ((result.size() < entry->docPartSize
				&& entry->docPartsSent + 1 != entry->docPartsCount))) {
			return QByteArray();
		}
		return result;
	};
	const auto &content = entry->file->content;
	if (!content.isEmpty()) {
		const auto offset = entry->docPartsSent * entry->docPartSize;
		return checked(content.mid(offset, entry->docPartSize));
	} else if (!entry->docFile) {
		const auto filepath = entry->file->filepath;
		entry->docFile = std::make_unique<QFile>(filepath);
		if (!entry->docFile->open(QIODevice::ReadOnly)) {
			return QByteArray();
		}
		// A resumed upload opens the doc at the byte offset of the
		// first part we still need to (re)send.
		if (entry->docPartsSent > 0) {
			entry->docFile->seek(
				int64(entry->docPartsSent) * entry->docPartSize);
			entry->docSentSize =
				int64(entry->docPartsSent) * entry->docPartSize;
		}
	}
	return checked(entry->docFile->read(entry->docPartSize));
}

bool Uploader::canAddDcIndex() const {
	const auto count = int(_sentPerDcIndex.size());
	return (count < UploadLimits::kSessionsCount)
		&& (count == int(_dcIndicesWithFastRequests.size()));
}

std::optional<uchar> Uploader::chooseDcIndexForNextRequest(
		const base::flat_set<uchar> &used) {
	for (auto i = 0, count = int(_sentPerDcIndex.size()); i != count; ++i) {
		if (!_sentPerDcIndex[i] && !used.contains(i)) {
			return i;
		}
	}
	if (canAddDcIndex()) {
		const auto result = int(_sentPerDcIndex.size());
		_sentPerDcIndex.push_back(0);
		_dcIndicesWithFastRequests.clear();
		_latestDcIndexAdded = crl::now();

		DEBUG_LOG(("Uploader: Added dc index %1.").arg(result));
		return result;
	}
	auto result = std::optional<int>();
	for (auto i = 0, count = int(_sentPerDcIndex.size()); i != count; ++i) {
		if (!used.contains(i)
			&& (!result.has_value()
				|| _sentPerDcIndex[i] < _sentPerDcIndex[*result])) {
			result = i;
		}
	}
	return result;
}

Uploader::Entry *Uploader::chooseEntryForNextRequest() {
	if (!_pendingFromRemovedDcIndices.empty()) {
		const auto itemId = _pendingFromRemovedDcIndices.front().itemId;
		const auto i = ranges::find(_queue, itemId, &Entry::itemId);
		if (i != end(_queue) && !i->paused) {
			return &*i;
		}
	}

	for (auto i = begin(_queue); i != end(_queue); ++i) {
		if (i->paused || i->preparing) {
			continue;
		}
		if (i->partsSent < i->parts->size()
			|| i->docPartsSent < i->docPartsCount) {
			return &*i;
		}
	}
	return nullptr;
}

auto Uploader::sendPart(not_null<Entry*> entry, uchar dcIndex)
-> SendResult {
	if (!_pendingFromRemovedDcIndices.empty()
		&& _pendingFromRemovedDcIndices.front().itemId == entry->itemId) {
		return sendPendingPart(entry, dcIndex);
	}
	// Pending parts of a paused entry wait until it resumes; the current
	// entry simply sends its own next part instead.
	return (entry->partsSent < entry->parts->size())
		? sendSlicedPart(entry, dcIndex)
		: sendDocPart(entry, dcIndex);
}

template <typename Prepared>
void Uploader::sendPreparedRequest(Prepared &&prepared, Request &&request) {
	auto &sentInSession = _sentPerDcIndex[request.dcIndex];
	const auto queued = sentInSession;
	sentInSession += int(request.bytes.size());

	const auto requestId = _api->request(
		std::move(prepared)
	).done([=](const MTPBool &result, mtpRequestId requestId) {
		partLoaded(result, requestId);
	}).fail([=](const MTP::Error &error, mtpRequestId requestId) {
		partFailed(error, requestId);
	}).toDC(MTP::uploadDcId(request.dcIndex)).send();

	request.sent = crl::now();
	request.queued = queued;
	_requests.emplace(requestId, std::move(request));
}

auto Uploader::sendPendingPart(not_null<Entry*> entry, uchar dcIndex)
-> SendResult {
	Expects(!_pendingFromRemovedDcIndices.empty());
	Expects(_pendingFromRemovedDcIndices.front().itemId == entry->itemId);

	auto request = std::move(_pendingFromRemovedDcIndices.front());
	_pendingFromRemovedDcIndices.erase(begin(_pendingFromRemovedDcIndices));

	const auto part = request.part;
	const auto bytes = request.bytes;
	request.dcIndex = dcIndex;
	if (request.bigPart) {
		sendPreparedRequest(MTPupload_SaveBigFilePart(
			MTP_long(entry->file->id),
			MTP_int(part),
			MTP_int(entry->docPartsCount),
			MTP_bytes(bytes)
		), std::move(request));
	} else {
		const auto id = request.docPart ? entry->file->id : entry->partsOfId;
		sendPreparedRequest(MTPupload_SaveFilePart(
			MTP_long(id),
			MTP_int(part),
			MTP_bytes(bytes)
		), std::move(request));
	}
	return SendResult::Success;
}

auto Uploader::sendDocPart(not_null<Entry*> entry, uchar dcIndex)
-> SendResult {
	const auto itemId = entry->itemId;
	const auto alreadySent = _sentPerDcIndex[dcIndex];
	const auto willProbablyBeSent = entry->docPartSize;
	if (alreadySent + willProbablyBeSent > UploadLimits::kMaxBytesPerSession) {
		return SendResult::DcIndexFull;
	}

	Assert(entry->docPartsSent < entry->docPartsCount);

	const auto partBytes = readDocPart(entry);
	if (partBytes.isEmpty()) {
		failed(itemId);
		return SendResult::Failed;
	}
	const auto part = entry->docPartsSent++;
	++entry->docPartsWaiting;

	const auto send = [&](auto &&request, bool big) {
		sendPreparedRequest(std::move(request), {
			.itemId = itemId,
			.bytes = partBytes,
			.part = part,
			.dcIndex = dcIndex,
			.docPart = true,
			.bigPart = big,
		});
	};
	if (entry->docSize > kUseBigFilesFrom) {
		send(MTPupload_SaveBigFilePart(
			MTP_long(entry->file->id),
			MTP_int(part),
			MTP_int(entry->docPartsCount),
			MTP_bytes(partBytes)
		), true);
	} else {
		send(MTPupload_SaveFilePart(
			MTP_long(entry->file->id),
			MTP_int(part),
			MTP_bytes(partBytes)
		), false);
	}
	return SendResult::Success;
}

auto Uploader::sendSlicedPart(not_null<Entry*> entry, uchar dcIndex)
-> SendResult {
	const auto itemId = entry->itemId;
	const auto alreadySent = _sentPerDcIndex[dcIndex];
	const auto willBeSent = entry->parts->at(entry->partsSent).size();
	if (alreadySent + willBeSent >= UploadLimits::kMaxBytesPerSession) {
		return SendResult::DcIndexFull;
	}

	++entry->partsWaiting;
	const auto index = entry->partsSent++;
	const auto partBytes = entry->parts->at(index);
	sendPreparedRequest(MTPupload_SaveFilePart(
		MTP_long(entry->partsOfId),
		MTP_int(index),
		MTP_bytes(partBytes)
	), {
		.itemId = itemId,
		.bytes = partBytes,
		.part = index,
		.dcIndex = dcIndex,
	});
	return SendResult::Success;
}

void Uploader::maybeSend() {
	const auto stopping = _stopSessionsTimer.isActive();
	if (_queue.empty()) {
		if (!stopping) {
			_stopSessionsTimer.callOnce(kKillSessionTimeout);
		}
		return;
	} else if (stopping) {
		_stopSessionsTimer.cancel();
	}

	// Only free accounts are paced: premium is allowed a higher rate.
	const auto paced = !session().premium();

	const auto now = crl::now();
	if (paced) {
		if (_nextSendAt > now) {
			_nextTimer.callOnce(_nextSendAt - now);
			return;
		} else if (now - _nextSendAt >= UploadLimits::kPace) {
			_nextSendAt = now; // don't save up a burst after a stall
		}
	}

	const auto noDcIndicesUsed = base::flat_set<uchar>();
	auto stalled = false;
	while (true) {
		const auto entry = chooseEntryForNextRequest();
		const auto dcIndex = entry
			? chooseDcIndexForNextRequest(noDcIndicesUsed)
			: std::optional<uchar>();
		if (!entry || !dcIndex.has_value()) {
			stalled = true;
			break;
		}
		const auto result = sendPart(entry, *dcIndex);
		if (result == SendResult::DcIndexFull) {
			stalled = true;
			break;
		} else if (result != SendResult::Success) {
			continue; // If this entry failed, we try the next one.
		}
		if (paced) {
			_nextSendAt += UploadLimits::kPace;
			_sendPaceRemainder += UploadLimits::kPaceRemainder;
			if (_sendPaceRemainder >= UploadLimits::kRequestsPerSecond) {
				_sendPaceRemainder -= UploadLimits::kRequestsPerSecond;
				_nextSendAt += crl::time(1);
			}
			if (_nextSendAt > crl::now()) {
				break;
			}
		}
	}
	if (!paced) {
		_nextTimer.callOnce(kUnpacedRetryInterval);
	} else if (stalled) {
		_nextTimer.cancel();
	} else {
		_nextTimer.callOnce(std::max(_nextSendAt - crl::now(), crl::time(1)));
	}
}

void Uploader::cancel(FullMsgId itemId) {
	const auto i = ranges::find(
		_externalUploads,
		itemId,
		&ExternalUpload::itemId);
	if (i != end(_externalUploads)) {
		auto cancel = std::move(i->cancel);
		_externalUploads.erase(i);
		_documentFailed.fire_copy(itemId);
		notifyListChanged();
		if (cancel) {
			cancel();
		}
		resetPauseIfIdle();
		return;
	}
	if (const auto i = ranges::find(_queue, itemId, &Entry::itemId);
		i != end(_queue)) {
		clearAlbumResume(*i);
	}
	failed(itemId);
}

void Uploader::cancelAll() {
	auto external = base::take(_externalUploads);
	for (const auto &entry : external) {
		_documentFailed.fire_copy(entry.itemId);
	}
	while (!_queue.empty()) {
		failed(_queue.front().itemId);
	}
	clear();
	ResumeActivePaths().clear();
	unpause();
	_paused = false;
	notifyListChanged();
	for (const auto &entry : external) {
		if (entry.cancel) {
			entry.cancel();
		}
	}
}

void Uploader::pause(FullMsgId itemId) {
	const auto i = ranges::find(
		_externalUploads,
		itemId,
		&ExternalUpload::itemId);
	if (i != end(_externalUploads)) {
		i->paused = true;
		if (i->setPaused) {
			i->setPaused(true);
		}
		setPausedState(itemId, true);
		saveResumeState(true);
		notifyListChanged();
		return;
	}
	auto found = false;
	for (auto &entry : _queue) {
		if (entry.itemId == itemId) {
			entry.paused = true;
			found = true;
		}
	}
	if (found) {
		setPausedState(itemId, true);
	}
}

void Uploader::setPausedState(FullMsgId itemId, bool paused) {
	const auto item = session().data().message(itemId);
	const auto media = item ? item->media() : nullptr;
	if (!media) {
		return;
	}
	const auto state = [&]() -> Data::UploadState* {
		if (const auto photo = media->photo()) {
			return photo->uploadingData.get();
		} else if (const auto document = media->document()) {
			return document->uploadingData.get();
		}
		return nullptr;
	}();
	if (!state || state->paused == paused) {
		return;
	}
	state->paused = paused;
	session().data().requestItemRepaint(item);
}

void Uploader::resetPauseIfIdle() {
	if (!_paused || anyUploads() || pendingResumeCount() > 0) {
		return;
	}
	_paused = false;
	notifyListChanged();
}

void Uploader::unpause() {
	for (auto &entry : _queue) {
		entry.paused = false;
		setPausedState(entry.itemId, false);
	}
	for (auto &entry : _externalUploads) {
		entry.paused = false;
		if (entry.setPaused) {
			entry.setPaused(false);
		}
		setPausedState(entry.itemId, false);
	}
	notifyListChanged();
	maybeFinishFront();
	maybeSend();
}

void Uploader::cancelRequests(FullMsgId itemId) {
	for (auto i = begin(_requests); i != end(_requests);) {
		if (i->second.itemId == itemId) {
			const auto bytes = int(i->second.bytes.size());
			_sentPerDcIndex[i->second.dcIndex] -= bytes;
			_api->request(i->first).cancel();
			i = _requests.erase(i);
		} else {
			++i;
		}
	}
	_pendingFromRemovedDcIndices.erase(ranges::remove(
		_pendingFromRemovedDcIndices,
		itemId,
		&Request::itemId
	), end(_pendingFromRemovedDcIndices));
}

void Uploader::cancelAllRequests() {
	for (const auto &[requestId, request] : base::take(_requests)) {
		_api->request(requestId).cancel();
	}
	ranges::fill(_sentPerDcIndex, 0);
}

void Uploader::clear() {
	for (auto &entry : _queue) {
		if (entry.cancelPreparing) {
			entry.cancelPreparing->store(true);
		}
	}
	_transcodeQueue.list.clear();
	_archiveQueue.list.clear();
	_queue.clear();
	cancelAllRequests();
	stopSessions();
	_stopSessionsTimer.cancel();
}

Uploader::Request Uploader::finishRequest(mtpRequestId requestId) {
	const auto taken = _requests.take(requestId);
	Assert(taken.has_value());

	_sentPerDcIndex[taken->dcIndex] -= int(taken->bytes.size());
	return *taken;
}

void Uploader::partLoaded(const MTPBool &result, mtpRequestId requestId) {
	const auto request = finishRequest(requestId);

	const auto bytes = int(request.bytes.size());
	const auto itemId = request.itemId;

	if (mtpIsFalse(result)) { // failed to upload current file
		failed(itemId);
		return;
	}

	const auto i = ranges::find(_queue, itemId, &Entry::itemId);
	Assert(i != end(_queue));
	auto &entry = *i;

	const auto now = crl::now();
	const auto duration = now - request.sent;
	const auto fast = (duration < kFastRequestThreshold);
	const auto slowish = !fast;
	const auto slow = (duration >= kSlowRequestThreshold);

	if (slowish) {
		_dcIndicesWithFastRequests.clear();
		if (slow) {
			const auto elapsed = (now - _latestDcIndexRemoved);
			const auto remove = (elapsed >= kWaitForNormalizeTimeout);
			if (remove && _sentPerDcIndex.size() > 1) {
				DEBUG_LOG(("Uploader: Slow request, removing dc index."));
				removeDcIndex();
				_latestDcIndexRemoved = now;
			} else {
				DEBUG_LOG(("Uploader: Slow request, clear fast records."));
			}
		} else {
			DEBUG_LOG(("Uploader: Slow-ish request, clear fast records."));
		}
	} else if (request.sent > _latestDcIndexAdded
		&& (request.queued + bytes >= kAcceptAsFastIfTotalAtLeast)) {
		if (_dcIndicesWithFastRequests.emplace(request.dcIndex).second) {
			DEBUG_LOG(("Uploader: Mark %1 of %2 as fast."
				).arg(request.dcIndex
				).arg(_sentPerDcIndex.size()));
		}
	}

	if (request.docPart) {
		--entry.docPartsWaiting;
		entry.docSentSize += bytes;
	} else {
		--entry.partsWaiting;
		entry.sentSize += bytes;
	}
	saveResumeState();

	if (request.nonPremiumDelayed) {
		_nonPremiumDelays.fire_copy(itemId);
	}

	const auto step = UploadLimits::ProgressUiStep(
		(entry.file->type == SendMediaType::Photo)
			? entry.file->partssize
			: entry.file->filesize);
	const auto shown = (request.docPart
		? entry.docSentSize
		: entry.sentSize) / step;
	const auto finalPart = request.docPart
		? (entry.docPartsWaiting <= 0)
		: (entry.partsWaiting <= 0);
	if (!finalPart && shown == entry.lastProgressUiStep) {
		if (!_queue.empty()) {
			maybeFinishFront();
		}
		maybeSend();
		return;
	}
	entry.lastProgressUiStep = shown;

	auto totalSent = int64(0);
	auto totalSize = int64(0);
	for (const auto &e : _queue) {
		totalSent += e.docSentSize + e.sentSize;
		totalSize += e.file ? e.file->filesize : 0;
	}
	_uploadProgress = UploadFileProgress{
		.fullId = itemId,
		.offset = totalSent,
		.size = totalSize,
		.partSize = 0,
	};

	if (entry.file->type == SendMediaType::Photo) {
		const auto photo = session().data().photo(entry.file->id);
		if (photo->uploading()) {
			photo->uploadingData->size = entry.file->partssize;
			photo->uploadingData->offset = entry.sentSize;
		}
		_photoProgress.fire_copy(itemId);
		_photoProgressInfo.fire_copy(UploadFileProgress{
			itemId,
			entry.sentSize,
			entry.file->partssize });
	} else if (entry.file->type == SendMediaType::File
		|| entry.file->type == SendMediaType::ThemeFile
		|| entry.file->type == SendMediaType::Audio
		|| entry.file->type == SendMediaType::Round) {
		const auto document = session().data().document(entry.file->id);
		if (document->uploading()) {
			document->uploadingData->offset = std::min(
				document->uploadingData->size,
				entry.docSentSize);
		}
		_documentProgress.fire_copy(itemId);
		_documentProgressInfo.fire_copy(UploadFileProgress{
			itemId,
			entry.docSentSize,
			document->size,
			entry.docPartSize });
	} else if (entry.file->type == SendMediaType::SecondaryFile) {
		_secondaryFileProgress.fire_copy({
			.fullId = itemId,
			.offset = entry.sentSize,
			.size = entry.file->partssize,
		});
	} else if (entry.file->type == SendMediaType::Secure) {
		_secureProgress.fire_copy({
			.fullId = itemId,
			.offset = entry.sentSize,
			.size = entry.file->partssize,
		});
	}
	if (const auto item = session().data().message(itemId)) {
		session().data().requestItemRepaint(item);
	}

	if (!_queue.empty()) {
		maybeFinishFront();
	}
	maybeSend();
}

void Uploader::removeDcIndex() {
	Expects(_sentPerDcIndex.size() > 1);

	const auto dcIndex = int(_sentPerDcIndex.size()) - 1;
	for (auto i = begin(_requests); i != end(_requests);) {
		if (i->second.dcIndex == dcIndex) {
			const auto bytes = int(i->second.bytes.size());
			_sentPerDcIndex[dcIndex] -= bytes;
			_api->request(i->first).cancel();
			_pendingFromRemovedDcIndices.push_back(std::move(i->second));
			i = _requests.erase(i);
		} else {
			++i;
		}
	}
	Assert(_sentPerDcIndex.back() == 0);
	_sentPerDcIndex.pop_back();
	_dcIndicesWithFastRequests.remove(dcIndex);
	_api->instance().stopSession(MTP::uploadDcId(dcIndex));
	DEBUG_LOG(("Uploader: Removed dc index %1.").arg(dcIndex));
}

void Uploader::maybeFinishFront() {
	auto safe = begin(_queue);
	while (safe != end(_queue)) {
		if (safe->partsSent >= safe->parts->size()
			&& safe->docPartsSent >= safe->docPartsCount
			&& !safe->partsWaiting
			&& !safe->docPartsWaiting) {
			// Finish every complete entry, paused ones included: all parts are
			// already sent, so a resume cannot add anything.
			finishEntry(safe);
			safe = begin(_queue);
		} else {
			++safe;
		}
	}
}

void Uploader::finishEntry(std::vector<Entry>::iterator i) {
	Expects(i != end(_queue));

	saveResumeState(true);
	auto entry = std::move(*i);
	_queue.erase(i);
	_uploadListChanges.fire(rpl::empty_value{});
	if (entry.file) {
		auto started = int64(base::unixtime::now()) * 1000;
		if (const auto item = session().data().message(entry.itemId)) {
			started = int64(item->date()) * 1000;
		}
		auto info = FinishedUpload{
			.itemId = entry.itemId,
			.filename = entry.file->filepath,
			.started = started,
			.jobIndex = entry.jobIndex,
			.batchId = UploadBatchId(entry.file),
			.resumeTransferId = entry.file->resumeTransferId,
		};
		if (IsServerMsgId(entry.itemId.msg)) {
			clearResumeState(
				entry.itemId.peer,
				entry.file->resumeTransferId,
				entry.file->filepath);
			commitFinishedUpload(std::move(info));
		} else {
			_awaitingFinishedUploads.emplace(
				entry.itemId,
				std::move(info));
			if (!EnhancedForward::isEnhancedUpload(entry.itemId)) {
				_jobCounterChanged.fire({});
			}
			notifyListChanged();
		}
	}

	const auto options = entry.file
		? entry.file->to.options
		: Api::SendOptions();
	const auto edit = entry.file &&
		entry.file->to.replaceMediaOf;
	const auto attachedStickers = entry.file
		? entry.file->attachedStickers
		: std::vector<MTPInputDocument>();
	if (entry.file->type == SendMediaType::Photo) {
		const auto photo = session().data().photo(entry.file->id);
		if (photo && photo->uploadingData) {
			photo->uploadingData = nullptr;
		}
		auto photoFilename = entry.file->filename;
		if (!photoFilename.endsWith(u".jpg"_q, Qt::CaseInsensitive)) {
			// Server has some extensions checking for inputMediaUploadedPhoto,
			// so force the extension to be .jpg anyway. It doesn't matter,
			// because the filename from inputFile is not used anywhere.
			photoFilename += u".jpg"_q;
		}
		const auto md5 = entry.file->filemd5;
		const auto file = MTP_inputFile(
			MTP_long(entry.partsOfId),
			MTP_int(entry.parts->size()),
			MTP_string(photoFilename),
			MTP_bytes(md5));
		auto ready = UploadedMedia{
			.id = entry.file->id,
			.fullId = entry.itemId,
			.info = {
				.file = file,
				.attachedStickers = attachedStickers,
			},
			.options = options,
			.edit = edit,
		};
		const auto i = _videoWaitingCover.find(entry.itemId);
		if (i != end(_videoWaitingCover)) {
			uploadCoverAsPhoto(i->second.fullId, std::move(ready));
		} else {
			_photoReady.fire(std::move(ready));
		}
		if (entry.file->filepath.contains("ForwardTemp")
			&& !entry.file->filepath.isEmpty()) {
			EnhancedForward::RemoveEfTempFile(entry.file->filepath);
		}
	} else if (entry.file->type == SendMediaType::SecondaryFile) {
		_secondaryFileReady.fire({
			.id = entry.file->id,
			.fullId = entry.itemId,
			.info = {
				.file = MTP_inputFile(
					MTP_long(entry.file->id),
					MTP_int(entry.parts->size()),
					MTP_string(entry.file->filename),
					MTP_bytes(entry.file->filemd5)),
			},
			.options = options,
		});
	} else if (entry.file->type == SendMediaType::File
		|| entry.file->type == SendMediaType::ThemeFile
		|| entry.file->type == SendMediaType::Audio
		|| entry.file->type == SendMediaType::Round) {
		const auto document = session().data().document(entry.file->id);
		if (document && document->uploadingData) {
			document->uploadingData = nullptr;
		}
		QByteArray docMd5(32, Qt::Uninitialized);
		hashMd5Hex(entry.md5Hash.result(), docMd5.data());

		const auto file = (entry.docSize > kUseBigFilesFrom)
			? MTP_inputFileBig(
				MTP_long(entry.file->id),
				MTP_int(entry.docPartsCount),
				MTP_string(entry.file->filename))
			: MTP_inputFile(
				MTP_long(entry.file->id),
				MTP_int(entry.docPartsCount),
				MTP_string(entry.file->filename),
				MTP_bytes(docMd5));
		const auto thumb = [&]() -> std::optional<MTPInputFile> {
			if (entry.parts->empty() || entry.skipThumb) {
				return std::nullopt;
			}
			const auto thumbFilename = entry.file->thumbname;
			const auto thumbMd5 = entry.file->thumbmd5;
			return MTP_inputFile(
				MTP_long(entry.partsOfId),
				MTP_int(entry.parts->size()),
				MTP_string(thumbFilename),
				MTP_bytes(thumbMd5));
		}();
		auto ready = UploadedMedia{
			.id = entry.file->id,
			.fullId = entry.itemId,
			.info = {
				.file = file,
				.thumb = thumb,
				.attachedStickers = attachedStickers,
				.forceFile = entry.file->forceFile,
			},
			.options = options,
			.edit = edit,
		};
		if (entry.file->coverInput) {
			ready.info.videoCover = entry.file->coverInput;
			_documentReady.fire(std::move(ready));
		} else if (entry.file->videoCover) {
			uploadVideoCover(std::move(ready), entry.file->videoCover);
		} else {
			_documentReady.fire(std::move(ready));
			if (entry.file->filepath.contains("ForwardTemp")
				&& !entry.file->filepath.isEmpty()) {
				entry.docFile.reset();
				EnhancedForward::RemoveEfTempFile(entry.file->filepath);
			}
		}
	} else if (entry.file->type == SendMediaType::Secure) {
		_secureReady.fire({
			entry.itemId,
			entry.file->id,
			int(entry.parts->size()),
		});
	}

	if (IsDedupUploadType(entry.file->type)) {
		const auto it = _uploadPendingByItem.find(entry.itemId);
		if (it != _uploadPendingByItem.end()) {
			const auto pending = it.value();
			if (!pending.hash.isEmpty()) {
				// The row was registered with status 'u' when the upload
				// started. Mark it finished and keep the local id for the
				// writeback that will replace it with the real server id.
				const auto documentId = pending.documentId
					? pending.documentId
					: entry.file->id;
				if (documentId) {
					Core::App().downloadManager().dedupDb().insert(
						Data::DedupDb::Table::Uploads,
						{
							.hash = pending.hash,
							.documentId = documentId,
							.isPhoto = pending.isPhoto,
							.status = u"f"_q,
						});
					_uploadPendingDocIds[documentId] = pending.hash;
				}
				_uploadPendingHashes.remove(pending.hash);
			}
			_uploadPendingByItem.erase(it);
		}
	}
	resetPauseIfIdle();
}

void Uploader::partFailed(const MTP::Error &error, mtpRequestId requestId) {
	const auto request = finishRequest(requestId);
	const auto type = error.type();
	if (type.startsWith("FILE_PART_")) {
		const auto i = ranges::find(
			_queue,
			request.itemId,
			&Entry::itemId);
		if (i != end(_queue)) {
			i->partsSent = 0;
			i->docPartsSent = 0;
			i->sentSize = 0;
			i->docSentSize = 0;
			i->docFile = nullptr;
			saveResumeState(true);
			_uploadListChanges.fire(rpl::empty_value{});
			LOG(("Uploader: restarting upload from part 0 due to %1"
				).arg(type));
			if (!_nextTimer.isActive()) {
				maybeSend();
			}
			return;
		}
	}
	failed(request.itemId);
}

void Uploader::uploadVideoCover(
		UploadedMedia &&video,
		std::shared_ptr<FilePrepareResult> videoCover) {
	const auto coverId = FullMsgId(
		videoCover->to.peer,
		session().data().nextLocalMessageId());
	_videoIdToCoverId.emplace(video.fullId, coverId);
	_videoWaitingCover.emplace(coverId, std::move(video));

	upload(coverId, videoCover);
}

void Uploader::uploadCoverAsPhoto(
		FullMsgId videoId,
		UploadedMedia &&cover) {
	const auto coverId = cover.fullId;
	_api->request(MTPmessages_UploadMedia(
		MTP_flags(0),
		MTPstring(), // business_connection_id
		session().data().peer(videoId.peer)->input(),
		MTP_inputMediaUploadedPhoto(
			MTP_flags(0),
			cover.info.file,
			MTP_vector<MTPInputDocument>(0),
			MTP_int(0),
			MTPInputDocument()) // video
	)).done([=](const MTPMessageMedia &result) {
		result.match([&](const MTPDmessageMediaPhoto &data) {
			const auto photo = data.vphoto();
			if (!photo || photo->type() != mtpc_photo) {
				failed(coverId);
				return;
			}
			const auto &fields = photo->c_photo();
			if (const auto coverId = _videoIdToCoverId.take(videoId)) {
				if (auto video = _videoWaitingCover.take(*coverId)) {
					video->info.videoCover = MTP_inputPhoto(
						fields.vid(),
						fields.vaccess_hash(),
						fields.vfile_reference());
					_documentReady.fire(std::move(*video));
				}
			}
		}, [&](const auto &) {
			failed(coverId);
		});
	}).fail([=] {
		failed(coverId);
	}).send();
}

Fn<std::optional<QByteArray>()> Uploader::serializeFinishedUploads() {
	return [this, weak = base::make_weak(this)]()
		-> std::optional<QByteArray> {
		const auto strong = weak.get();
		if (!strong) {
			return std::nullopt;
		}
		auto result = QByteArray();
		const auto count = _finishedUploadsList.size();
		const auto constant = sizeof(quint64) // itemId.peer
			+ sizeof(qint64) // itemId.msg
			+ sizeof(qint64) // started
			+ sizeof(qint32) // jobIndex
			+ sizeof(quint64); // batchId
		auto size = sizeof(qint32) // version
			+ sizeof(qint32) // count
			+ count * constant
			+ sizeof(qint32); // jobId
		for (const auto &upload : _finishedUploadsList) {
			size += Serialize::stringSize(upload.filename);
		}
		result.reserve(size);

		auto stream = QDataStream(&result, QIODevice::WriteOnly);
		stream.setVersion(QDataStream::Qt_5_1);
		stream << qint32(-2) << qint32(int(count));
		for (const auto &upload : _finishedUploadsList) {
			stream
				<< quint64(upload.itemId.peer.value)
				<< qint64(upload.itemId.msg.bare)
				<< qint64(upload.started)
				<< upload.filename
				<< qint32(upload.jobIndex)
				<< quint64(upload.batchId);
		}
		stream << qint32(_jobId);
		stream.device()->close();

		return result;
	};
}

void Uploader::loadFinishedUploadsFromAccount() {
	const auto serialized = session().account().local().uploadsSerialized();
	if (serialized.isEmpty()) {
		return;
	}

	QDataStream stream(serialized);
	stream.setVersion(QDataStream::Qt_5_1);

	auto count = qint32();
	stream >> count;
	if (stream.status() != QDataStream::Ok) {
		return;
	}
	const auto legacy = (count >= 0);
	auto v2 = false;
	if (!legacy) {
		if (count == -2) {
			v2 = true;
		} else if (count != -1) {
			return;
		}
		stream >> count;
	}
	if (stream.status() != QDataStream::Ok
		|| count < 0
		|| count > 99'999) {
		return;
	}
	for (auto i = 0; i != count; ++i) {
		auto peerIdValue = quint64();
		auto msgIdBare = qint64();
		auto started = qint64();
		auto filename = QString();
		stream
			>> peerIdValue
			>> msgIdBare
			>> started
			>> filename;
		auto jobIndex = qint32(0);
		auto batchId = quint64(0);
		if (!legacy) {
			stream >> jobIndex;
			if (v2) {
				stream >> batchId;
			}
		}
		if (stream.status() != QDataStream::Ok) {
			return;
		}
		const auto itemId = FullMsgId(PeerId(peerIdValue), MsgId(msgIdBare));
		if (EnhancedForward::isEnhancedTempUpload(&session(), filename)) {
			// Enhanced-Forward uploads are tracked by the forward pipeline
			// itself; never restore them as finished uploads.
			continue;
		}
		_finishedUploads.emplace(itemId);
		_finishedUploadsList.push_back({
			.itemId = itemId,
			.filename = filename,
			.started = started,
			.jobIndex = legacy ? 0 : int(jobIndex),
			.batchId = v2 ? batchId : uint64(0),
		});
	}
	if (legacy) {
		_jobId = 1;
	} else if (!stream.atEnd()) {
		stream >> _jobId;
	}
}

void Uploader::commitFinishedUpload(FinishedUpload &&upload) {
	_finishedUploads.emplace(upload.itemId);
	_finishedUploadsList.push_back(std::move(upload));
	_finishedUploadAdded.fire_copy(upload.itemId);
	_jobCounterChanged.fire({});
	notifyListChanged();
	session().account().local().updateUploads(serializeFinishedUploads());
}

void Uploader::saveResumeState(bool force) {
	const auto now = crl::now();
	auto sent = int64(0);
	for (const auto &entry : _queue) {
		sent += entry.docSentSize + entry.sentSize;
	}
	if (sent < _lastResumeSavedSent) {
		_lastResumeSavedSent = sent;
	}
	if (!force
		&& (now - _lastResumeSave) < UploadLimits::kResumeSaveInterval
		&& (sent - _lastResumeSavedSent) < UploadLimits::kResumeSaveProgress) {
		return;
	}
	_lastResumeSave = now;
	_lastResumeSavedSent = sent;
	auto &db = Core::App().downloadManager().dedupDb();
	for (const auto &entry : _queue) {
		const auto &file = entry.file;
		if (!file || file->filepath.isEmpty()
			|| IsEnhancedForwardTempPath(file->filepath)
			|| EnhancedForward::isEnhancedUpload(entry.itemId)
			|| entry.preparing) {
			continue;
		}
		const auto type = file->type;
		const auto document = (type == SendMediaType::File
			|| type == SendMediaType::ThemeFile
			|| type == SendMediaType::Audio
			|| type == SendMediaType::Round);
		if (type != SendMediaType::Photo && !document) {
			continue;
		}
		if (!file->resumeTransferId) {
			file->resumeTransferId = base::RandomValue<uint64>()
				& 0x7FFFFFFFFFFFFFFFULL;
		}
		const auto thumbPartsSent = std::max(
			int(entry.partsSent) - int(entry.partsWaiting),
			0);
		const auto docPartsSent = std::max(
			int(entry.docPartsSent) - int(entry.docPartsWaiting),
			0);
		const auto partSize = document
			? entry.docPartSize
			: int(UploadLimits::kPhotoPartSize);
		db.insertUlResume(MakeUlResumeRecord(
			*file,
			session().uniqueId(),
			entry.itemId.peer.value,
			file->to.options.botUse,
			partSize,
			thumbPartsSent,
			entry.sentSize,
			document ? docPartsSent : 0,
			document ? entry.docSentSize : 0));
	}
	for (const auto &entry : _externalUploads) {
		if (force && entry.saveResume) {
			entry.saveResume();
		}
	}
}

void Uploader::clearResumeState(
		PeerId peerId,
		uint64 transferId,
		const QString &filePath) {
	ResumeActivePaths().erase(filePath);
	auto &db = Core::App().downloadManager().dedupDb();
	if (transferId) {
		db.removeUlResumeById(session().uniqueId(), transferId);
	} else {
		db.removeUlResume(
			session().uniqueId(),
			peerId.value,
			0,
			filePath);
	}
	resetPauseIfIdle();
}

void Uploader::clearAlbumResume(const Entry &entry) {
	const auto album = entry.file ? entry.file->album.lock() : nullptr;
	if (!album) {
		return;
	}
	auto &db = Core::App().downloadManager().dedupDb();
	const auto records = db.loadAllUlResume(session().uniqueId());
	for (const auto &record : records) {
		if (record.albumGroupId != album->groupId) {
			continue;
		}
		const auto active = ranges::any_of(_queue, [&](const Entry &e) {
			return e.file
				&& e.file->resumeTransferId
				&& e.file->resumeTransferId == record.transferId;
		});
		if (!active) {
			db.removeUlResume(
				record.sessionId,
				record.peerId,
				record.transferId,
				record.path);
		}
	}
}

int Uploader::pendingResumeCount() const {
	auto count = 0;
	auto &db = Core::App().downloadManager().dedupDb();
	for (const auto &record : db.loadAllUlResume(session().uniqueId())) {
		if (IsEnhancedForwardTempPath(record.path)) {
			continue;
		}
		if (!QFileInfo::exists(record.path)) {
			continue;
		}
		++count;
	}
	return count;
}

rpl::producer<> Uploader::loadingListChanges() const {
	return _uploadListChanges.events();
}

void Uploader::notifyListChanged() {
	_uploadListChanges.fire(rpl::empty_value{});
}

rpl::producer<> Uploader::finishedUploadsCleared() const {
	return _finishedUploadsCleared.events();
}

rpl::producer<UploadFileProgress> Uploader::uploadProgressValue() const {
	return _uploadProgress.value();
}

bool Uploader::anyUploads() const {
	return !_queue.empty() || !_externalUploads.empty();
}

bool Uploader::anyUploadsPaused() const {
	return _paused
		|| ranges::any_of(_queue, &Entry::paused)
		|| ranges::any_of(_externalUploads, &ExternalUpload::paused);
}

bool Uploader::anyActiveUploads() const {
	return ranges::any_of(_queue, [](const Entry &entry) {
		return !entry.paused;
	}) || ranges::any_of(_externalUploads, [](const ExternalUpload &entry) {
		return !entry.paused;
	});
}

bool Uploader::isPaused() const {
	return _paused;
}

bool Uploader::isUploadPaused(FullMsgId itemId) const {
	for (const auto &entry : _queue) {
		if (entry.itemId == itemId) {
			return entry.paused;
		}
	}
	for (const auto &entry : _externalUploads) {
		if (entry.itemId == itemId) {
			return entry.paused;
		}
	}
	return false;
}

int Uploader::queueSize() const {
	return int(_queue.size() + _externalUploads.size());
}

bool Uploader::wasUploaded(FullMsgId itemId) const {
	return _finishedUploads.contains(itemId)
		|| _awaitingFinishedUploads.contains(itemId);
}

int Uploader::anyFinishedUploads() const {
	return int(_finishedUploads.size());
}

int Uploader::jobTotal() const {
	auto result = 0;
	for (const auto &entry : _queue) {
		if (entry.jobIndex == _jobId
			&& !EnhancedForward::isEnhancedUpload(entry.itemId)) {
			++result;
		}
	}
	for (const auto &[itemId, upload] : _awaitingFinishedUploads) {
		if (upload.jobIndex == _jobId
			&& !EnhancedForward::isEnhancedUpload(itemId)) {
			++result;
		}
	}
	for (const auto &upload : _finishedUploadsList) {
		if (upload.jobIndex == _jobId
			&& !EnhancedForward::isEnhancedUpload(upload.itemId)) {
			++result;
		}
	}
	return result;
}

int Uploader::jobDone() const {
	auto result = 0;
	for (const auto &[itemId, upload] : _awaitingFinishedUploads) {
		if (upload.jobIndex == _jobId
			&& !EnhancedForward::isEnhancedUpload(itemId)) {
			++result;
		}
	}
	for (const auto &upload : _finishedUploadsList) {
		if (upload.jobIndex == _jobId
			&& !EnhancedForward::isEnhancedUpload(upload.itemId)) {
			++result;
		}
	}
	return result;
}

rpl::producer<> Uploader::jobCounterChanged() const {
	return _jobCounterChanged.events();
}

void Uploader::clearFinishedUploads() {
	for (const auto &[itemId, upload] : _awaitingFinishedUploads) {
		clearResumeState(
			itemId.peer,
			upload.resumeTransferId,
			upload.filename);
	}
	_finishedUploads.clear();
	_finishedUploadsList.clear();
	_awaitingFinishedUploads.clear();
	_finishedUploadsCleared.fire(rpl::empty_value{});
	_jobCounterChanged.fire({});
	notifyListChanged();
	session().account().local().updateUploads(serializeFinishedUploads());
}

rpl::producer<FullMsgId> Uploader::finishedUploadAdded() const {
	return _finishedUploadAdded.events();
}

rpl::producer<FullMsgId> Uploader::finishedUploadRemoved() const {
	return _finishedUploadRemoved.events();
}

bool Uploader::allFinished() const {
	return _queue.empty() && !_finishedUploads.empty();
}

const std::vector<Uploader::FinishedUpload> &Uploader::finishedUploadList() const {
	return _finishedUploadsList;
}

const base::flat_map<FullMsgId, Uploader::FinishedUpload>
&Uploader::awaitingFinishedUploads() const {
	return _awaitingFinishedUploads;
}

void Uploader::removeFinishedUpload(FullMsgId itemId) {
	if (const auto i = _awaitingFinishedUploads.find(itemId);
		i != end(_awaitingFinishedUploads)) {
		clearResumeState(
			i->second.itemId.peer,
			i->second.resumeTransferId,
			i->second.filename);
	}
	_finishedUploads.erase(itemId);
	_finishedUploadsList.erase(
		ranges::remove(_finishedUploadsList, itemId, &FinishedUpload::itemId),
		end(_finishedUploadsList));
	_awaitingFinishedUploads.erase(itemId);
	_jobCounterChanged.fire({});
	_finishedUploadRemoved.fire_copy(itemId);
	notifyListChanged();
	session().account().local().updateUploads(serializeFinishedUploads());
}

void Uploader::deleteFinishedUpload(FullMsgId itemId) {
	QString filenameToRemove;
	for (const auto &entry : _finishedUploadsList) {
		if (entry.itemId == itemId) {
			filenameToRemove = entry.filename;
			break;
		}
	}
	if (!filenameToRemove.isEmpty()
		&& QFileInfo::exists(filenameToRemove)) {
		Platform::File::MoveToTrash(filenameToRemove);
	}
	removeFinishedUpload(itemId);
}

void Uploader::deleteAllFinishedUploads() {
	for (const auto &entry : _finishedUploadsList) {
		if (!entry.filename.isEmpty()
			&& QFileInfo::exists(entry.filename)) {
			Platform::File::MoveToTrash(entry.filename);
		}
	}
	clearFinishedUploads();
}

std::vector<Uploader::UiUploadInfo> Uploader::activeUploads() const {
	auto result = std::vector<UiUploadInfo>();
	result.reserve(_queue.size() + _externalUploads.size());
	for (const auto &entry : _queue) {
		auto info = UiUploadInfo();
		info.itemId = entry.itemId;
		if (entry.file) {
			info.filename = entry.file->filepath;
			info.total = entry.file->filesize;
			info.offset = entry.docSentSize + entry.sentSize;
			info.batchId = UploadBatchId(entry.file);
		}
		info.paused = entry.paused;
		result.push_back(std::move(info));
	}
	for (const auto &entry : _externalUploads) {
		result.push_back({
			.itemId = entry.itemId,
			.filename = entry.path.isEmpty() ? entry.name : entry.path,
			.total = entry.total,
			.offset = entry.offset,
			.paused = entry.paused,
			.batchId = entry.batchId,
		});
	}
	return result;
}

void Uploader::setExternalUpload(ExternalUpload info) {
	const auto i = ranges::find(
		_externalUploads,
		info.itemId,
		&ExternalUpload::itemId);
	const auto wasPaused = (i != end(_externalUploads)) && i->paused;
	if (_paused || wasPaused) {
		info.paused = true;
	}
	if (i != end(_externalUploads)) {
		*i = std::move(info);
	} else {
		_externalUploads.push_back(std::move(info));
	}
	notifyListChanged();
}

void Uploader::updateExternalUpload(FullMsgId itemId, int64 offset) {
	const auto i = ranges::find(
		_externalUploads,
		itemId,
		&ExternalUpload::itemId);
	if (i == end(_externalUploads)) {
		return;
	}
	i->offset = offset;
	_uploadProgress = UploadFileProgress{
		.fullId = itemId,
		.offset = offset,
		.size = i->total,
		.partSize = 0,
	};
	saveResumeState();
}

void Uploader::setExternalUploadCancel(
		FullMsgId itemId,
		Fn<void()> cancel) {
	const auto i = ranges::find(
		_externalUploads,
		itemId,
		&ExternalUpload::itemId);
	if (i != end(_externalUploads)) {
		i->cancel = std::move(cancel);
	}
}

void Uploader::setExternalUploadPause(
		FullMsgId itemId,
		Fn<void(bool)> setPaused) {
	const auto i = ranges::find(
		_externalUploads,
		itemId,
		&ExternalUpload::itemId);
	if (i == end(_externalUploads)) {
		return;
	}
	i->setPaused = std::move(setPaused);
	if (i->paused) {
		if (i->setPaused) {
			i->setPaused(true);
		}
		setPausedState(itemId, true);
	}
}

void Uploader::setExternalUploadSaveResume(
		FullMsgId itemId,
		Fn<void()> saveResume) {
	const auto i = ranges::find(
		_externalUploads,
		itemId,
		&ExternalUpload::itemId);
	if (i == end(_externalUploads)) {
		return;
	}
	i->saveResume = std::move(saveResume);
}

void Uploader::removeExternalUpload(FullMsgId itemId) {
	const auto i = ranges::find(
		_externalUploads,
		itemId,
		&ExternalUpload::itemId);
	if (i == end(_externalUploads)) {
		return;
	}
	_externalUploads.erase(i);
	notifyListChanged();
	resetPauseIfIdle();
}

void Uploader::finishExternalUpload(FullMsgId itemId, FullMsgId realId) {
	const auto i = ranges::find(
		_externalUploads,
		itemId,
		&ExternalUpload::itemId);
	if (i == end(_externalUploads)) {
		return;
	}
	auto entry = std::move(*i);
	_externalUploads.erase(i);
	if (!IsServerMsgId(realId.msg)) {
		notifyListChanged();
		resetPauseIfIdle();
		return;
	}
	auto started = int64(base::unixtime::now()) * 1000;
	if (const auto item = session().data().message(realId)) {
		if (const auto date = int64(item->date()) * 1000) {
			started = date;
		}
	}
	commitFinishedUpload({
		.itemId = realId,
		.filename = entry.path,
		.started = started,
		.jobIndex = -1, // bot uploads never join the bottom-bar job counters
		.batchId = entry.batchId,
	});
	resetPauseIfIdle();
}

std::vector<Uploader::UiPendingUpload> Uploader::pendingUploads() const {
	auto result = std::vector<UiPendingUpload>();
	for (const auto &record : Core::App().downloadManager().dedupDb().loadAllUlResume(session().uniqueId())) {
		if (IsEnhancedForwardTempPath(record.path)) {
			continue;
		}
		if (!QFileInfo::exists(record.path)) {
			continue;
		}
		auto info = UiPendingUpload();
		info.filename = QFileInfo(record.path).fileName();
		info.path = record.path;
		info.total = record.filesize
			? record.filesize
			: QFileInfo(record.path).size();
		info.sent = record.sentSize + record.docSentSize;
		info.itemId = FullMsgId(PeerId(record.peerId), MsgId(0));
		result.push_back(std::move(info));
	}
	return result;
}

QString Uploader::firstUploadName() const {
	auto fallback = QString();
	const auto consider = [&](const QString &name, bool started) {
		if (name.isEmpty()) {
			return false;
		}
		if (fallback.isEmpty()) {
			fallback = name;
		}
		return started;
	};
	for (const auto &entry : _queue) {
		const auto &file = entry.file;
		if (!file || EnhancedForward::isEnhancedUpload(entry.itemId)) {
			continue;
		}
		const auto name = !file->filename.isEmpty()
			? file->filename
			: QFileInfo(file->filepath).fileName();
		if (consider(name, (entry.docSentSize + entry.sentSize) > 0)) {
			return name;
		}
	}
	for (const auto &entry : _externalUploads) {
		if (consider(entry.name, entry.offset > 0)) {
			return entry.name;
		}
	}
	return fallback;
}

QString Uploader::firstPendingUploadName() const {
	for (const auto &record : Core::App().downloadManager().dedupDb().loadAllUlResume(session().uniqueId())) {
		if (IsEnhancedForwardTempPath(record.path)) {
			continue;
		}
		if (QFileInfo::exists(record.path)) {
			return QFileInfo(record.path).fileName();
		}
	}
	return QString();
}

void Uploader::pauseAllUploads() {
	_paused = true;
	for (auto &entry : _queue) {
		entry.paused = true;
		setPausedState(entry.itemId, true);
	}
	for (auto &entry : _externalUploads) {
		entry.paused = true;
		if (entry.setPaused) {
			entry.setPaused(true);
		}
		setPausedState(entry.itemId, true);
	}
	Core::App().downloadManager().clearFingerprintCache();
	saveResumeState(true);
	notifyListChanged();
}

void Uploader::offerResumePaused() {
	_paused = true;
	notifyListChanged();
}

void Uploader::resumeAllUploads() {
	_paused = false;
	saveResumeState(true);
	if (_queue.empty()) {
		resumeEntriesFromDb();
	}
	unpause();
}

void Uploader::queueResumeForLater() {
	_paused = true;
	for (auto &entry : _queue) {
		entry.paused = true;
		setPausedState(entry.itemId, true);
	}
	for (auto &entry : _externalUploads) {
		entry.paused = true;
		if (entry.setPaused) {
			entry.setPaused(true);
		}
		setPausedState(entry.itemId, true);
	}
	saveResumeState(true);
	resumeEntriesFromDb();
	notifyListChanged();
}

void Uploader::resumeEntriesFromDb() {
	struct AlbumGroup {
		uint64 groupId = 0;
		int count = 0;
		std::vector<Data::UlResumeRecord> records;
	};
	const auto sessionId = session().uniqueId();
	auto &db = Core::App().downloadManager().dedupDb();
	auto singles = std::vector<Data::UlResumeRecord>();
	auto albums = std::vector<AlbumGroup>();
	const auto albumGroup = [&](uint64 groupId) -> AlbumGroup& {
		for (auto &group : albums) {
			if (group.groupId == groupId) {
				return group;
			}
		}
		albums.push_back({ .groupId = groupId });
		return albums.back();
	};
	for (auto &record : db.loadAllUlResume(sessionId)) {
		if (record.botId
			|| IsEnhancedForwardTempPath(record.path)
			|| !QFileInfo::exists(record.path)) {
			continue;
		}
		const auto alreadyQueued = ranges::any_of(_queue, [&](const Entry &e) {
			return e.file
				&& e.file->resumeTransferId
				&& e.file->resumeTransferId == record.transferId;
		});
		if (alreadyQueued) {
			continue;
		}
		if (!record.albumGroupId) {
			singles.push_back(std::move(record));
		} else {
			auto &group = albumGroup(record.albumGroupId);
			group.count = record.albumCount;
			group.records.push_back(std::move(record));
		}
	}
	const auto restore = [&](const Data::UlResumeRecord &record) {
		auto file = RestorePreparedFile(record, kEmptyTaskId);
		if (!file) {
			db.removeUlResume(
				sessionId,
				record.peerId,
				record.transferId,
				record.path);
			return std::shared_ptr<FilePrepareResult>();
		}
		if (!record.transferId) {
			db.removeUlResume(sessionId, record.peerId, 0, record.path);
		}
		if (!file->resumeTransferId) {
			file->resumeTransferId = base::RandomValue<uint64>()
				& 0x7FFFFFFFFFFFFFFFULL;
		}
		ResumeActivePaths().emplace(file->filepath);
		return file;
	};
	const auto send = [&](const std::shared_ptr<FilePrepareResult> &file) {
		Api::SendConfirmedFile(&session(), file);
		LOG(("Uploader: resuming upload for %1").arg(file->filepath));
	};
	for (auto &record : singles) {
		if (auto file = restore(record)) {
			send(file);
		}
	}
	for (auto &group : albums) {
		if (int(group.records.size()) != group.count
			|| group.records.size() < 2) {
			for (auto &record : group.records) {
				if (auto file = restore(record)) {
					send(file);
				}
			}
			continue;
		}
		ranges::sort(
			group.records,
			ranges::less(),
			&Data::UlResumeRecord::albumIndex);
		auto files = std::vector<std::shared_ptr<FilePrepareResult>>();
		files.reserve(group.records.size());
		for (auto &record : group.records) {
			if (auto file = restore(record)) {
				files.push_back(std::move(file));
			} else {
				break;
			}
		}
		if (files.size() != group.records.size()) {
			for (const auto &file : files) {
				send(file);
			}
			continue;
		}
		auto taskIds = std::vector<TaskId>();
		taskIds.reserve(files.size());
		for (const auto &file : files) {
			file->taskId = file.get();
			taskIds.push_back(file->taskId);
		}
		const auto album = _api->registerSendingAlbum(
			PeerId(group.records.front().peerId),
			group.groupId,
			taskIds,
			files.front()->to.options);
		const auto batch = Api::MakeUploadBatch(int(files.size()));
		for (const auto &file : files) {
			file->album = album;
			file->batch = batch;
			send(file);
		}
	}
	notifyListChanged();
}

} // namespace Storage
