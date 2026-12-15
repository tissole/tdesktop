/*
This file is part of Telegram Desktop,
the official desktop application for the Telegram messaging service.

For license and copyright information please follow this link:
https://github.com/telegramdesktop/tdesktop/blob/master/LEGAL
*/
#pragma once

#include "api/api_common.h"
#include "base/timer.h"
#include "base/weak_ptr.h"
#include "data/data_dedup_db.h"
#include "mtproto/facade.h"

#include <QString>
#include <QVector>
#include <optional>

class ApiWrap;
class HistoryItem;
class DocumentData;
struct FilePrepareResult;

namespace Api {
enum class SendProgressType;
} // namespace Api

namespace Main {
class Session;
} // namespace Main

namespace Window {
class Controller;
} // namespace Window

namespace Storage {

// MTP big files methods used for files greater than 30mb.
constexpr auto kUseBigFilesFrom = 30 * 1024 * 1024;

struct UploadedMedia {
	uint64 id = 0;
	FullMsgId fullId;
	Api::RemoteFileInfo info;
	Api::SendOptions options;
	bool edit = false;
};

struct UploadSecureProgress {
	FullMsgId fullId;
	int64 offset = 0;
	int64 size = 0;
};

struct UploadFileProgress {
	FullMsgId fullId;
	int64 offset = 0;
	int64 size = 0;
	int partSize = 0;
};

struct UploadSecureDone {
	FullMsgId fullId;
	uint64 fileId = 0;
	int partsCount = 0;
};

class Uploader final : public base::has_weak_ptr {
public:
	explicit Uploader(not_null<ApiWrap*> api);
	~Uploader();

	[[nodiscard]] Main::Session &session() const;
	[[nodiscard]] FullMsgId currentUploadId() const;

	void upload(
		FullMsgId itemId,
		const std::shared_ptr<FilePrepareResult> &file,
		int resumeFromParts = 0,
		bool startPaused = false);
	bool restartUpload(
		not_null<HistoryItem*> item,
		not_null<DocumentData*> document);

	// Returns true if this file would be a duplicate (by hash in dedup DB
	// or currently in-progress uploads), so the caller can skip sending.
	// Registers the hash as an in-progress upload when not a duplicate, so
	// a second check for the same file doesn't pass while it is uploading.
	[[nodiscard]] bool checkUploadDuplicate(
		FullMsgId itemId,
		const std::shared_ptr<FilePrepareResult> &file);

	// Called when a finished upload's local document is replaced by the real
	// server document, so the UL dedup record gets the real document id.
	void documentIdWriteback(uint64 localId, uint64 realId);

	// Same as documentIdWriteback() but for photos (server photo id).
	void photoIdWriteback(uint64 localId, uint64 realId);

	void pause(FullMsgId itemId);
	void cancel(FullMsgId itemId);
	void cancelAll();

	[[nodiscard]] rpl::producer<UploadedMedia> photoReady() const {
		return _photoReady.events();
	}
	[[nodiscard]] rpl::producer<UploadedMedia> documentReady() const {
		return _documentReady.events();
	}
	[[nodiscard]] rpl::producer<UploadedMedia> secondaryFileReady() const {
		return _secondaryFileReady.events();
	}
	[[nodiscard]] rpl::producer<UploadSecureDone> secureReady() const {
		return _secureReady.events();
	}
	[[nodiscard]] rpl::producer<FullMsgId> photoProgress() const {
		return _photoProgress.events();
	}
	[[nodiscard]] rpl::producer<FullMsgId> documentProgress() const {
		return _documentProgress.events();
	}
	[[nodiscard]] auto photoProgressInfo() const
	-> rpl::producer<UploadFileProgress> {
		return _photoProgressInfo.events();
	}
	[[nodiscard]] auto documentProgressInfo() const
	-> rpl::producer<UploadFileProgress> {
		return _documentProgressInfo.events();
	}
	[[nodiscard]] auto secureProgress() const
	-> rpl::producer<UploadSecureProgress> {
		return _secureProgress.events();
	}
	[[nodiscard]] auto secondaryFileProgress() const
	-> rpl::producer<UploadFileProgress> {
		return _secondaryFileProgress.events();
	}
	[[nodiscard]] rpl::producer<FullMsgId> photoFailed() const {
		return _photoFailed.events();
	}
	[[nodiscard]] rpl::producer<FullMsgId> documentFailed() const {
		return _documentFailed.events();
	}
	[[nodiscard]] rpl::producer<FullMsgId> secondaryFileFailed() const {
		return _secondaryFileFailed.events();
	}
	[[nodiscard]] rpl::producer<FullMsgId> secureFailed() const {
		return _secureFailed.events();
	}

	[[nodiscard]] rpl::producer<FullMsgId> nonPremiumDelays() const {
		return _nonPremiumDelays.events();
	}

	void finishInit();

	void unpause();
	void resetPauseIfIdle();
	void stopSessions();
	void setPausedState(FullMsgId itemId, bool paused);

