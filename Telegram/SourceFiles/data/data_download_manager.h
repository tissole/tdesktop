/*
This file is part of Telegram Desktop,
the official desktop application for the Telegram messaging service.

For license and copyright information please follow this link:
https://github.com/telegramdesktop/tdesktop/blob/master/LEGAL
*/
#pragma once

#include "base/flat_map.h"
#include "base/flat_set.h"
#include "base/timer.h"
#include "data/data_dedup_db.h"

#include <QHash>
#include <QSet>
#include <QStringList>
#include <QVector>

#include <optional>
#include <atomic>
#include <memory>

namespace Ui {
struct DownloadBarProgress;
struct DownloadBarContent;
} // namespace Ui

struct DownloadBatch;
struct UploadBatch;

namespace Main {
class Session;
} // namespace Main

namespace Data {

// Used in serialization!
enum class DownloadType {
	Document,
	Photo,
};

// Filters out local files whose content fingerprint already exists in the
// upload dedup records, or repeats within the selection. Images are filtered
// by the mode they will be sent as: photos hash the encoded bytes, documents
// the source bytes. When the mode is not known yet a file is only removed if
// it was uploaded before both as a photo and as a document.
[[nodiscard]] QStringList FilterUploadDuplicates(
	QStringList paths,
	std::optional<bool> sendImagesAsPhotos = {});

// unixtime * 1000.
using DownloadDate = int64;

[[nodiscard]] inline TimeId DateFromDownloadDate(DownloadDate date) {
	return date / 1000;
}

struct FinishedDlRun {
	uint64 batchId = 0;
	uint64 sessionId = 0;
	QString srcName;
	QString destDir;
	int total = 0;
	int done = 0;
	int skipped = 0;
	TimeId startedAt = 0;
	TimeId finishedAt = 0;
};
using FinishedUlRun = FinishedDlRun;

struct DownloadId {
	uint64 objectId = 0;
	DownloadType type = DownloadType::Document;
};

struct DownloadProgress {
	int64 ready = 0;
	int64 total = 0;
};
inline constexpr bool operator==(
		const DownloadProgress &a,
		const DownloadProgress &b) {
	return (a.ready == b.ready) && (a.total == b.total);
}

struct DownloadObject {
	not_null<HistoryItem*> item;
	DocumentData *document = nullptr;
	PhotoData *photo = nullptr;
};

struct DownloadedId {
	DownloadId download;
	DownloadDate started = 0;
	QString path;
	int64 size = 0;
	FullMsgId itemId;
	int jobIndex = 0;
	uint64 batchId = 0;

	std::unique_ptr<DownloadObject> object;
};

struct DownloadingId {
	DownloadObject object;
	DownloadDate started = 0;
	QString path;
	Fn<void()> externalCancel;
	Fn<void(bool)> externalPause;
	int64 ready = 0;
	int64 total = 0;
	bool hiddenByView = false;
	bool done = false;
	bool paused = false;
	bool enhancedForward = false;
	int jobIndex = 0;
	uint64 batchId = 0;
};

class DownloadManager final {
public:
	DownloadManager();
	~DownloadManager();

	[[nodiscard]] bool empty() const;

	[[nodiscard]] int jobTotal(not_null<Main::Session*> session) const;
	[[nodiscard]] int jobDone(not_null<Main::Session*> session) const;
	[[nodiscard]] int jobId(not_null<Main::Session*> session) const;
	[[nodiscard]] rpl::producer<> jobCounterChanged() const;

	[[nodiscard]] bool isDone(not_null<const HistoryItem*> item) const;

	void trackSession(not_null<Main::Session*> session);
	void itemVisibilitiesUpdated(not_null<Main::Session*> session);

	[[nodiscard]] DownloadDate computeNextStartDate();

	void addLoading(
		DownloadObject object,
		bool enhancedForward = false,
		uint64 batchId = 0,
		DownloadDate started = 0);
	void addLoaded(
		DownloadObject object,
		const QString &path,
		DownloadDate started,
		uint64 batchId = 0);
	void removeLoading(not_null<const HistoryItem*> item);

