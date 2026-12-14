#include "bot_use/bot_use_sending.h"

#include "apiwrap.h"
#include "api/api_media.h"
#include "api/api_sending.h"
#include "base/random.h"
#include "base/unixtime.h"
#include "bot_use/bot_use_adapter.h"
#include "bot_use/bot_use_chat_state.h"
#include "bot_use/bot_use_manager.h"
#include "core/application.h"
#include "core/file_utilities.h"
#include "data/data_changes.h"
#include "data/data_dedup_db.h"
#include "data/data_document.h"
#include "data/data_document_media.h"
#include "data/data_forum_topic.h"
#include "data/data_peer.h"
#include "data/data_file_click_handler.h"
#include "data/data_download_manager.h"
#include "data/data_file_origin.h"
#include "data/data_location.h"
#include "data/data_media_types.h"
#include "data/data_photo.h"
#include "data/data_photo_media.h"
#include "data/data_premium_limits.h"
#include "data/data_session.h"
#include "data/data_user.h"
#include "history/history.h"
#include "history/history_item.h"
#include "history/history_item_components.h"
#include "history/history_item_helpers.h"
#include "lang/lang_keys.h"
#include "logs.h"
#include "main/main_domain.h"
#include "main/main_session.h"
#include "mtproto/mtp_instance.h"
#include "settings.h"
#include "storage/file_upload.h"
#include "storage/file_upload_limits.h"
#include "storage/localimageloader.h"
#include "ui/image/image_location_factory.h"
#include "ui/item_text_options.h"
#include "ui/text/text_utilities.h"
#include "window/window_controller.h"
#include "window/window_session_controller.h"
#include "rpl/rpl.h"

#include <QtCore/QFile>
#include <QtCore/QFileInfo>

