#pragma once

#include "base/weak_ptr.h"
#include "bot_use/bot_use_peer.h"
#include "bot_use/bot_use_types.h"
#include "mtproto/mtproto_response.h"

#include <QtCore/QFile>
#include <memory>
#include <functional>
#include <map>
#include <vector>

namespace BotUse {

class Client;
struct DownloadPool;

class Download final : public base::has_weak_ptr {
public:
	Download(
		not_null<Client*> client,
		Peer peer,
		MsgId id,
		QString folder,
		int64 resumeOffset = 0,
		QString resumePath = {},
		std::function<std::shared_ptr<DownloadPool>(MTP::DcId)> poolForDc = {},
		std::function<std::shared_ptr<DownloadPool>(BotId)> botPoolForBot = {});
	~Download();

	void start(Completion progress, Completion done);
	[[nodiscard]] int64 offset() const { return _offset; }
	[[nodiscard]] int64 total() const { return _total; }
	[[nodiscard]] int64 downloaded() const { return _downloaded; }
	[[nodiscard]] const QString &path() const { return _path; }
	[[nodiscard]] int floodWaitSeconds() const { return _floodWait; }
	void cancel();
	void setPaused(bool paused);
	[[nodiscard]] bool paused() const { return _paused; }

	[[nodiscard]] BotId bot() const;
	[[nodiscard]] PeerId peer() const;
	[[nodiscard]] bool active() const;

private:
	void requestMessage();
	void messageReceived(const MTPmessages_Messages &result);
	void extract(const MTPMessage &message);
	void extract(const MTPDphoto &photo);
	void extract(const MTPDdocument &document);
	bool requestPart();
	void releaseSession(int64 partOffset);
	[[nodiscard]] int pickSession();
	void pumpParts();
	void partReceived(int64 partOffset, const MTPupload_File &result);
	void partFailed(int64 partOffset, const MTP::Error &error);
	void retry(crl::time delay);
	void report(OperationState state, Error error = {});
	void finish(OperationState state, Error error = {});
	[[nodiscard]] Result makeResult(OperationState state) const;
	[[nodiscard]] QString choosePath() const;
	[[nodiscard]] bool prepareFile();
	[[nodiscard]] [[nodiscard]] MTP::ShiftedDcId shiftedDc(int sessionIndex) const;

	const not_null<Client*> _client;
	const Peer _peer;
	const MsgId _id;
	const QString _folder;
	Completion _progress;
	Completion _done;
	QFile _file;
	std::optional<MTPInputFileLocation> _location;
	QString _name;
	QString _path;
	MTP::DcId _dc = 0;
	int64 _total = 0;
	int64 _offset = 0;
	int64 _nextOffset = 0;
	int64 _downloaded = 0;
	std::set<int64> _inFlight;
	std::set<int64> _completed;
	int _refreshes = 0;
	int _retries = 0;
	int _timeouts = 0;
	int _floodWait = 0;
	int _sessions = 1;
	crl::time _lastSessionGrowAt = 0;
	int _rateWindowChunks = 0;
	crl::time _rateWindowStart = 0;
	std::vector<int> _sessionInFlight;
	std::map<int64, int> _partSession;
	QString _resumePath;
	bool _active = false;
	bool _paused = false;
	bool _retryPending = false;
	std::function<std::shared_ptr<DownloadPool>(MTP::DcId)> _poolForDc;
	std::shared_ptr<DownloadPool> _pool;
	std::function<std::shared_ptr<DownloadPool>(BotId)> _botPoolForBot;
	std::shared_ptr<DownloadPool> _botPool;
	bool _pacingWaiting = false;
};

} // namespace BotUse