	struct ExternalLoadingState {
		int64 ready = 0;
		int64 total = 0;
		bool done = false;
		bool paused = false;
	};
	[[nodiscard]] FullMsgId externalSourceId(
		not_null<const HistoryItem*> item) const;
	[[nodiscard]] not_null<HistoryItem*> generateExternalItem(
		not_null<DocumentData*> document);
	[[nodiscard]] not_null<HistoryItem*> generateExternalItem(
		not_null<DocumentData*> document,
		not_null<HistoryItem*> source);
	void addLoadingExternal(
		DownloadObject object,
		const QString &path,
		int64 total,
		Fn<void()> cancel,
		uint64 batchId = 0,
		Fn<void(bool)> pause = {});
	void updateLoadingExternal(
		not_null<const HistoryItem*> item,
		int64 ready,
		int64 total);
	[[nodiscard]] auto loadingExternalState(
		not_null<const HistoryItem*> item)
	-> std::optional<ExternalLoadingState>;
	[[nodiscard]] auto loadingExternalState(
		not_null<DocumentData*> document)
	-> std::optional<ExternalLoadingState>;
	void cancelLoadingExternal(not_null<const HistoryItem*> item);
	void setLoadingExternalPaused(
		not_null<const HistoryItem*> item,
		bool paused);
	void finishLoadingExternal(
		not_null<const HistoryItem*> item,
		const QString &path);
	void removeLoadingExternal(not_null<const HistoryItem*> item);

	void clearIfFinished();
	void deleteFiles(const std::vector<GlobalMsgId> &ids);
	void deleteAll();
	[[nodiscard]] std::vector<GlobalMsgId> finishedDownloadIds() const;

	[[nodiscard]] auto loadingList() const
		-> ranges::any_view<const DownloadingId*, ranges::category::input>;
	[[nodiscard]] rpl::producer<> loadingListChanges() const;
	[[nodiscard]] auto loadingProgressValue() const
		-> rpl::producer<DownloadProgress>;

	[[nodiscard]] bool loadingInProgress(
		Main::Session *onlyInSession = nullptr) const;
	void loadingStop(Main::Session *onlyInSession);

	void pause(not_null<const HistoryItem*> item);
	void resume(not_null<const HistoryItem*> item);
	void cancel(not_null<const HistoryItem*> item);
	// Shows a "Cancel download?" Yes/No confirmation box, then cancels only
	// on confirmation. Meant to back the X button both on a chat bubble's
	// progress circle and on a row in the downloads window - both should
	// route through this instead of calling cancel() directly, so a stray
	// click can't silently drop a download.
	void cancelWithConfirmation(not_null<const HistoryItem*> item);
	bool cancelWithConfirmationByDocument(
		not_null<DocumentData*> document);
	bool cancelExternalWithConfirmation(not_null<DocumentData*> document);
	void pauseAll();
	void pauseAll(not_null<Main::Session*> session);
	void resumeAll();
	void cancelAll();
	void clearFinishedLoading();
	void clearFinishedItem(not_null<const HistoryItem*> item);
	[[nodiscard]] bool anyPaused() const;
	[[nodiscard]] bool anyResumable() const;
	[[nodiscard]] bool anyFinishedLoading() const;

	[[nodiscard]] auto loadedList()
		-> ranges::any_view<const DownloadedId*, ranges::category::input>;
	[[nodiscard]] auto loadedAdded() const
		-> rpl::producer<not_null<const DownloadedId*>>;
	[[nodiscard]] auto loadedRemoved() const
		-> rpl::producer<not_null<const HistoryItem*>>;
	[[nodiscard]] rpl::producer<> loadedResolveDone() const;

	[[nodiscard]] int dlResumeCount() const;
	[[nodiscard]] bool isDownloadedByItem(
		not_null<const HistoryItem*> item) const;
	[[nodiscard]] QString downloadedPathForDocument(
		not_null<DocumentData*> document) const;
	void startAllResumeDownloads();
	void deferAllResumeDownloads();
	void cancelAllResumeDownloads();
	void clearFingerprintCache();
	bool materializeCompleteResumeRows();

	void checkDuplicate(
		not_null<Main::Session*> session,
		not_null<DocumentData*> document,
		Fn<void(bool)> done,
		uint64 batchId = 0);
	// Records a finished save that bypassed the manager loaders (e.g.
	// a streamed video kept on disk): no-ops when a loading or loaded
	// record already exists for the item, so it is safe against races
	// with the normal completion path.
	void noteUntrackedSave(
		not_null<HistoryItem*> item,
		not_null<DocumentData*> document,
		const QString &path,
		DownloadDate started,
		uint64 batchId = 0);
	void commitDlTmpFile(
		uint64 sessionId,
		uint64 batchId,
		uint64 documentId,
		const QString &path);
	void fetchFingerprint(
		not_null<Main::Session*> session,
		not_null<DocumentData*> document,
		Fn<void(QByteArray)> done);
	void fetchFingerprint(
		not_null<Main::Session*> session,
		not_null<PhotoData*> photo,
		Fn<void(QByteArray)> done);