namespace BotUse {
namespace {

[[nodiscard]] BotInfo FindBot(not_null<History*> history, BotId bot) {
	for (const auto &info : history->session().domain().botUse().bots()) {
		if (info.id == bot) {
			return info;
		}
	}
	return {};
}

[[nodiscard]] BotId AuthorBot(not_null<HistoryItem*> item) {
	const auto from = item->from();
	if (!from) {
		return 0;
	}
	const auto fromId = from->id;
	const auto &bots = item->history()->session().domain().botUse().bots();
	for (const auto &info : bots) {
		if (info.userId && peerFromUser(info.userId) == fromId) {
			return info.id;
		}
	}
	return 0;
}

[[nodiscard]] MessageFlags LocalFlags(const Api::SendAction &action) {
	auto flags = NewMessageFlags(action.history->peer);
	flags &= ~MessageFlag::Outgoing;
	flags |= MessageFlag::HasFromId;
	if (action.replyTo) {
		flags |= MessageFlag::HasReplyInfo;
	}
	if (action.options.silent) {
		flags |= MessageFlag::Silent;
	}
	if (action.options.noForwards) {
		flags |= MessageFlag::NoForwards;
	}
	if (action.history->peer->isBroadcast()) {
		flags |= MessageFlag::Post
			| MessageFlag::HasViews
			| MessageFlag::HasPostAuthor;
	}
	if (action.options.invertCaption) {
		flags |= MessageFlag::InvertMedia;
	}
	return flags;
}

[[nodiscard]] HistoryItemCommonFields LocalFields(
		const Api::SendAction &action,
		UserId bot,
		MsgId id,
		uint64 groupedId = 0) {
	return {
		.id = id,
		.flags = LocalFlags(action),
		.from = peerFromUser(bot),
		.replyTo = action.replyTo,
		.date = NewMessageDate(action.options),
		.postAuthor = action.history->peer->isBroadcast()
			? action.history->session().data().user(bot)->name()
			: QString(),
		.groupedId = groupedId,
	};
}

void NotifySent(not_null<History*> history) {
	history->session().data().sendHistoryChangeNotifications();
	history->session().changes().historyUpdated(
		history, Data::HistoryUpdate::Flag::MessageSent);
}

struct DedupUpload {
	QByteArray hash;
	uint64 documentId = 0;
	size_t index = 0;
	bool photo = false;
};

void FinalizeDedupUploads(
		const std::vector<DedupUpload> &uploads,
		bool finished) {
	if (uploads.empty()) {
		return;
	}
	auto &dedupDb = Core::App().downloadManager().dedupDb();
	if (!dedupDb.isOpen()) {
		return;
	}
	for (const auto &upload : uploads) {
		if (!upload.documentId) {
			continue;
		}
		if (finished) {
			dedupDb.insert(Data::DedupDb::Table::Uploads, {
				.hash = upload.hash,
				.documentId = upload.documentId,
				.isPhoto = upload.photo,
				.status = u"f"_q,
			});
		} else {
			dedupDb.removePending(
				Data::DedupDb::Table::Uploads,
				upload.documentId,
				upload.photo);
		}
	}
}

[[nodiscard]] uint64 ServerMediaId(const MTPDmessage &message) {
	const auto media = message.vmedia();
	if (!media) {
		return 0;
	}
	auto result = uint64(0);
	media->match([&](const MTPDmessageMediaPhoto &data) {
		if (const auto photo = data.vphoto();
			photo && photo->type() == mtpc_photo) {
			result = photo->c_photo().vid().v;
		}
	}, [&](const MTPDmessageMediaDocument &data) {
		if (const auto document = data.vdocument();
			document && document->type() == mtpc_document) {
			result = document->c_document().vid().v;
		}
	}, [&](const auto &) {});
	return result;
}

void RekeyDedupUpload(const DedupUpload &upload, uint64 realId) {
	if (!upload.documentId || !realId || realId == upload.documentId) {
		return;
	}
	auto &dedupDb = Core::App().downloadManager().dedupDb();
	if (!dedupDb.isOpen()) {
		return;
	}
	dedupDb.rekey(
		Data::DedupDb::Table::Uploads,
		upload.documentId,
		realId,
		upload.photo);
	dedupDb.insert(Data::DedupDb::Table::Uploads, {
		.hash = upload.hash,
		.documentId = realId,
		.isPhoto = upload.photo,
		.status = u"f"_q,
	});
}

bool RecordDedupDestination(
		const DedupUpload &upload,
		uint64 mediaId,
		PeerId peer,
		MsgId msgId) {
	if (!mediaId || !msgId) {
		return false;
	}
	auto &dedupDb = Core::App().downloadManager().dedupDb();
	if (!dedupDb.isOpen()) {
		return false;
	}
	return dedupDb.recordUploadDestination(
		upload.hash,
		mediaId,
		upload.photo,
		peer,
		msgId,
		dedupDb.isChatScanned(peer));
}

void CountUploadBatch(
		const std::vector<std::shared_ptr<UploadBatch>> &batches,
		size_t index,
		bool uploaded) {
	if (index >= batches.size() || !batches[index]) {
		return;
	}
	if (uploaded) {
		batches[index]->addUploaded();
	} else {
		batches[index]->addFailed();
	}
}

constexpr auto kResumePartSize = 512 * 1024;

struct PendingResumeItem {
	FullMsgId local;
	std::shared_ptr<FilePrepareResult> file;
	int64 uploaded = 0;
};

struct PendingResumeList {
	std::vector<PendingResumeItem> items;
	crl::time lastSaved = 0;
	crl::time lastForced = 0;
	int64 savedTotal = -1;
};

std::set<uint64> &ActiveResumeTransfers() {
	static auto result = std::set<uint64>();
	return result;
}

void SaveBotResume(
		not_null<Main::Session*> session,
		const std::shared_ptr<PendingResumeList> &list,
		bool force) {
	auto total = int64(0);
	for (const auto &item : list->items) {
		total += item.uploaded;
	}
	const auto now = crl::now();
	if (force) {
		if (list->lastForced == now) {
			return;
		}
		list->lastForced = now;
	} else if (list->lastSaved
		&& (now - list->lastSaved) < Storage::UploadLimits::kResumeSaveInterval
		&& (total - list->savedTotal)
			< Storage::UploadLimits::kResumeSaveProgress) {
		return;
	}
	list->lastSaved = now;
	list->savedTotal = total;
	auto &db = Core::App().downloadManager().dedupDb();
	for (const auto &item : list->items) {
		const auto &file = item.file;
		if (!file || file->filepath.isEmpty() || !file->resumeTransferId) {
			continue;
		}
		const auto document = (file->type != SendMediaType::Photo);
		const auto parts = int(item.uploaded / kResumePartSize);
		db.insertUlResume(MakeUlResumeRecord(
			*file,
			session->uniqueId(),
			file->to.peer.value,
			file->to.options.botUse,
			kResumePartSize,
			document ? 0 : parts,
			document ? 0 : item.uploaded,
			document ? parts : 0,
			document ? item.uploaded : 0));
	}
}

void RemoveBotResume(
		not_null<Main::Session*> session,
		const std::vector<std::shared_ptr<FilePrepareResult>> &files) {
	auto &db = Core::App().downloadManager().dedupDb();
	for (const auto &file : files) {
		if (file && file->resumeTransferId) {
			db.removeUlResumeById(
				session->uniqueId(),
				file->resumeTransferId);
		}
	}
}

void RegisterUploadRows(
		not_null<Main::Session*> session,
		const std::vector<FullMsgId> &locals,
		const std::vector<std::shared_ptr<FilePrepareResult>> &files,
		std::shared_ptr<PendingResumeList> resume = nullptr) {
	if (resume) {
		for (auto &item : resume->items) {
			if (!item.file->resumeTransferId) {
				item.file->resumeTransferId = base::RandomValue<uint64>()
					& 0x7FFFFFFFFFFFFFFFULL;
			}
			ActiveResumeTransfers().insert(item.file->resumeTransferId);
		}
	}
	for (auto i = size_t(); i != locals.size() && i != files.size(); ++i) {
		const auto &file = files[i];
		const auto name = !file->filename.isEmpty()
			? file->filename
			: file->filepath;
		if (file->batch && file->batch->displayName.isEmpty()) {
			file->batch->displayName = name;
		}
		const auto photo = (file->type == SendMediaType::Photo);
		session->uploader().setExternalUpload({
			.itemId = locals[i],
			.name = name,
			.path = file->filepath,
			// a photo is uploaded as its re-encoded JPEG, not as the source file
			.total = (photo && file->partssize > 0)
				? int64(file->partssize)
				: (file->filesize ? file->filesize : file->partssize),
			.offset = (resume && i < resume->items.size())
				? resume->items[i].uploaded
				: 0,
			.batchId = (file->batch && file->batch->total > 1)
				? file->batch->id
				: uint64(0),
		});
		if (resume) {
			session->uploader().setExternalUploadSaveResume(
				locals[i],
				[weak = base::make_weak(session), resume] {
					if (const auto strong = weak.get()) {
						SaveBotResume(strong, resume, true);
					}
				});
		}
	}
	if (resume) {
		SaveBotResume(session, resume, true);
	}
}

void RemoveUploadRows(
		not_null<Main::Session*> session,
		const std::vector<FullMsgId> &locals) {
	for (const auto &id : locals) {
		session->uploader().removeExternalUpload(id);
	}
}

[[nodiscard]] std::vector<DedupUpload> FilterDedupUploads(
		PeerId peer,
		std::vector<std::shared_ptr<FilePrepareResult>> &files) {
	const auto dedupOff = !GetEnhancedBool("prevent_upload_duplicates");
	auto &dedupDb = Core::App().downloadManager().dedupDb();
	const auto dbOpen = dedupDb.isOpen();
	auto seen = std::vector<QByteArray>();
	auto uploads = std::vector<DedupUpload>();
	auto kept = std::vector<std::shared_ptr<FilePrepareResult>>();
	for (auto &prepared : files) {
		const auto hash = IsDedupUploadType(prepared->type)
			? DedupUploadHash(*prepared)
			: QByteArray();
		if (hash.isEmpty()) {
			kept.push_back(std::move(prepared));
			continue;
		}
		const auto duplicate = ranges::contains(seen, hash)
			|| (dbOpen
				&& dedupDb.chatTableContainsHash(peer, hash, !dedupOff))
			|| (!dedupOff
				&& dbOpen
				&& dedupDb.containsHash(
					Data::DedupDb::Table::Uploads,
					hash));
		if (duplicate) {
			if (const auto batch = prepared->batch) {
				batch->addDuplicate();
			} else {
				Core::App().downloadManager().reportDuplicateSkipped(
					Data::DedupDb::Table::Uploads,
					1);
			}
			continue;
		}
		seen.push_back(hash);
		const auto photo = (prepared->type == SendMediaType::Photo);
		if (dbOpen && prepared->id) {
			dedupDb.insert(Data::DedupDb::Table::Uploads, {
				.hash = hash,
				.documentId = prepared->id,
				.isPhoto = photo,
				.status = u"u"_q,
			});
			uploads.push_back({
				.hash = hash,
				.documentId = prepared->id,
				.index = kept.size(),
				.photo = photo,
			});
		}
		kept.push_back(std::move(prepared));
	}
	files = std::move(kept);
	return uploads;
}

void ClearLocalUploadingMedia(
		not_null<Main::Session*> session,
		FullMsgId id) {
	const auto item = session->data().message(id);
	const auto media = item ? item->media() : nullptr;
	if (!media) {
		return;
	}
	if (const auto document = media->document()) {
		document->uploadingData = nullptr;
	} else if (const auto photo = media->photo()) {
		photo->uploadingData = nullptr;
	}
}

void ClearUploadingMediaById(
		not_null<Main::Session*> session,
		const UploadProgress &progress) {
	if (progress.photo) {
		session->data().photo(PhotoId(progress.id))->uploadingData = nullptr;
	} else {
		session->data().document(DocumentId(progress.id))->uploadingData = nullptr;
	}
}

void Complete(
		base::weak_ptr<Main::Session> weak,
		PeerId peer,
		std::vector<FullMsgId> locals,
		const std::vector<DedupUpload> &uploads,
		const std::vector<std::shared_ptr<UploadBatch>> &batches,
		const Result &result) {
	const auto session = weak.get();
	const auto completed = (result.state == OperationState::Completed)
		&& (result.messages.size() == locals.size());
	FinalizeDedupUploads(uploads, completed);
	if (!completed) {
		for (auto i = size_t(); i != locals.size(); ++i) {
			CountUploadBatch(batches, i, false);
		}
		if (!session) {
			return;
		}
		RemoveUploadRows(session, locals);
		auto &owner = session->data();
		for (const auto &id : locals) {
			ClearLocalUploadingMedia(session, id);
			if (const auto item = owner.message(id); item && item->isSending()) {
				item->sendFailed();
			}
			session->botUseChats().finishSend(id);
		}
		if (result.error.type != u"OPERATION_CANCELLED"_q) {
			if (const auto history = owner.historyLoaded(peer)) {
				ShowSendError(history, result.error
					? result.error : Error{ u"MESSAGE_RESULT_INCOMPLETE"_q });
			}
		}
		return;
	}
	if (!session) {
		for (auto i = size_t(); i != locals.size(); ++i) {
			CountUploadBatch(batches, i, false);
		}
		return;
	}
	auto &owner = session->data();
	for (auto i = size_t(); i != locals.size(); ++i) {
		const auto real = result.messages[i];
		if (real.peer != peer || !IsServerMsgId(real.msg)) {
			CountUploadBatch(batches, i, false);
			session->botUseChats().finishSend(locals[i]);
			session->uploader().removeExternalUpload(locals[i]);
			continue;
		}
		const auto found = ranges::find_if(result.data, [&](const MTPMessage &message) {
			return message.type() == mtpc_message
				&& message.c_message().vid().v == real.msg.bare
				&& peerFromMTP(message.c_message().vpeer_id()) == peer;
		});
		if (found == end(result.data)) {
			CountUploadBatch(batches, i, false);
			session->botUseChats().finishSend(locals[i]);
			session->uploader().removeExternalUpload(locals[i]);
			continue;
		}
		if (const auto upload = ranges::find(uploads, i, &DedupUpload::index);
			upload != end(uploads)) {
			const auto mediaId = ServerMediaId(found->c_message());
			RekeyDedupUpload(*upload, mediaId);
			RecordDedupDestination(*upload, mediaId, peer, real.msg);
		}
		if (const auto local = owner.message(locals[i])) {
			ClearLocalUploadingMedia(session, locals[i]);
			if (const auto media = local->media()) {
				if (const auto server = found->c_message().vmedia()) {
					server->match([&](const MTPDmessageMediaPhoto &data) {
						if (const auto source = media->photo()) {
							if (const auto photo = data.vphoto()) {
								owner.processPhoto(*photo)->collectLocalData(source);
							}
						}
					}, [&](const MTPDmessageMediaDocument &data) {
						if (const auto source = media->document()) {
							if (const auto document = data.vdocument()) {
								owner.processDocument(*document)->collectLocalData(source);
							}
						}
					}, [&](const auto &) {});
				}
			}
			if (const auto existing = owner.message(real); existing && existing != local) {
				existing->destroy();
			}
			local->setRealId(real.msg);
			owner.updateExistingMessage(found->c_message());
		} else if (!owner.message(real)) {
			CountUploadBatch(batches, i, true);
			session->botUseChats().finishSend(locals[i], real);
			owner.addNewMessage(*found, MessageFlags(), NewMessageType::Unread);
			session->uploader().finishExternalUpload(locals[i], real);
			continue;
		}
		CountUploadBatch(batches, i, true);
		session->botUseChats().finishSend(locals[i], real);
		session->uploader().finishExternalUpload(locals[i], real);
	}
	owner.sendHistoryChangeNotifications();
}

[[nodiscard]] Completion CompletionFor(
		not_null<History*> history,
		std::vector<FullMsgId> locals,
		std::vector<DedupUpload> uploads,
		std::vector<std::shared_ptr<UploadBatch>> batches,
		Completion done) {
	return [weak = base::make_weak(&history->session()),
			peer = history->peer->id,
			locals = std::move(locals),
			uploads = std::move(uploads),
			batches = std::move(batches),
			done = std::move(done)](const Result &result) {
		Complete(weak, peer, locals, uploads, batches, result);
		if (done) {
			done(result);
		}
	};
}

[[nodiscard]] Completion CompletionFor(
		not_null<History*> history,
		std::vector<FullMsgId> locals,
		Completion done = {}) {
	return CompletionFor(
		history,
		std::move(locals),
		std::vector<DedupUpload>(),
		std::vector<std::shared_ptr<UploadBatch>>(),
		std::move(done));
}

[[nodiscard]] MTPMessageMedia LocalMedia(const FilePrepareResult &file) {
	if (file.type == SendMediaType::Photo) {
		using Flag = MTPDmessageMediaPhoto::Flag;
		return MTP_messageMediaPhoto(
			MTP_flags(Flag::f_photo | (file.spoiler ? Flag::f_spoiler : Flag())),
			file.photo, MTPint(), MTPDocument());
	}
	using Flag = MTPDmessageMediaDocument::Flag;
	return MTP_messageMediaDocument(
		MTP_flags(Flag::f_document | (file.spoiler ? Flag::f_spoiler : Flag())
			| (file.type == SendMediaType::Audio ? Flag::f_voice : Flag())
			| (file.type == SendMediaType::Round ? Flag::f_round : Flag())),
		file.document, MTPVector<MTPDocument>(), MTPPhoto(), MTPint(), MTPint());
}

struct LocalUploadTarget {
	uint64 id = 0;
	bool photo = false;
	FullMsgId message;
};

[[nodiscard]] UploadCallback LocalUploadProgress(
		not_null<Main::Session*> session,
		std::vector<LocalUploadTarget> targets,
		std::shared_ptr<PendingResumeList> resume = nullptr) {
	const auto shown = std::make_shared<std::vector<int64>>(
		targets.size(),
		-1);
	return [weak = base::make_weak(session),
			targets = std::move(targets),
			shown,
			resume = std::move(resume)](const UploadProgress &progress) {
		const auto session = weak.get();
		if (!session) {
			return;
		}
		const auto i = ranges::find_if(targets, [&](const auto &target) {
			return target.id == progress.id && target.photo == progress.photo;
		});
		const auto index = int(i - begin(targets));
		const auto step = Storage::UploadLimits::ProgressUiStep(
			progress.size);
		const auto unit = progress.offset / step;
		const auto finalPart = (progress.size > 0)
			&& (progress.offset >= progress.size);
		const auto known = (index < int(shown->size()));
		if (!finalPart && known && (*shown)[index] == unit) {
			return;
		}
		if (known) {
			(*shown)[index] = unit;
		}
		ApplyLocalMediaUploadProgress(session, progress);
		if (finalPart) {
			ClearUploadingMediaById(session, progress);
		}
		if (i != end(targets)) {
			session->uploader().updateExternalUpload(
				i->message,
				progress.offset);
			if (const auto item = session->data().message(i->message)) {
				session->data().requestItemRepaint(item);
			}
			if (resume) {
				for (auto &item : resume->items) {
					if (item.local == i->message) {
						item.uploaded = progress.offset;
					}
				}
				SaveBotResume(session, resume, false);
			}
		}
	};
}

} // namespace

bool DedupUploadAllowed(PeerId peer, const FilePrepareResult &file) {
	if (!IsDedupUploadType(file.type)) {
		return true;
	}
	const auto hash = DedupUploadHash(file);
	if (hash.isEmpty()) {
		return true;
	}
	auto &dedupDb = Core::App().downloadManager().dedupDb();
	if (!dedupDb.isOpen()) {
		return true;
	}
	const auto dedupOff = !GetEnhancedBool("prevent_upload_duplicates");
	if (dedupDb.chatTableContainsHash(peer, hash, !dedupOff)) {
		return false;
	}
	return dedupOff
		|| !dedupDb.containsHash(Data::DedupDb::Table::Uploads, hash);
}

QByteArray RichDedupHash(const FilePrepareResult &file) {
	return IsDedupUploadType(file.type)
		? DedupUploadHash(file)
		: QByteArray();
}

void TrackRichDedupUpload(
		const QByteArray &hash,
		uint64 localId,
		bool photo) {
	if (hash.isEmpty() || !localId) {
		return;
	}
	auto &dedupDb = Core::App().downloadManager().dedupDb();
	if (!dedupDb.isOpen()) {
		return;
	}
	dedupDb.insert(Data::DedupDb::Table::Uploads, {
		.hash = hash,
		.documentId = localId,
		.isPhoto = photo,
		.status = u"u"_q,
	});
}

void RekeyRichDedupUpload(uint64 localId, uint64 realId, bool photo) {
	if (!localId || !realId || localId == realId) {
		return;
	}
	auto &dedupDb = Core::App().downloadManager().dedupDb();
	if (!dedupDb.isOpen()) {
		return;
	}
	dedupDb.rekey(
		Data::DedupDb::Table::Uploads,
		localId,
		realId,
		photo);
}

bool RecordRichDedupDestination(
		const QByteArray &hash,
		uint64 mediaId,
		bool photo,
		PeerId peer,
		MsgId msgId) {
	if (hash.isEmpty() || !mediaId || !msgId) {
		return false;
	}
	auto &dedupDb = Core::App().downloadManager().dedupDb();
	if (!dedupDb.isOpen()) {
		return false;
	}
	return dedupDb.recordUploadDestination(
		hash,
		mediaId,
		photo,
		peer,
		msgId,
		dedupDb.isChatScanned(peer));
}

void RemoveRichDedupPending(uint64 id, bool photo) {
	if (!id) {
		return;
	}
	auto &dedupDb = Core::App().downloadManager().dedupDb();
	if (!dedupDb.isOpen()) {
		return;
	}
	dedupDb.removePending(Data::DedupDb::Table::Uploads, id, photo);
}

BotId FirstReadyBot(not_null<Main::Session*> session) {
	const auto usable = [](const BotInfo &info) {
		return info.userId
			&& info.state != State::Unconfigured
			&& info.state != State::NeedsAuthentication
			&& info.state != State::ConfigurationError;
	};
	for (const auto &info : session->domain().botUse().bots()) {
		if (usable(info)) {
			return info.id;
		}
	}
	return 0;
}

bool CanEditAs(not_null<HistoryItem*> item, BotId bot) {
	const auto peer = item->history()->peer;
	if (!bot || !peer->isMegagroup()) {
		return false;
	}
	const auto info = FindBot(item->history(), bot);
	return info.userId
		&& item->from()->id == peerFromUser(info.userId)
		&& item->isRegular()
		&& !item->isSponsored()
		&& !item->isEphemeral()
		&& !item->isService()
		&& IsServerMsgId(item->id)
		&& !item->isScheduled()
		&& !item->isSending()
		&& !item->hasFailed()
		&& !item->isEditingMedia()
		&& !item->Get<HistoryMessageVia>()
		&& !item->Get<HistoryMessageForwarded>()
		&& !IsAnchoredEphemeral(item)
		&& item->paidType() == PaidPostType::None
		&& (!item->media() || item->media()->allowsEdit());
}

bool CanDeleteAs(not_null<HistoryItem*> item, BotId bot) {
	const auto peer = item->history()->peer;
	if (!bot || !peer->isMegagroup()) {
		return false;
	}
	const auto info = FindBot(item->history(), bot);
	return info.userId
		&& item->from()->id == peerFromUser(info.userId)
		&& item->isRegular()
		&& !item->isSponsored()
		&& !item->isEphemeral()
		&& !item->isService()
		&& IsServerMsgId(item->id)
		&& item->id != MsgId(1)
		&& item->topicRootId() != item->id
		&& !item->isScheduled()
		&& !item->isSending()
		&& !item->hasFailed()
		&& !IsAnchoredEphemeral(item);
}

BotId EditBot(not_null<HistoryItem*> item) {
	const auto bot = AuthorBot(item);
	return CanEditAs(item, bot) ? bot : 0;
}

BotId DeleteBot(not_null<HistoryItem*> item) {
	const auto bot = AuthorBot(item);
	return CanDeleteAs(item, bot) ? bot : 0;
}

BotId RichEditBot(not_null<HistoryItem*> item) {
	const auto peer = item->history()->peer;
	if (peer->isMegagroup()) {
		return item->richPage() ? EditBot(item) : 0;
	}
	const auto writable = peer->isBroadcast()
		&& item->richPage()
		&& item->isRegular()
		&& IsServerMsgId(item->id)
		&& !item->isScheduled()
		&& !item->isSending()
		&& !item->hasFailed()
		&& !item->isEditingMedia()
		&& !IsAnchoredEphemeral(item)
		&& item->paidType() == PaidPostType::None;
	return writable ? AuthorBot(item) : 0;
}

Error ValidateSend(BotId bot, const Api::SendAction &action) {
	const auto history = action.history;
	if (!bot) {
		return { u"BOT_NOT_SELECTED"_q };
	}
	if (action.replaceMediaOf) {
		return { u"UNSUPPORTED_SEND_OPTIONS"_q };
	}
	if (!history->forwardDraft(action.replyTo.topicRootId,
			action.replyTo.monoforumPeerId).ids.empty()) {
		return { u"UNSUPPORTED_FORWARD"_q };
	}
	const auto info = FindBot(history, bot);
	if (!info.userId
		|| info.environment != history->session().mtp().environment()) {
		return { u"BOT_NOT_AVAILABLE"_q };
	}
	auto snapshot = Action();
	return SnapshotAction(action, snapshot);
}

[[nodiscard]] QString SendErrorText(
		not_null<History*> history,
		const Error &error) {
	const auto &type = error.type;
	if (type.isEmpty()) {
		return u"BotUse send failed"_q;
	}
	if (type == u"CHANNEL_INVALID"_q
		|| type == u"CHANNEL_UNAVAILABLE"_q
		|| type == u"CHANNEL_PRIVATE"_q
		|| type == u"PEER_ID_INVALID"_q
		|| type == u"USER_BANNED_IN_CHANNEL"_q) {
		return history->peer->isBroadcast()
			? tr::lng_bot_use_not_admin(tr::now)
			: tr::lng_bot_use_not_member(tr::now);
	} else if (type == u"CHAT_WRITE_FORBIDDEN"_q
		|| type == u"CHAT_ADMIN_REQUIRED"_q) {
		return tr::lng_bot_use_not_allowed(tr::now);
	}
	return type;
}

void ShowSendError(not_null<History*> history, const Error &error) {
	if (error.silent()) {
		return;
	}
	if (const auto window = history->session().tryResolveWindow(history->peer)) {
		window->showToast(SendErrorText(history, error));
	}
}

void PrepareLocalMediaPreview(
		not_null<Main::Session*> session,
		const std::shared_ptr<FilePrepareResult> &file) {
	if (!file) {
		return;
	}
	if (file->type == SendMediaType::Photo) {
		const auto photo = file->photoThumbs.empty()
			? session->data().processPhoto(file->photo)
			: session->data().processPhoto(file->photo, file->photoThumbs);
		const auto size = (file->partssize > 0)
			? int64(file->partssize)
			: int64(file->content.size());
		if (size > 0 && file->resumeSentSize >= size) {
			photo->uploadingData = nullptr;
		} else {
			auto state = std::make_unique<Data::UploadState>(size);
			state->offset = std::min(file->resumeSentSize, size);
			photo->uploadingData = std::move(state);
		}
		auto media = photo->createMediaView();
		const auto best = [&]() -> const PreparedPhotoThumb* {
			for (const auto level : { 'y', 'w', 'x', 'm', 'c', 'b', 'a' }) {
				if (const auto i = file->photoThumbs.find(level);
					i != end(file->photoThumbs) && !i->second.image.isNull()) {
					return &i->second;
				}
			}
			return nullptr;
		}();
		const auto bytes = best && !best->bytes.isEmpty()
			? best->bytes
			: !file->content.isEmpty()
			? file->content : file->thumbbytes;
		const auto image = best
			? best->image
			: !file->thumb.isNull()
			? file->thumb : QImage::fromData(bytes);
		if (!image.isNull()) {
			for (const auto size : { Data::PhotoSize::Small,
					Data::PhotoSize::Thumbnail, Data::PhotoSize::Large }) {
				media->set(size, Data::PhotoSize::Large, image, bytes);
			}
		}
		session->data().keepAlive(std::move(media));
		return;
	}
	const auto thumb = (file->thumb.isNull() && !file->thumbbytes.isEmpty())
		? QImage::fromData(file->thumbbytes)
		: file->thumb;
	const auto thumbnail = thumb.isNull()
		? ImageWithLocation()
		: Images::FromImageInMemory(
			thumb,
			"JPG",
			file->thumbbytes);
	const auto document = session->data().processDocument(
		file->document, thumbnail);
	const auto size = (file->filesize > 0)
		? file->filesize
		: int64(file->content.size());
	if (size > 0 && file->resumeSentSize >= size) {
		document->uploadingData = nullptr;
	} else {
		auto state = std::make_unique<Data::UploadState>(size);
		state->offset = std::min(file->resumeSentSize, size);
		document->uploadingData = std::move(state);
	}
	auto media = document->createMediaView();
	if (!thumb.isNull()) {
		media->setThumbnail(thumb);
	}
	if (!file->goodThumbnail.isNull()) {
		media->setGoodThumbnail(file->goodThumbnail);
	}
	if (!file->content.isEmpty()) {
		media->setBytes(file->content);
		document->setDataAndCache(file->content);
	}
	if (!file->filepath.isEmpty()) {
		document->setLocation(Core::FileLocation(file->filepath));
	}
	session->data().keepAlive(std::move(media));
}

void ApplyLocalMediaUploadProgress(
		not_null<Main::Session*> session,
		const UploadProgress &progress) {
	const auto size = std::max(progress.size, int64(0));
	const auto offset = std::clamp(progress.offset, int64(0), size);
	if (progress.photo) {
		const auto photo = session->data().photo(PhotoId(progress.id));
		if (photo->uploadingData) {
			photo->uploadingData->size = size;
			photo->uploadingData->offset = offset;
		}
	} else {
		const auto document = session->data().document(DocumentId(progress.id));
		if (document->uploadingData) {
			document->uploadingData->size = size;
			document->uploadingData->offset = offset;
		}
	}
}

void FailLocalMediaUpload(
		not_null<Main::Session*> session,
		uint64 id,
		bool photo) {
	if (photo) {
		session->data().photo(PhotoId(id))->uploadingData = nullptr;
	} else {
		const auto document = session->data().document(DocumentId(id));
		document->uploadingData = nullptr;
		document->status = FileUploadFailed;
	}
}

std::optional<MTPInputMedia> ExistingEditMedia(
		not_null<HistoryItem*> item,
		bool spoilered,
		const Api::VideoCoverEdit &videoCover) {
	const auto media = item->media();
	if (!media || (!videoCover && spoilered == media->hasSpoiler())) {
		return std::nullopt;
	}
	if (const auto photo = media->photo()) {
		using Flag = MTPDinputMediaPhoto::Flag;
		return MTP_inputMediaPhoto(
			MTP_flags((spoilered ? Flag::f_spoiler : Flag())
				| (media->ttlSeconds() ? Flag::f_ttl_seconds : Flag())),
			photo->mtpInput(),
			MTP_int(media->ttlSeconds()),
			MTPInputDocument());
	} else if (const auto document = media->document()) {
		using Flag = MTPDinputMediaDocument::Flag;
		const auto cover = videoCover.photo ? videoCover.photo
			: videoCover.cleared ? nullptr : media->videoCover();
		const auto timestamp = media->videoTimestamp();
		return MTP_inputMediaDocument(
			MTP_flags((spoilered ? Flag::f_spoiler : Flag())
				| (media->ttlSeconds() ? Flag::f_ttl_seconds : Flag())
				| (timestamp ? Flag::f_video_timestamp : Flag())
				| (cover ? Flag::f_video_cover : Flag())),
			document->mtpInput(),
			cover ? cover->mtpInput() : MTPInputPhoto(),
			MTP_int(timestamp),
			MTP_int(media->ttlSeconds()),
			MTPstring());
	}
	return std::nullopt;
}

OperationId SubmitEdit(
		not_null<HistoryItem*> item,
		BotId bot,
		const Edit &edit,
		Completion done,
		const std::shared_ptr<FilePrepareResult> &preview) {
	const auto history = item->history();
	if (item->fullId() != edit.message || !CanEditAs(item, bot)) {
		ShowSendError(history, { u"BOT_MESSAGE_NOT_EDITABLE"_q });
		return 0;
	}
	const auto id = item->fullId();
	const auto weak = base::make_weak(&history->session());
	const auto progress = preview
		? LocalUploadProgress(&history->session(), { LocalUploadTarget{
			.id = preview->id,
			.photo = preview->type == SendMediaType::Photo,
			.message = id,
		} })
		: UploadCallback();
	const auto operation = history->session().domain().botUse().editMessage(
		bot, edit, [weak, id, preview,
			done = std::move(done)](const Result &result) {
			if (const auto session = weak.get()) {
				auto &owner = session->data();
				const auto item = owner.message(id);
				if (result.state == OperationState::Completed) {
					for (const auto &message : result.data) {
						if (preview && item && message.type() == mtpc_message
							&& message.c_message().vid().v == id.msg.bare
							&& peerFromMTP(message.c_message().vpeer_id()) == id.peer) {
							if (const auto media = item->media()) {
								if (const auto server = message.c_message().vmedia()) {
									server->match([&](const MTPDmessageMediaPhoto &data) {
										if (const auto source = media->photo()) {
											if (const auto photo = data.vphoto()) {
												owner.processPhoto(*photo)->collectLocalData(source);
											}
										}
									}, [&](const MTPDmessageMediaDocument &data) {
										if (const auto source = media->document()) {
											if (const auto document = data.vdocument()) {
												owner.processDocument(*document)->collectLocalData(source);
											}
										}
									}, [&](const auto &) {});
								}
							}
						}
						if (preview && item && item->isEditingMedia()) {
							item->removeFromSharedMediaIndex();
							item->clearSavedMedia();
							item->addToSharedMediaIndex();
							item->setIsLocalUpdateMedia(true);
						}
						owner.updateEditedMessage(message);
						if (preview && item) {
							item->setIsLocalUpdateMedia(false);
						}
					}
				} else if (preview) {
					if (item) {
						item->returnSavedMedia();
					}
					FailLocalMediaUpload(session, preview->id,
						preview->type == SendMediaType::Photo);
				}
				owner.sendHistoryChangeNotifications();
			}
			if (done) {
				done(result);
			}
		}, progress);
	if (operation && preview) {
		PrepareLocalMediaPreview(&history->session(), preview);
		const auto media = LocalMedia(*preview);
		auto edition = HistoryMessageEdition();
		edition.mtpMedia = &media;
		edition.textWithEntities = edit.text.value_or(TextWithEntities());
		edition.invertMedia = edit.options.invertCaption;
		edition.useSameViews = true;
		edition.useSameForwards = true;
		edition.useSameMarkup = true;
		edition.useSameReplies = true;
		edition.useSameReactions = true;
		edition.useSameSuggest = true;
		edition.savePreviousMedia = true;
		item->applyEdition(std::move(edition));
		history->session().data().sendHistoryChangeNotifications();
	}
	return operation;
}

bool EditPrepared(
		BotId bot,
		not_null<Main::Session*> session,
		const std::shared_ptr<FilePrepareResult> &file) {
	if (!file || !file->to.replaceMediaOf) {
		return false;
	}
	const auto item = session->data().message(
		file->to.peer, file->to.replaceMediaOf);
	const auto done = file->to.botUseEditDone;
	if (!item || !CanEditAs(item, bot)) {
		if (const auto history = session->data().historyLoaded(file->to.peer)) {
			ShowSendError(history, { u"BOT_MESSAGE_NOT_EDITABLE"_q });
		}
		if (done) {
			(*done)(false, u"BOT_MESSAGE_NOT_EDITABLE"_q);
		}
		return false;
	}
	const auto operation = SubmitEdit(
		item,
		bot,
		Edit{
			.message = item->fullId(),
			.text = SnapshotText(file->caption),
			.media = file,
			.options = file->to.options,
		},
		[weak = base::make_weak(session.get()), done](const Result &result) {
			if (done) {
				(*done)(result.state == OperationState::Completed,
					result.error.type);
			} else if (result.state != OperationState::Completed) {
				if (const auto session = weak.get()) {
					if (const auto history = session->data().historyLoaded(result.peer)) {
						ShowSendError(history, result.error);
					}
				}
			}
		},
		file);
	if (!operation && done) {
		(*done)(false, u"BOT_EDIT_FAILED"_q);
	} else if (!operation) {
		ShowSendError(item->history(), { u"BOT_EDIT_FAILED"_q });
	}
	return operation != 0;
}

BotId RichDraftBot(not_null<History*> history, const FullReplyTo &reply) {
	return history->session().botUseChats().richDraftBot(
		history->peer->id,
		reply.topicRootId,
		reply.monoforumPeerId).value_or(0);
}

Completion RichDraftCompletion(
		const Api::SendAction &action,
		std::shared_ptr<const Iv::RichPage> expected) {
	if (!action.clearDraft) {
		return {};
	}
	const auto history = action.history;
	const auto peer = history->peer->id;
	const auto topicRootId = action.replyTo.topicRootId;
	const auto monoforumPeerId = action.replyTo.monoforumPeerId;
	const auto draft = history->cloudDraft(topicRootId, monoforumPeerId);
	if (!expected) {
		expected = draft ? draft->richMessage : nullptr;
	}
	if (!expected) {
		return {};
	}
	return [weak = base::make_weak(&history->session()),
			peer, topicRootId, monoforumPeerId, expected](const Result &result) {
		if (result.state != OperationState::Completed) {
			return;
		}
		const auto session = weak.get();
		const auto history = session
			? session->data().historyLoaded(peer) : nullptr;
		if (!history) {
			return;
		}
		const auto current = history->cloudDraft(topicRootId, monoforumPeerId);
		if (current && current->richMessage != expected) {
			return;
		}
		session->botUseChats().clearRichDraft(
			peer, topicRootId, monoforumPeerId);
		history->clearCloudDraft(topicRootId, monoforumPeerId);
		if (const auto thread = history->threadFor(
				topicRootId, monoforumPeerId)) {
			const auto cleared = history->createCloudDraft(
				topicRootId, monoforumPeerId, nullptr);
			if (cleared) {
				session->api().saveDraftToCloud(not_null{ thread }, *cleared);
			}
		}
		history->applyCloudDraft(topicRootId, monoforumPeerId);
	};
}

bool SendText(BotId bot, Api::MessageToSend message, std::optional<MsgId> localId) {
	const auto history = message.action.history;
	if (const auto error = ValidateSend(bot, message.action)) {
		ShowSendError(history, error);
		return false;
	}
	const auto info = FindBot(history, bot);
	auto left = SnapshotText(message.textWithTags);
	TextUtilities::PrepareForSending(left,
		Ui::ItemTextOptions(history, history->session().user()).flags);
	auto sending = TextWithEntities();
	auto locals = std::vector<FullMsgId>();
	const auto limit = Data::PremiumLimits(&history->session()).messageLengthDefault();
	const auto web = !message.webPage.url.isEmpty();
	auto first = true;
	while (TextUtilities::CutPart(sending, left, limit) || (first && web)) {
		TextUtilities::Trim(sending);
		const auto id = FullMsgId(history->peer->id,
			localId ? std::exchange(localId, std::nullopt).value()
				: history->session().data().nextLocalMessageId());
		locals.push_back(id);
		const auto part = TextWithTags{
			sending.text,
			TextUtilities::ConvertEntitiesToTextTags(sending.entities),
		};
		auto current = message;
		current.textWithTags = part;
		if (!left.empty()) {
			current.webPage = {};
		}
		history->addNewLocalMessage(
			LocalFields(current.action, info.userId, id.msg),
			sending, MTP_messageMediaEmpty());
		history->session().botUseChats().beginSend(id, info.userId);
		history->session().api().sendAction(current.action);
		const auto completion = CompletionFor(history, { id });
		const auto operation = history->session().domain().botUse().sendText(
			bot, current, completion);
		if (!operation) {
			return false;
		}
		first = false;
	}
	if (!locals.empty()) {
		NotifySent(history);
	}
	return true;
}

bool SendLocation(
		BotId bot,
		Api::SendAction action,
		float64 lat,
		float64 lon) {
	action.clearDraft = false;
	const auto history = action.history;
	if (const auto error = ValidateSend(bot, action)) {
		ShowSendError(history, error);
		return false;
	}
	const auto location = Data::LocationPoint::FromCoordinates(lat, lon);
	if (!location) {
		ShowSendError(history, { u"GEO_POINT_INVALID"_q });
		return false;
	}
	const auto info = FindBot(history, bot);
	const auto id = FullMsgId(
		history->peer->id,
		history->owner().nextLocalMessageId());
	history->addNewLocalMessage(
		LocalFields(action, info.userId, id.msg),
		TextWithEntities(),
		MTP_messageMediaGeo(location->toMTP()));
	history->session().botUseChats().beginSend(id, info.userId);
	history->session().api().sendAction(action);
	const auto operation = history->session().domain().botUse().sendLocation(
		bot,
		action,
		lat,
		lon,
		CompletionFor(history, { id }));
	if (!operation) {
		return false;
	}
	NotifySent(history);
	return true;
}

bool SendPrepared(
		BotId bot,
		not_null<Main::Session*> session,
		const std::shared_ptr<FilePrepareResult> &file,
		std::optional<MsgId> localId) {
	if (!file) {
		return false;
	}
	if (file->to.replaceMediaOf) {
		if (const auto history = session->data().historyLoaded(file->to.peer)) {
			ShowSendError(history, { u"UNSUPPORTED_SEND_OPTIONS"_q });
		}
		return false;
	}
	const auto history = session->data().history(file->to.peer);
	auto action = Api::SendAction(history, file->to.options);
	action.replyTo = file->to.replyTo;
	action.clearDraft = false;
	if (const auto error = ValidateSend(bot, action)) {
		ShowSendError(history, error);
		return false;
	}
	auto files = std::vector<std::shared_ptr<FilePrepareResult>>();
	const auto album = file->album.lock();
	if (album) {
		const auto item = ranges::find(album->items, file->taskId, &SendingAlbum::Item::taskId);
		if (item == end(album->items)) {
			return false;
		}
		item->prepared = file;
		if (!ranges::all_of(album->items, [](const SendingAlbum::Item &item) {
			return bool(item.prepared);
		})) {
			return true;
		}
		if (album->sent) {
			return true;
		}
		album->sent = true;
		for (const auto &entry : album->items) {
			files.push_back(entry.prepared);
		}
	} else {
		files.push_back(file);
	}
	auto uploads = std::vector<DedupUpload>();
	const auto resumed = ranges::any_of(files, [](const auto &prepared) {
		return prepared->resumeTransferId != 0;
	});
	if (!resumed) {
		uploads = FilterDedupUploads(history->peer->id, files);
	} else {
		for (auto i = size_t(); i != files.size(); ++i) {
			const auto &prepared = files[i];
			if (!IsDedupUploadType(prepared->type)) {
				continue;
			}
			const auto hash = DedupUploadHash(*prepared);
			if (hash.isEmpty()) {
				continue;
			}
			uploads.push_back({
				.hash = hash,
				.documentId = prepared->id,
				.index = i,
				.photo = (prepared->type == SendMediaType::Photo),
			});
		}
	}
	if (files.empty()) {
		session->api().sendAction(action);
		return true;
	}
	auto &order = session->domain().botUse().sendOrder();
	if (!resumed) {
		const auto &bots = session->domain().botUse().bots();
		auto ready = std::vector<BotId>();
		ready.reserve(bots.size());
		for (const auto &botInfo : bots) {
			if (botInfo.id && botInfo.userId && botInfo.state == State::Ready) {
				ready.push_back(botInfo.id);
			}
		}
		bot = order.pickBot(ready, bot);
		action.options.botUse = bot;
		if (const auto error = ValidateSend(bot, action)) {
			ShowSendError(history, error);
			return false;
		}
	}
	for (const auto &prepared : files) {
		prepared->to.options.botUse = bot;
	}
	auto batches = std::vector<std::shared_ptr<UploadBatch>>();
	for (const auto &prepared : files) {
		if (const auto batch = prepared->batch; batch && !batch->sessionId) {
			batch->sessionId = session->uniqueId();
		}
		batches.push_back(prepared->batch);
	}
	for (const auto &prepared : files) {
		auto source = MediaSource();
		if (const auto error = SnapshotMedia(*prepared, source)) {
			FinalizeDedupUploads(uploads, false);
			for (auto i = size_t(); i != batches.size(); ++i) {
				CountUploadBatch(batches, i, false);
			}
			ShowSendError(history, error);
			return false;
		}
		PrepareLocalMediaPreview(session, prepared);
	}
	const auto info = FindBot(history, bot);
	auto locals = std::vector<FullMsgId>();
	auto targets = std::vector<LocalUploadTarget>();
	auto resume = std::make_shared<PendingResumeList>();
	for (const auto &prepared : files) {
		const auto id = FullMsgId(history->peer->id,
			localId ? std::exchange(localId, std::nullopt).value()
				: session->data().nextLocalMessageId());
		locals.push_back(id);
		if (album) {
			const auto item = ranges::find(
				album->items,
				prepared->taskId,
				&SendingAlbum::Item::taskId);
			if (item != end(album->items)) {
				item->msgId = id;
			}
		}
		targets.push_back({
			.id = prepared->id,
			.photo = prepared->type == SendMediaType::Photo,
			.message = id,
		});
		resume->items.push_back({
			.local = id,
			.file = prepared,
			.uploaded = prepared->resumeSentSize,
		});
		auto caption = SnapshotText(prepared->caption);
		TextUtilities::Trim(caption);
		const auto itemAction = Api::SendAction(history, action.options);
		history->addNewLocalMessage(
			LocalFields(itemAction, info.userId, id.msg,
				(files.size() > 1 && album) ? album->groupId : 0),
			caption, LocalMedia(*prepared));
		session->botUseChats().beginSend(id, info.userId);
	}
	session->api().sendAction(action);
	RegisterUploadRows(session, locals, files, resume);
	const auto forget = [weak = base::make_weak(session), resume](bool remove) {
		auto files = std::vector<std::shared_ptr<FilePrepareResult>>();
		files.reserve(resume->items.size());
		for (const auto &item : resume->items) {
			if (item.file && item.file->resumeTransferId) {
				ActiveResumeTransfers().erase(item.file->resumeTransferId);
			}
			files.push_back(item.file);
		}
		if (remove) {
			if (const auto strong = weak.get()) {
				RemoveBotResume(strong, files);
				strong->uploader().resetPauseIfIdle();
			}
		}
	};
	const auto done = [forget](const Result &result) {
		forget(result.state != OperationState::Failed && !Core::Quitting());
	};
	const auto completion = CompletionFor(
		history,
		locals,
		uploads,
		batches,
		done);
	const auto ticket = order.enqueue(history->peer->id);
	order.botStarted(bot);
	const auto released = [=](const Result &result) {
		session->domain().botUse().sendOrder().botFinished(bot);
		completion(result);
	};
	auto operation = OperationId();
	if (files.size() > 1) {
		operation = session->domain().botUse().sendAlbum(
			bot,
			action,
			files,
			released,
			LocalUploadProgress(session, std::move(targets), resume),
			ticket);
	} else {
		auto message = Api::MessageToSend(action);
		message.textWithTags = files.front()->caption;
		operation = session->domain().botUse().sendMedia(
			bot,
			message,
			files.front(),
			released,
			LocalUploadProgress(session, std::move(targets), resume),
			ticket);
	}
	if (!operation) {
		order.advance(ticket);
		order.botFinished(bot);
		RemoveUploadRows(session, locals);
		forget(false);
		RemoveBotResume(session, files);
		FinalizeDedupUploads(uploads, false);
		for (auto i = size_t(); i != batches.size(); ++i) {
			CountUploadBatch(batches, i, false);
		}
		return false;
	}
	const auto cancel = [weak = base::make_weak(session), operation] {
		if (const auto strong = weak.get()) {
			strong->domain().botUse().cancel(operation);
		}
	};
	const auto setPaused = [weak = base::make_weak(session), operation](
			bool paused) {
		if (const auto strong = weak.get()) {
			strong->domain().botUse().setPaused(operation, paused);
		}
	};
	for (const auto &id : locals) {
		session->uploader().setExternalUploadCancel(id, cancel);
		session->uploader().setExternalUploadPause(id, setPaused);
	}
	NotifySent(history);
	return true;
}

bool SendExisting(
		BotId bot,
		Api::MessageToSend message,
		PhotoData *photo,
		DocumentData *document,
		std::optional<MsgId> localId) {
	const auto history = message.action.history;
	if (const auto error = ValidateSend(bot, message.action)) {
		ShowSendError(history, error);
		return false;
	}
	if (!photo && !document) {
		return false;
	}
	if (document && document->sticker()) {
		const auto fullId = FullMsgId(
			history->peer->id,
			localId ? *localId : history->owner().nextLocalMessageId());
		const auto info = FindBot(history, bot);
		auto caption = SnapshotText(message.textWithTags);
		TextUtilities::Trim(caption);
		const auto fields = LocalFields(message.action, info.userId, fullId.msg);
		history->addNewLocalMessage(
			HistoryItemCommonFields(fields),
			not_null{ document },
			caption);
		history->session().botUseChats().beginSend(fullId, info.userId);
		history->session().api().sendAction(message.action);
		const auto operation = history->session().domain().botUse().sendSticker(
			bot,
			message,
			document->mtpInput(),
			CompletionFor(history, { fullId }));
		if (!operation) {
			return false;
		}
		NotifySent(history);
		return true;
	}
	const auto available = photo
		? (!photo->createMediaView()->imageBytes(Data::PhotoSize::Large).isEmpty()
			|| !photo->location(true).isEmpty())
		: (!document->createMediaView()->bytes().isEmpty()
			|| !document->location(true).isEmpty());
	if (!available) {
		const auto lifetime = std::make_shared<rpl::lifetime>();
		const auto weak = base::make_weak(&history->session());
		const auto resume = [=] {
			if (!weak.get()) {
				lifetime->destroy();
				return;
			}
			const auto ready = photo
				? (!photo->createMediaView()->imageBytes(Data::PhotoSize::Large).isEmpty()
					|| !photo->location(true).isEmpty())
				: (!document->createMediaView()->bytes().isEmpty()
					|| !document->location(true).isEmpty());
			if (ready) {
				lifetime->destroy();
				if (!SendExisting(bot, message, photo, document, localId)) {
					ShowSendError(history, { u"MEDIA_SOURCE_MISSING"_q });
				}
			} else if (photo ? photo->failed(Data::PhotoSize::Large)
				: !document->loading()) {
				lifetime->destroy();
				ShowSendError(history, { u"MEDIA_SOURCE_MISSING"_q });
			}
		};
		if (photo) {
			history->session().data().photoLoadProgress(
			) | rpl::filter([=](not_null<PhotoData*> value) {
				return value == photo;
			}) | rpl::on_next(resume, *lifetime);
			photo->load(Data::PhotoSize::Large, Data::FileOrigin());
		} else {
			history->session().data().documentLoadProgress(
			) | rpl::filter([=](not_null<DocumentData*> value) {
				return value == document;
			}) | rpl::on_next(resume, *lifetime);
			document->save(Data::FileOrigin(), QString(),
				LoadFromCloudOrLocal, true);
		}
		return true;
	}
	const auto id = base::RandomValue<uint64>();
	auto descriptor = FilePrepareDescriptor{
		.id = id,
		.type = photo ? SendMediaType::Photo : SendMediaType::File,
		.to = FileLoadTo(history->peer->id, message.action.options,
			message.action.replyTo, MsgId()),
		.caption = message.textWithTags,
	};
	descriptor.to.botUse = bot;
	auto prepared = std::make_shared<FilePrepareResult>(std::move(descriptor));
	if (photo) {
		prepared->content = photo->createMediaView()->imageBytes(Data::PhotoSize::Large);
		prepared->filepath = photo->location(true).name();
		prepared->photo = MTP_photoEmpty(MTP_long(id));
		prepared->filename = u"photo.jpg"_q;
		prepared->filemime = u"image/jpeg"_q;
	} else {
		prepared->content = document->createMediaView()->bytes();
		prepared->filepath = document->location(true).name();
		prepared->type = document->isVoiceMessage()
			? SendMediaType::Audio
			: document->isVideoMessage()
			? SendMediaType::Round
			: SendMediaType::File;
		prepared->document = MTP_document(
			MTP_flags(0), MTP_long(id), MTP_long(0), MTP_bytes(),
			MTP_int(base::unixtime::now()), MTP_string(document->mimeString()),
			MTP_long(document->size), MTPVector<MTPPhotoSize>(),
			MTPVector<MTPVideoSize>(), MTP_int(0),
			Api::ComposeSendingDocumentAttributes(document));
		prepared->filename = document->filename();
		prepared->filemime = document->mimeString();
		prepared->forceFile = document->isVideoFile();
	}
	if (prepared->content.isEmpty() && prepared->filepath.isEmpty()) {
		ShowSendError(history, { u"MEDIA_SOURCE_MISSING"_q });
		return false;
	}
	const auto fullId = FullMsgId(history->peer->id,
		localId ? *localId : history->session().data().nextLocalMessageId());
	PrepareLocalMediaPreview(&history->session(), prepared);
	const auto info = FindBot(history, bot);
	auto caption = SnapshotText(message.textWithTags);
	TextUtilities::Trim(caption);
	const auto fields = LocalFields(message.action, info.userId, fullId.msg);
	history->addNewLocalMessage(
		HistoryItemCommonFields(fields),
		caption,
		LocalMedia(*prepared));
	history->session().botUseChats().beginSend(fullId, info.userId);
	history->session().api().sendAction(message.action);
	auto resume = std::make_shared<PendingResumeList>();
	resume->items.push_back({
		.local = fullId,
		.file = prepared,
		.uploaded = prepared->resumeSentSize,
	});
	RegisterUploadRows(&history->session(), { fullId }, { prepared }, resume);
	const auto forget = [weak = base::make_weak(&history->session()), prepared, resume](
			bool remove) {
		if (prepared->resumeTransferId) {
			ActiveResumeTransfers().erase(prepared->resumeTransferId);
		}
		if (remove) {
			if (const auto strong = weak.get()) {
				RemoveBotResume(strong, { prepared });
				strong->uploader().resetPauseIfIdle();
			}
		}
	};
	const auto done = [forget](const Result &result) {
		forget(result.state != OperationState::Failed && !Core::Quitting());
	};
	const auto operation = history->session().domain().botUse().sendMedia(
		bot,
		message,
		prepared,
		CompletionFor(history, { fullId }, {}, {}, done),
		LocalUploadProgress(&history->session(), { LocalUploadTarget{
			.id = prepared->id,
			.photo = prepared->type == SendMediaType::Photo,
			.message = fullId,
		} }, resume));
	if (!operation) {
		RemoveUploadRows(&history->session(), { fullId });
		forget(false);
		RemoveBotResume(&history->session(), { prepared });
		return false;
	}
	history->session().uploader().setExternalUploadCancel(
		fullId,
		[weak = base::make_weak(&history->session()), operation] {
			if (const auto strong = weak.get()) {
				strong->domain().botUse().cancel(operation);
			}
		});
	history->session().uploader().setExternalUploadPause(
		fullId,
		[weak = base::make_weak(&history->session()), operation](bool paused) {
			if (const auto strong = weak.get()) {
				strong->domain().botUse().setPaused(operation, paused);
			}
		});
	NotifySent(history);
	return true;
}

bool SendRich(
		BotId bot,
		std::shared_ptr<const Iv::RichPage> page,
		Api::SendAction action,
		const std::vector<RichMediaSource> &sources,
		Completion done) {
	const auto history = action.history;
	if (const auto error = ValidateSend(bot, action)) {
		ShowSendError(history, error);
		return false;
	}
	if (!page) {
		ShowSendError(history, { u"RICH_MESSAGE_EMPTY"_q });
		return false;
	}
	auto probe = Operation();
	if (const auto error = SnapshotRich(*page, sources, probe)) {
		ShowSendError(history, error);
		return false;
	}
	const auto id = FullMsgId(history->peer->id,
		history->session().data().nextLocalMessageId());
	const auto info = FindBot(history, bot);
	auto targets = std::vector<LocalUploadTarget>();
	for (const auto &source : sources) {
		if (source.file) {
			PrepareLocalMediaPreview(&history->session(), source.file);
			targets.push_back({
				.id = source.file->id,
				.photo = source.file->type == SendMediaType::Photo,
				.message = id,
			});
		}
	}
	const auto item = history->addNewLocalMessage(
		LocalFields(action, info.userId, id.msg),
		TextWithEntities(),
		MTP_messageMediaEmpty());
	item->applyLocalRichPage(page);
	history->session().botUseChats().beginSend(id, info.userId);
	history->session().api().sendAction(action);
	auto dedupSources = std::vector<RichMediaSource>();
	for (const auto &source : sources) {
		if (!source.dedupHash.isEmpty() && source.id) {
			dedupSources.push_back(source);
		}
	}
	auto completion = [
			peer = history->peer->id,
			dedupSources = std::move(dedupSources),
			done = std::move(done)](const Result &result) mutable {
		const auto sent = (result.state == OperationState::Completed)
			&& !result.messages.empty()
			&& result.messages.front().peer == peer;
		if (sent) {
			const auto msg = result.messages.front().msg;
			for (const auto &source : dedupSources) {
				RecordRichDedupDestination(
					source.dedupHash,
					source.id,
					source.photo,
					peer,
					msg);
			}
		} else {
			for (const auto &source : dedupSources) {
				RemoveRichDedupPending(source.id, source.photo);
			}
		}
		if (done) {
			done(result);
		}
	};
	const auto operation = history->session().domain().botUse().sendRichMessage(
		bot,
		page,
		action,
		CompletionFor(history, { id }, std::move(completion)),
		sources,
		LocalUploadProgress(&history->session(), std::move(targets)));
	if (!operation) {
		return false;
	}
	NotifySent(history);
	return true;
}

void SaveViaBot(
		not_null<Window::SessionController*> controller,
		FullMsgId id) {
	FileDialog::GetFolder(
		controller->window().widget().get(),
		tr::lng_download_path_choose(tr::now),
		QString(),
		[weak = base::make_weak(&controller->session()), id](
				const QString &result) {
			if (result.isEmpty()) {
				return;
			}
			const auto strong = weak.get();
			if (!strong) {
				return;
			}
			const auto folder = result.endsWith('/')
				? result
				: (result + '/');
			DownloadOrFallback(strong, id, folder, 0, {}, false);
		});
}

void DownloadOrFallback(
		not_null<Main::Session*> session,
		FullMsgId id,
		const QString &folder,
		uint64 batchId,
		std::shared_ptr<DownloadBatch> batch,
		bool applySubfolder) {
	const auto item = session->data().message(id);
	if (!item) {
		return;
	}
	const auto peerForFolder = item->history()->peer.get();
	auto topicName = QString();
	if (peerForFolder->isForum()) {
		const auto rootId = item->topicRootId();
		if (rootId != Data::ForumTopic::kGeneralId) {
			if (const auto topic = peerForFolder->forumTopicFor(rootId)) {
				topicName = topic->title();
			}
		}
	}
	const auto subfolder = [&] {
		const auto media = item->media();
		if (media && media->document()) {
			return DownloadSubfolderForDocument(
				media->document(),
				peerForFolder,
				topicName);
		} else if (media && media->photo()) {
			return DownloadSubfolderForPhoto(
				peerForFolder,
				topicName);
		}
		return QString();
	}();
	const auto resolvedFolder = (applySubfolder && !subfolder.isEmpty())
		? (QDir(folder).filePath(subfolder) + u"/"_q)
		: folder;
	if (applySubfolder && !subfolder.isEmpty()) {
		QDir().mkpath(resolvedFolder);
	}
	if (!batch) {
		batch = MakeDownloadBatch(1);
		batch->displayName = item->media() && item->media()->document()
			? item->media()->document()->filename()
			: QString();
		batch->sessionId = session->uniqueId();
		batch->destDir = resolvedFolder;
		batch->srcName = item->history()->peer->name();
		batchId = batch->id;
	}
	const auto accountDownload = [=] {
		if (const auto media = item->media()) {
			if (const auto document = media->document()) {
				DocumentSaveClickHandler::SaveAndTrack(
					id,
					not_null<DocumentData*>{ document },
					DocumentSaveClickHandler::Mode::ToCacheOrFile);
			} else if (const auto photo = media->photo()) {
				if (const auto view = photo->createMediaView()) {
					view->wanted(Data::PhotoSize::Large, id);
					const auto sessionPtr = session.get();
					const auto lifetime = std::make_shared<rpl::lifetime>();
					const auto finish = [view, lifetime, id, folder = resolvedFolder] {
						if (view->imageBytes(Data::PhotoSize::Large).isEmpty()) {
							return;
						}
						QDir().mkpath(folder);
						const auto path = folder
							+ filedialogDefaultName(
								u"photo"_q,
								u".jpg"_q,
								folder);
						view->saveToFile(path);
						lifetime->destroy();
					};
					if (!view->imageBytes(Data::PhotoSize::Large).isEmpty()) {
						finish();
					} else if (sessionPtr) {
						sessionPtr->downloaderTaskFinished(
						) | rpl::on_next([finish] { finish(); }, *lifetime);
					}
				}
			}
		}
	};
	auto &manager = session->domain().botUse();
	LOG(("BOTDL DownloadOrFallback peer=%1 msg=%2 usable=%3 doc=%4 photo=%5").arg(item->history()->peer->id.value).arg(item->id.bare).arg(int(manager.hasUsableBot())).arg(int(item->media() && item->media()->document())).arg(int(item->media() && item->media()->photo())));
	if (!manager.hasUsableBot()) {
		if (const auto window = session->tryResolveWindow(item->history()->peer)) {
			window->showToast(tr::lng_bot_use_download_no_bot(tr::now));
		}
		accountDownload();
		return;
	}
	const auto &media = item->media();
	if (!media || (!media->document() && !media->photo())) {
		accountDownload();
		return;
	}
	DocumentData *document = media->document();
	const auto peerId = item->history()->peer->id;
	const auto peer = Peer{ .id = peerId, .channel = IsChannel(peerId) };
	const auto ran = std::make_shared<bool>(false);
	HistoryItem *rowItemRaw = nullptr;
	if (document) {
		rowItemRaw = Core::App().downloadManager()
			.generateExternalItem(document, item).get();
	}
	const auto finishRow = [=](const Result &result) {
		if (!rowItemRaw) {
			return;
		}
		if (result.state == OperationState::Completed) {
			Core::App().downloadManager().finishLoadingExternal(
				not_null<HistoryItem*>{ rowItemRaw },
				result.path);
		} else {
			Core::App().downloadManager().removeLoadingExternal(
				not_null<HistoryItem*>{ rowItemRaw });
			if (!result.path.isEmpty() && result.downloaded < result.total) {
				const auto root = DownloadRootPath(session);
				const auto removed = QFile::remove(result.path);
				const auto exists = QFileInfo(result.path).exists();
				LOG(("BOTDL cleanup path=%1 downloaded=%2 total=%3 removed=%4 exists=%5 root=%6").arg(result.path).arg(result.downloaded).arg(result.total).arg(int(removed)).arg(int(exists)).arg(root));
				if (!exists) {
					PruneEmptyDownloadFolders(session, result.path, root);
				}
				}
			if (result.path.isEmpty()) {
				const auto root = DownloadRootPath(session);
				PruneEmptyDownloadFolders(session, resolvedFolder + u"/_"_q, root);
			}
		}
	};
	const auto downloadIdHolder = std::make_shared<DownloadId>();
	if (rowItemRaw && document) {
		Core::App().downloadManager().addLoadingExternal(
			{ .item = not_null<HistoryItem*>{ rowItemRaw }, .document = document },
			resolvedFolder,
			document->size,
			[weak = base::weak_ptr<Main::Session>(session.get()),
					holder = downloadIdHolder] {
				if (const auto strong = weak.get()) {
					strong->domain().botUse().cancelDownload(*holder);
				}
			},
			batchId,
			[weak = base::weak_ptr<Main::Session>(session.get()),
					holder = downloadIdHolder](bool paused) {
				if (const auto strong = weak.get()) {
					strong->domain().botUse().setDownloadPaused(
						*holder,
						paused);
				}
			});
	}
	auto downloadId = DownloadId();
	downloadId = manager.download(
		DownloadRequest{
			.peer = peer,
			.id = item->id,
			.folder = resolvedFolder },
		[rowItemRaw, session = base::weak_ptr<Main::Session>(session.get()), id](const Result &result) {
			if (rowItemRaw && result.total > 0) {
				Core::App().downloadManager().updateLoadingExternal(
					not_null<HistoryItem*>{ rowItemRaw },
					result.downloaded,
					result.total);
				if (const auto strong = session.get()) {
					if (const auto chatItem = strong->data().message(id)) {
						chatItem->history()->owner().requestItemRepaint(
							not_null<const HistoryItem*>{ chatItem });
					}
				}
			}
		},
		[session = base::weak_ptr<Main::Session>(session.get()),
				id,
				holder = downloadIdHolder,
				finishRow,
				ran,
				accountDownload = std::move(accountDownload),
				batch = std::move(batch)](
					const Result &result) mutable {
			if (*ran) {
				return;
			}
			*ran = true;
			finishRow(result);
			if (batch) {
				if (result.state == OperationState::Completed) {
					batch->addDownloaded();
				} else if (result.state == OperationState::Cancelled) {
					batch->addFailed();
				} else {
					batch->addFailed();
				}
			}
			LOG(("BOTDL done state=%1 error=%2/%3 holderId=%4").arg(int(result.state)).arg(result.error.type).arg(result.error.code).arg(*holder));
			if (const auto strong = session.get()) {
				if (const auto chatItem = strong->data().message(id)) {
					chatItem->history()->owner().requestItemRepaint(
						not_null<const HistoryItem*>{ chatItem });
				}
			}
			if (result.state != OperationState::Completed
				&& result.state != OperationState::Cancelled) {
				if (const auto strong = session.get()) {
					strong->domain().botUse().cancelDownload(*holder);
					accountDownload();
				}
			}
		});
	*downloadIdHolder = downloadId;
}

void ResumeUploads(not_null<Main::Session*> session) {
	struct AlbumGroup {
		uint64 groupId = 0;
		int count = 0;
		std::vector<Data::UlResumeRecord> records;
	};
	const auto sessionId = session->uniqueId();
	auto &db = Core::App().downloadManager().dedupDb();
	auto &active = ActiveResumeTransfers();
	const auto knownBot = [&](BotId bot) {
		return ranges::any_of(session->domain().botUse().bots(), [&](const BotInfo &info) {
			return info.id == bot;
		});
	};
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
	auto records = db.loadAllUlResume(sessionId);
	for (auto &record : records) {
		if (!record.botId) {
			continue;
		}
		const auto missing = !QFileInfo::exists(record.path);
		const auto gone = missing || !knownBot(record.botId);
		if (gone || active.contains(record.transferId)) {
			if (gone) {
				db.removeUlResumeById(sessionId, record.transferId);
			}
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
			db.removeUlResumeById(sessionId, record.transferId);
			return std::shared_ptr<FilePrepareResult>();
		}
		if (!file->resumeTransferId) {
			file->resumeTransferId = base::RandomValue<uint64>()
				& 0x7FFFFFFFFFFFFFFFULL;
		}
		return file;
	};
	const auto send = [&](const Data::UlResumeRecord &record) {
		if (const auto file = restore(record)) {
			if (!SendPrepared(record.botId, session, file)) {
				RemoveBotResume(session, { file });
			}
		}
	};
	for (const auto &record : singles) {
		send(record);
	}
	for (auto &group : albums) {
		if (int(group.records.size()) != group.count
			|| group.records.size() < 2) {
			for (const auto &record : group.records) {
				send(record);
			}
			continue;
		}
		std::sort(
			begin(group.records),
			end(group.records),
			[](const auto &a, const auto &b) {
				return a.albumIndex < b.albumIndex;
			});
		auto files = std::vector<std::shared_ptr<FilePrepareResult>>();
		files.reserve(group.records.size());
		for (const auto &record : group.records) {
			if (auto file = restore(record)) {
				files.push_back(std::move(file));
			} else {
				break;
			}
		}
		if (files.size() != group.records.size()) {
			for (const auto &file : files) {
				if (!SendPrepared(
						group.records.front().botId,
						session,
						file)) {
					RemoveBotResume(session, { file });
				}
			}
			continue;
		}
		auto taskIds = std::vector<TaskId>();
		taskIds.reserve(files.size());
		for (const auto &file : files) {
			file->taskId = file.get();
			taskIds.push_back(file->taskId);
		}
		const auto album = session->api().registerSendingAlbum(
			PeerId(group.records.front().peerId),
			group.groupId,
			taskIds,
			files.front()->to.options);
		const auto batch = Api::MakeUploadBatch(int(files.size()));
		for (const auto &file : files) {
			file->album = album;
			file->batch = batch;
		}
		for (const auto &file : files) {
			if (!SendPrepared(group.records.front().botId, session, file)) {
				RemoveBotResume(session, files);
				album->items.clear();
				album->expectedCount = 0;
				session->api().dropSendingAlbum(album->groupId);
				break;
			}
		}
	}
}

} // namespace BotUse
