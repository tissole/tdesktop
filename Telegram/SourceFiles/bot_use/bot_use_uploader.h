#pragma once

#include "base/timer.h"
#include "base/weak_ptr.h"
#include "bot_use/bot_use_adapter.h"
#include "storage/file_upload_limits.h"

#include <array>
#include <vector>

namespace BotUse {

class Client;

class Uploader final : public base::has_weak_ptr {
public:
	explicit Uploader(not_null<Client*> client);
	void upload(
		std::shared_ptr<Operation> operation,
		const MediaSource &source,
		Fn<void(MTPInputMedia)> done);
	void setPaused(const std::shared_ptr<Operation> &operation, bool paused);
	void forget(const std::shared_ptr<Operation> &operation);

private:
	struct File;
	void uploadFile(
		std::shared_ptr<Operation> operation,
		Core::FileLocation location,
		QByteArray bytes,
		QString name,
		uint64 mediaId,
		bool photo,
		int resumeParts,
		int resumePartSize,
		Fn<void(MTPInputFile)> done);
	void sendParts(std::shared_ptr<File> file);
	void dropFile(const std::shared_ptr<File> &file);
	void partDone(
		std::shared_ptr<File> file,
		int session,
		int size,
		const MTPBool &result);
	[[nodiscard]] int chooseSession();
	void mediaReady(
		std::shared_ptr<Operation> operation,
		MediaSource source,
		MTPInputFile file,
		Fn<void(MTPInputMedia)> done);

	const not_null<Client*> _client;
	base::Timer _nextTimer;
	std::weak_ptr<File> _waiting;
	std::vector<std::shared_ptr<File>> _files;
	std::array<int, Storage::UploadLimits::kSessionsCount> _inFlight = { };
	int _sessionsUsed = 0;
	crl::time _nextSendAt = 0;
	int _paceRemainder = 0;

};

} // namespace BotUse