	[[nodiscard]] DedupDb &dedupDb() const;
	DedupDb &ensureDedupDb() const;
	[[nodiscard]] QString dedupDbPath() const;
	void reportDuplicateSkipped(DedupDb::Table table, int count = 1);
	void addBatch(std::weak_ptr<DownloadBatch> batch);
	void holdFinishedDlBatch(std::shared_ptr<DownloadBatch> batch);
	void dropHeldDlBatches();
	[[nodiscard]] bool hasHeldDlBatches() const;
	void noteDlBatchFinished(std::shared_ptr<DownloadBatch> batch);
	void noteDlBatchCancelled(
		not_null<Main::Session*> session,
		uint64 batchId);
	void dropDlBatch(uint64 batchId);
	void dropFinishedDlRuns();
	void dropDlRun(uint64 batchId);
	[[nodiscard]] QString dlBatchDestination(uint64 batchId) const;
	struct DlRunSnapshot {
		uint64 batchId = 0;
		uint64 sessionId = 0;
		QString srcName;
		QString destDir;
		int total = 0;
		int done = 0;
		int skipped = 0;
		TimeId startedAt = 0;
		TimeId finishedAt = 0;
		bool finished = false;
	};
	[[nodiscard]] std::vector<DlRunSnapshot> dlRuns();
	using UlRunSnapshot = DlRunSnapshot;
	void noteUlBatchFinished(std::shared_ptr<UploadBatch> batch);
	void dropUlBatch(uint64 batchId);
	void dropFinishedUlRuns();
	void dropUlRun(uint64 batchId);
	[[nodiscard]] std::vector<UlRunSnapshot> ulRuns();
	void pokeDownloadBar();
	[[nodiscard]] std::tuple<int, int, int> batchTotals();
	void noteUploadActivity();
	void addUploadBatch(std::weak_ptr<UploadBatch> batch);
	void holdFinishedUlBatch(std::shared_ptr<UploadBatch> batch);
	void dropHeldUlBatches();
	[[nodiscard]] bool hasHeldUlBatches() const;
	[[nodiscard]] std::tuple<int, int, int> uploadBatchTotals();
	[[nodiscard]] QString singleUlBatchName() const;
	[[nodiscard]] QString lastUlBatchName() const;
	[[nodiscard]] QString singleDlBatchName() const;
	[[nodiscard]] QString activeDlBatchName() const;
	[[nodiscard]] bool isLiveDlBatch(uint64 batchId) const;
	[[nodiscard]] QString persistedDlBatchName() const;
	[[nodiscard]] QString persistedDlCheckpointName(uint64 batchId = 0) const;
	void holdFinishedSingleDownload(const QString &name);
	void checkHoldExpiry();

private:
	void notifyDuplicateSkips();
	struct ResumeEntry {
		MsgId msgId = 0;
		QString path;
		uint64 docId = 0;
		uint64 batchId = 0;
		DownloadDate started = 0;
	};
	struct DeleteFilesDescriptor;
	struct SessionData {
		std::vector<DownloadedId> downloaded;
		std::vector<DownloadingId> downloading;
		int resolveNeeded = 0;
		int resolveSentRequests = 0;
		int resolveSentTotal = 0;
		int jobId = 0;
		rpl::lifetime lifetime;
	};

	void check(not_null<const HistoryItem*> item);
	void check(not_null<DocumentData*> document);
	void check(
		SessionData &data,
		std::vector<DownloadingId>::iterator i);
	[[nodiscard]] auto lookupExternal(not_null<const HistoryItem*> item)
		-> std::pair<SessionData*, std::vector<DownloadingId>::iterator>;
	void changed(not_null<const HistoryItem*> item);
	void removed(not_null<const HistoryItem*> item);
	void detach(SessionData &data, DownloadedId &id);
	void untrack(not_null<Main::Session*> session);
	void remove(
		SessionData &data,
		std::vector<DownloadingId>::iterator i);
	void cancel(
		SessionData &data,
		std::vector<DownloadingId>::iterator i);
	void clearLoading();

	[[nodiscard]] SessionData &sessionData(not_null<Main::Session*> session);
	[[nodiscard]] const SessionData &sessionData(
		not_null<Main::Session*> session) const;
	[[nodiscard]] SessionData &sessionData(
		not_null<const HistoryItem*> item);
	[[nodiscard]] SessionData &sessionData(not_null<DocumentData*> document);

	void resolve(not_null<Main::Session*> session, SessionData &data);
	void resolveRequestsFinished(
		not_null<Main::Session*> session,
		SessionData &data);
	void checkFullResolveDone();

	[[nodiscard]] not_null<HistoryItem*> regenerateItem(
		const DownloadObject &previous);
	[[nodiscard]] not_null<HistoryItem*> generateFakeItem(
		not_null<DocumentData*> document);
	[[nodiscard]] not_null<HistoryItem*> generateItem(
		HistoryItem *previousItem,
		DocumentData *document,
		PhotoData *photo);
	void generateEntry(not_null<Main::Session*> session, DownloadedId &id);
	void ensureDownloadedObject(
		not_null<Main::Session*> session,
		DownloadedId &id);