	[[nodiscard]] int pendingResumeCount() const;

	[[nodiscard]] rpl::producer<> loadingListChanges() const;
	void notifyListChanged();
	[[nodiscard]] rpl::producer<> finishedUploadsCleared() const;
	[[nodiscard]] rpl::producer<UploadFileProgress> uploadProgressValue() const;
	[[nodiscard]] bool anyUploads() const;
	[[nodiscard]] int anyFinishedUploads() const;
	[[nodiscard]] bool anyUploadsPaused() const;
	[[nodiscard]] bool anyActiveUploads() const;
	[[nodiscard]] bool isPaused() const;
	[[nodiscard]] bool isUploadPaused(FullMsgId itemId) const;
	[[nodiscard]] int queueSize() const;
	[[nodiscard]] bool wasUploaded(FullMsgId itemId) const;
	[[nodiscard]] bool allFinished() const;
	[[nodiscard]] int jobTotal() const;
	[[nodiscard]] int jobDone() const;
	[[nodiscard]] rpl::producer<> jobCounterChanged() const;
	[[nodiscard]] rpl::producer<FullMsgId> finishedUploadAdded() const;
	[[nodiscard]] rpl::producer<FullMsgId> finishedUploadRemoved() const;
	void clearFinishedUploads();
	void removeFinishedUpload(FullMsgId itemId);
	void deleteFinishedUpload(FullMsgId itemId);
	void deleteAllFinishedUploads();
	[[nodiscard]] QString firstUploadName() const;
	[[nodiscard]] QString firstPendingUploadName() const;
	void pauseAllUploads();
	void offerResumePaused();
	void resumeAllUploads();
	void queueResumeForLater();

	struct UiUploadInfo {
		FullMsgId itemId;
		QString filename;
		int64 total = 0;
		int64 offset = 0;
		bool paused = false;
		uint64 batchId = 0;
	};
	[[nodiscard]] std::vector<UiUploadInfo> activeUploads() const;

	struct UiPendingUpload {
		FullMsgId itemId;
		QString filename;
		QString path;
		int64 total = 0;
		int64 sent = 0;
	};
	[[nodiscard]] std::vector<UiPendingUpload> pendingUploads() const;

	struct FinishedUpload {
		FullMsgId itemId;
		QString filename;
		int64 started = 0;
		int jobIndex = 0;
		uint64 batchId = 0;
		uint64 resumeTransferId = 0;
	};
	[[nodiscard]] const std::vector<FinishedUpload> &finishedUploadList() const;
	[[nodiscard]] const base::flat_map<FullMsgId, FinishedUpload>
		&awaitingFinishedUploads() const;

	struct ExternalUpload {
		FullMsgId itemId;
		QString name;
		QString path;
		int64 total = 0;
		int64 offset = 0;
		bool paused = false;
		uint64 batchId = 0;
		Fn<void()> cancel;
		Fn<void(bool)> setPaused;
		Fn<void()> saveResume;
	};
	void setExternalUpload(ExternalUpload info);
	void updateExternalUpload(FullMsgId itemId, int64 offset);
	void setExternalUploadCancel(FullMsgId itemId, Fn<void()> cancel);
	void setExternalUploadPause(FullMsgId itemId, Fn<void(bool)> setPaused);
	void setExternalUploadSaveResume(FullMsgId itemId, Fn<void()> saveResume);
	void removeExternalUpload(FullMsgId itemId);
	void finishExternalUpload(FullMsgId itemId, FullMsgId realId);

private:
	struct Entry;
	struct Request;

	enum class SendResult : uchar {
		Success,
		Failed,
		DcIndexFull,
	};

	struct PrepareQueue {
		std::deque<FullMsgId> list;
		bool running = false;
	};

	void maybeSend();
	void startTranscode(FullMsgId itemId);
	void maybeStartTranscode();
	void maybeStartTranscode(PrepareQueue &queue);
	void runTranscode(FullMsgId itemId);
	void updatePrepareProgress(FullMsgId itemId, float64 progress);
	void finishTranscode(
		FullMsgId itemId,
		QByteArray bytes,
		const QString &path);
	[[nodiscard]] bool canAddDcIndex() const;
	[[nodiscard]] std::optional<uchar> chooseDcIndexForNextRequest(
		const base::flat_set<uchar> &used);
	[[nodiscard]] Entry *chooseEntryForNextRequest();
	[[nodiscard]] SendResult sendPart(not_null<Entry*> entry, uchar dcIndex);
	[[nodiscard]] auto sendDocPart(not_null<Entry*> entry, uchar dcIndex)
		-> SendResult;
	[[nodiscard]] auto sendSlicedPart(not_null<Entry*> entry, uchar dcIndex)
		-> SendResult;
	[[nodiscard]] QByteArray readDocPart(not_null<Entry*> entry);
	void removeDcIndex();
	void retireDcIndex(int dcIndex);

