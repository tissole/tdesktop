#pragma once

#include "base/weak_ptr.h"
#include "bot_use/bot_use_peer.h"
#include "bot_use/bot_use_types.h"
#include "mtproto/mtproto_response.h"

#include <QtCore/QFile>

namespace BotUse {

class Client;

class Download final : public base::has_weak_ptr {
public:
	Download(
		not_null<Client*> client,
		Peer peer,
		MsgId id,
		QString folder);
	~Download();

	void start(Completion progress, Completion done);
	void cancel();

	[[nodiscard]] BotId bot() const;
	[[nodiscard]] PeerId peer() const;
	[[nodiscard]] bool active() const;

private:
	void requestMessage();
	void messageReceived(const MTPmessages_Messages &result);
	void extract(const MTPMessage &message);
	void extract(const MTPDphoto &photo);
	void extract(const MTPDdocument &document);
	void requestPart();
	void partReceived(const MTPupload_File &result);
	void partFailed(const MTP::Error &error);
	void retry(crl::time delay);
	void report(OperationState state, Error error = {});
	void finish(OperationState state, Error error = {});
	[[nodiscard]] Result makeResult(OperationState state) const;
	[[nodiscard]] QString choosePath() const;
	[[nodiscard]] bool prepareFile();
	[[nodiscard]] MTP::ShiftedDcId shiftedDc() const;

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
	int _refreshes = 0;
	int _retries = 0;
	bool _active = false;
};

} // namespace BotUse