	[[nodiscard]] HistoryItem *lookupLoadingItem(
		Main::Session *onlyInSession) const;

	void finishFilesDelete(DeleteFilesDescriptor &&descriptor);
	void retryPendingDlDeletes();
	void writePostponed(not_null<Main::Session*> session);
	[[nodiscard]] Fn<std::optional<QByteArray>()> serializator(
		not_null<Main::Session*> session) const;
	[[nodiscard]] std::vector<DownloadedId> deserialize(
		not_null<Main::Session*> session,
		int *jobId = nullptr,
		std::vector<FinishedDlRun> *runs = nullptr,
		std::vector<FinishedUlRun> *ulRuns = nullptr) const;

	void saveToDisk();
	void clearFingerprintCache(uint64 documentId);
	void saveFileHash(
		not_null<Main::Session*> session,
		not_null<DocumentData*> document,
		int64 size);
	void removeFileHash(uint64 documentId, int64 size);

	void persistDlBatches();
	void refreshDlBatchPaused(uint64 batchId);
	void dropDlBatchDownloads(uint64 batchId, int count);
	void dropDlBatchSaved(
		const base::flat_map<uint64, int> &counts,
		const base::flat_map<uint64, int64> &bytes);
	void noteRestoredDlBatchSkipped(uint64 batchId);
	[[nodiscard]] std::vector<DlRunSnapshot> persistedDlRuns();

	base::flat_map<not_null<Main::Session*>, SessionData> _sessions;
	base::flat_set<not_null<const HistoryItem*>> _loading;
	base::flat_set<not_null<DocumentData*>> _loadingDocuments;
	base::flat_set<not_null<const HistoryItem*>> _loadingDone;
	base::flat_set<not_null<const HistoryItem*>> _loaded;
	base::flat_set<not_null<HistoryItem*>> _generated;
	base::flat_map<HistoryItem*, FullMsgId> _generatedSource;
	base::flat_set<not_null<DocumentData*>> _generatedDocuments;

	TimeId _lastStartedBase = 0;
	int _lastStartedAdded = 0;

	rpl::event_stream<> _loadingListChanges;
	rpl::variable<DownloadProgress> _loadingProgress;
	rpl::event_stream<> _jobCounterChanged;

	rpl::event_stream<not_null<const DownloadedId*>> _loadedAdded;
	rpl::event_stream<not_null<const HistoryItem*>> _loadedRemoved;
	rpl::variable<bool> _loadedResolveDone;

	base::Timer _clearLoadingTimer;

	mutable std::unique_ptr<DedupDb> _dedupDb;
	int _checksInProgress = 0;
	bool _pendingDeletesRetryStarted = false;
	std::shared_ptr<std::atomic<bool>> _pendingDeletesAlive
		= std::make_shared<std::atomic<bool>>(true);

	// Caches the partial remote fingerprint per documentId so the 2 sample
	// chunks are requested from the server only once per download attempt,
	// shared between checkDuplicate() and saveFileHash(). An empty
	// QByteArray is a valid cached value (e.g. file too small to sample).
	QHash<uint64, QByteArray> _fingerprintCache;

	base::Timer _duplicatesToastTimer;
	int _duplicatesSkipped[2] = { 0, 0 };

	std::vector<std::weak_ptr<DownloadBatch>> _batches;
	std::vector<std::weak_ptr<UploadBatch>> _uploadBatches;
	std::vector<FinishedDlRun> _finishedDlRuns;
	std::vector<FinishedUlRun> _finishedUlRuns;
	std::vector<uint64> _droppedDlBatches;
	std::vector<uint64> _droppedUlBatches;
	struct HeldCounts {
		int total = 0;
		int done = 0;
		int skipped = 0;
		crl::time until = 0;
		QString name;
	};
	std::vector<HeldCounts> _heldDlBatches;
	std::vector<HeldCounts> _heldUlBatches;
	base::Timer _holdExpiryTimer;

};

void SetCopyAlbumProgress(int done, int total);
[[nodiscard]] std::pair<int,int> CopyAlbumProgress();
void FilterCopyAlbumDuplicates(
	not_null<Main::Session*> session,
	PeerId dstPeer,
	std::vector<not_null<HistoryItem*>> items,
	Fn<void(std::vector<not_null<HistoryItem*>>)> done);

[[nodiscard]] auto MakeDownloadBarProgress()
-> rpl::producer<Ui::DownloadBarProgress>;

[[nodiscard]] rpl::producer<Ui::DownloadBarContent> MakeDownloadBarContent();

[[nodiscard]] auto MakeUploadBarProgress()
-> rpl::producer<Ui::DownloadBarProgress>;

[[nodiscard]] rpl::producer<Ui::DownloadBarContent> MakeUploadBarContent();

} // namespace Data
