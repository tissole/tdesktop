#pragma once

#include "bot_use/bot_use_types.h"

class History;
class DocumentData;
class PhotoData;
namespace Main {
class Session;
} // namespace Main

namespace BotUse {

[[nodiscard]] BotId Selected(not_null<History*> history);
[[nodiscard]] Error ValidateSend(BotId bot, const Api::SendAction &action);
void ShowSendError(not_null<History*> history, const Error &error);
void PrepareLocalMediaPreview(
	not_null<Main::Session*> session,
	const std::shared_ptr<FilePrepareResult> &file);
void ApplyLocalMediaUploadProgress(
	not_null<Main::Session*> session,
	const UploadProgress &progress);
[[nodiscard]] bool SendText(
	BotId bot,
	Api::MessageToSend message,
	std::optional<MsgId> localId = std::nullopt);
[[nodiscard]] bool SendLocation(
	BotId bot,
	Api::SendAction action,
	float64 lat,
	float64 lon);
[[nodiscard]] bool SendPrepared(
	BotId bot,
	not_null<Main::Session*> session,
	const std::shared_ptr<FilePrepareResult> &file,
	std::optional<MsgId> localId = std::nullopt);
[[nodiscard]] bool SendExisting(
	BotId bot,
	Api::MessageToSend message,
	PhotoData *photo,
	DocumentData *document,
	std::optional<MsgId> localId = std::nullopt);

} // namespace BotUse