	template <typename Prepared>
	void sendPreparedRequest(Prepared &&prepared, Request &&request);

	void maybeFinishFront();
	void finishEntry(std::vector<Entry>::iterator i);

	void classifyRequest(const Request &request);
	void partLoaded(const MTPBool &result, mtpRequestId requestId);
	void partFailed(const MTP::Error &error, mtpRequestId requestId);
	Request finishRequest(mtpRequestId requestId);

	void resumeEntriesFromDb();

	void uploadVideoCover(
		UploadedMedia &&video,
		std::shared_ptr<FilePrepareResult> videoCover);
	void uploadCoverAsPhoto(FullMsgId videoId, UploadedMedia &&cover);

	void processPhotoProgress(FullMsgId itemId);
	void processPhotoFailed(FullMsgId itemId);
	void processDocumentProgress(FullMsgId itemId);
	void processDocumentFailed(FullMsgId itemId);

	void notifyFailed(const Entry &entry);
	void failed(FullMsgId itemId);
	void cancelRequests(FullMsgId itemId);
	void cancelAllRequests();
	void clear();

	void sendProgressUpdate(
		not_null<HistoryItem*> item,
		Api::SendProgressType type,
		int progress = 0);

	void saveResumeState(bool force = false);
	void clearResumeState(
		PeerId peerId,
		uint64 transferId,
		const QString &filePath);
	void clearAlbumResume(const Entry &entry);
	Fn<std::optional<QByteArray>()> serializeFinishedUploads();
	void loadFinishedUploadsFromAccount();
	void commitFinishedUpload(FinishedUpload &&upload);

	struct PendingUpload {
		QByteArray hash;
		uint64 documentId = 0;
		bool isPhoto = false;
	};

	// Upload dedup tracking (in-progress uploads)
	QHash<QByteArray, int64> _uploadPendingHashes;
	QHash<FullMsgId, PendingUpload> _uploadPendingByItem;

	// Maps the local document id of a finished upload to its content hash,
	// so the real server document id can be written back once the sent
	// message is confirmed.
	QHash<uint64, QByteArray> _uploadPendingDocIds;

	const not_null<ApiWrap*> _api;

	std::vector<Entry> _queue;
	std::vector<ExternalUpload> _externalUploads;
	base::flat_set<FullMsgId> _finishedUploads;
	std::vector<FinishedUpload> _finishedUploadsList;
	base::flat_map<FullMsgId, FinishedUpload> _awaitingFinishedUploads;
	int _jobId = 0;
	rpl::event_stream<> _jobCounterChanged;

	PrepareQueue _transcodeQueue;
	PrepareQueue _archiveQueue;

	base::flat_map<mtpRequestId, Request> _requests;
	std::vector<int> _sentPerDcIndex;
	int _activeDcIndicesCount = 0;

	// Fast requests since the latest dc index addition.
	base::flat_set<uchar> _dcIndicesWithFastRequests;
	crl::time _latestDcIndexAdded = 0;
	crl::time _latestDcIndexRemoved = 0;
	crl::time _nextSendAt = 0;
	int _sendPaceRemainder = 0;
	std::vector<Request> _pendingFromRemovedDcIndices;
	base::flat_map<FullMsgId, FullMsgId> _videoIdToCoverId;
	base::flat_map<FullMsgId, UploadedMedia> _videoWaitingCover;

	base::Timer _nextTimer, _stopSessionsTimer;

	rpl::event_stream<UploadedMedia> _photoReady;
	rpl::event_stream<UploadedMedia> _documentReady;
	rpl::event_stream<UploadedMedia> _secondaryFileReady;
	rpl::event_stream<UploadSecureDone> _secureReady;
	rpl::event_stream<FullMsgId> _photoProgress;
	rpl::event_stream<FullMsgId> _documentProgress;
	rpl::event_stream<UploadFileProgress> _photoProgressInfo;
	rpl::event_stream<UploadFileProgress> _documentProgressInfo;
	rpl::event_stream<UploadFileProgress> _secondaryFileProgress;
	rpl::event_stream<UploadSecureProgress> _secureProgress;
	rpl::event_stream<FullMsgId> _photoFailed;
	rpl::event_stream<FullMsgId> _documentFailed;
	rpl::event_stream<FullMsgId> _secondaryFileFailed;
	rpl::event_stream<FullMsgId> _secureFailed;
	rpl::event_stream<FullMsgId> _nonPremiumDelays;

	rpl::event_stream<> _uploadListChanges;
	rpl::event_stream<> _finishedUploadsCleared;
	rpl::event_stream<FullMsgId> _finishedUploadAdded;
	rpl::event_stream<FullMsgId> _finishedUploadRemoved;
	rpl::variable<UploadFileProgress> _uploadProgress;

	bool _paused = false;
	crl::time _lastResumeSave = 0;
	int64 _lastResumeSavedSent = 0;

	rpl::lifetime _lifetime;

};

} // namespace Storage
