/*
This file is part of Telegram Desktop,
the official desktop application for the Telegram messaging service.

For license and copyright information please follow this link:
https://github.com/telegramdesktop/tdesktop/blob/master/LEGAL
*/
#include "data/data_file_click_handler.h"

#include "core/application.h"
#include "core/click_handler_types.h"
#include "core/file_utilities.h"
#include "data/data_document.h"
#include "data/data_document_resolver.h"
#include "data/data_download_manager.h"
#include "bot_use/bot_use_sending.h"
#include "enhanced_forward.h"
#include "storage/file_upload.h"
#include "data/data_photo.h"
#include "data/data_peer.h"
#include "history/history.h"
#include "lang/lang_keys.h"
#include "ui/toast/toast.h"
#include "history/history_item.h"
#include "data/data_forum_topic.h"
#include "data/data_session.h"
#include "main/main_session.h"
#include "main/main_account.h"
#include "base/weak_ptr.h"
#include "base/random.h"
#include "base/unixtime.h"
#include "ui/layers/generic_box.h"
#include "ui/widgets/labels.h"
#include "window/window_controller.h"
#include "styles/style_layers.h"
#include "rpl/rpl.h"

#include <QtCore/QFileInfo>

FileClickHandler::FileClickHandler(FullMsgId context)
: _context(context) {
}

void FileClickHandler::setMessageId(FullMsgId context) {
	_context = context;
}

FullMsgId FileClickHandler::context() const {
	return _context;
}

not_null<DocumentData*> DocumentClickHandler::document() const {
	return _document;
}

DocumentWrappedClickHandler::DocumentWrappedClickHandler(
	ClickHandlerPtr wrapped,
	not_null<DocumentData*> document,
	FullMsgId context)
: DocumentClickHandler(document, context)
, _wrapped(wrapped) {
}

void DocumentWrappedClickHandler::onClickImpl() const {
	_wrapped->onClick({ Qt::LeftButton });
}

DocumentClickHandler::DocumentClickHandler(
	not_null<DocumentData*> document,
	FullMsgId context)
: FileClickHandler(context)
, _document(document) {
	setProperty(
		kDocumentLinkMediaProperty,
		reinterpret_cast<qulonglong>(_document.get()));
}

QString DocumentClickHandler::tooltip() const {
	return property(kDocumentFilenameTooltipProperty).value<QString>();
}

DocumentOpenClickHandler::DocumentOpenClickHandler(
	not_null<DocumentData*> document,
	Fn<void(FullMsgId)> &&callback,
	FullMsgId context)
: DocumentClickHandler(document, context)
, _handler(std::move(callback)) {
	Expects(_handler != nullptr);
}

void DocumentOpenClickHandler::onClickImpl() const {
	_handler(context());
}

static void ShowDownloadBatchDone(int downloaded, int duplicates) {
	if (downloaded <= 0 && duplicates <= 0) {
		return;
	}
	if (downloaded > 0 && duplicates > 0) {
		const auto downloadedText = tr::lng_tm_dl_done(tr::now, lt_count, downloaded);
		const auto duplicatesText = tr::lng_tm_dl_duplicates_skipped(tr::now, lt_count, duplicates);
		Ui::Toast::Show(downloadedText + u", "_q + duplicatesText);
	} else if (downloaded > 0) {
		Ui::Toast::Show(tr::lng_tm_dl_done(tr::now, lt_count, downloaded));
	} else {
		Ui::Toast::Show(tr::lng_tm_dl_duplicates_skipped(tr::now, lt_count, duplicates));
	}
}

std::shared_ptr<DownloadBatch> MakeDownloadBatch(int total) {
	auto batch = std::make_shared<DownloadBatch>();
	batch->total = total;
	batch->id = base::RandomValue<uint64>();
	if (!batch->id) {
		batch->id = 1;
	}
	batch->startedAt = base::unixtime::now();
	batch->onDone = [weak = std::weak_ptr<DownloadBatch>(batch)](
			int downloaded,
			int duplicates) {
		ShowDownloadBatchDone(downloaded, duplicates);
		if (const auto strong = weak.lock()) {
			if (strong->sessionId && strong->id) {
				Core::App().downloadManager().ensureDedupDb().clearDlTmpRun(
					strong->sessionId,
					strong->id);
			}
			if (downloaded > 0 || duplicates > 0) {
				Core::App().downloadManager().holdFinishedDlBatch(strong);
			}
			Core::App().downloadManager().noteDlBatchFinished(strong);
		}
	};
	Core::App().downloadManager().addBatch(batch);
	batch->onChange = [] {
		Core::App().downloadManager().pokeDownloadBar();
	};
	return batch;
}

bool IsDocumentFileComplete(not_null<DocumentData*> document) {
	auto path = document->filepath(true);
	if (path.isEmpty()) {
		path = document->downloadTargetPath();
	}
	return !path.isEmpty()
		&& document->size > 0
		&& QFileInfo(path).size() >= document->size;
}

void TrackSaveDownload(
		FullMsgId itemId,
		not_null<DocumentData*> document,
		uint64 batchId) {
	if (document->loading() && !document->loadingFilePath().isEmpty()) {
		if (const auto item = document->owner().message(itemId)) {
			Core::App().downloadManager().addLoading({
				.item = item,
				.document = document,
			}, false, batchId);
			return;
		}
	}
	if (!document->loading()) {
		return;
	}
	auto lifetime = std::make_shared<rpl::lifetime>();
	document->session().data().documentLoadProgress(
	) | rpl::filter([=](not_null<DocumentData*> doc) {
		return (doc == document);
	}) | rpl::on_next([=](not_null<DocumentData*> doc) {
		if (doc->loading()) {
			if (!doc->loadingFilePath().isEmpty()) {
				if (const auto item = document->owner().message(itemId)) {
					Core::App().downloadManager().addLoading({
						.item = item,
						.document = document,
					}, false, batchId);
					lifetime->destroy();
				}
			}
			return;
		}
		lifetime->destroy();
	}, *lifetime);
}

void DocumentSaveClickHandler::Save(
		Data::FileOrigin origin,
		not_null<DocumentData*> data,
		Mode mode,
		Fn<void()> started,
		PeerData *peer,
		const QString &topicName,
		std::shared_ptr<DownloadBatch> batch) {
	if (data->isNull()) {
		if (batch) {
			batch->addFailed();
		}
		return;
	}

	const auto toCache = (mode == Mode::ToCacheOrFile && data->saveToCache());
	if (data->forbidsFileSave() && !(toCache && data->isVideoMessage())) {
		return;
	}
	if (toCache) {
		data->save(origin, QString());
		if (batch) {
			batch->addDownloaded();
		}		return;
	}
	if (!batch) {
		batch = MakeDownloadBatch(1);
	}
	if (batch->displayName.isEmpty()) {
		batch->displayName = data->filename();
	}
	if (!batch->sessionId) {
		batch->sessionId = data->session().uniqueId();
	}
	auto originMessage = FullMsgId();
	auto hasOriginMessage = false;
	if (const auto message = std::get_if<Data::FileOriginMessage>(
			&origin.data)) {
		originMessage = *message;
		hasOriginMessage = true;
	}
	const auto saveStarted
		= Core::App().downloadManager().computeNextStartDate();
	const auto retouch = [=] {
		if (!hasOriginMessage) {
			return;
		}
		if (const auto item = data->owner().message(originMessage)) {
			auto &manager = Core::App().downloadManager();
			manager.noteUntrackedSave(
				item,
				data,
				data->filepath(true),
				saveStarted,
				0);
		}
	};
	const auto batchId = (batch->total > 1) ? batch->id : 0;
	InvokeQueued(qApp, crl::guard(&data->session(), [=] {
		// If we call file dialog synchronously, it will stop
		// background thread timers from working which would
		// stop audio playback in voice chats / live streams.
		if (mode != Mode::ToNewFile && data->saveFromDataSilent()) {
			if (started) {
				started();
			}
			if (batch) {
				batch->displayName = data->filename();
				batch->addDownloaded();
			}
			retouch();
			return;
		}
		const auto filepath = data->filepath(true);
		const auto fileinfo = QFileInfo(filepath);
		const auto filedir = filepath.isEmpty()
			? QDir()
			: fileinfo.dir();
		const auto filename = filepath.isEmpty()
			? QString()
			: fileinfo.fileName();
		const auto weak = base::make_weak(&data->session());
		const auto savename = DocumentFileNameForSave(
			data,
			(mode == Mode::ToNewFile),
			filename,
			filedir,
			peer,
			topicName);
		if (savename.isEmpty()) {
			if (batch) {
				batch->addFailed();
			}
			return;
		}
		if (!weak) {
			return;
		}
	const auto proceed = [=] {
		if (batch && batch->displayName.isEmpty() && !savename.isEmpty()) {
			batch->displayName = QFileInfo(savename).fileName();
		}
		// Force the plain file loader: saves to disk must resume reliably
			// after a pause. The streaming-reader downloader is only required
			// for feeding in-progress playback, which uses its own loaders.
			data->save(origin, savename, LoadFromCloudOrLocal, false, true);
			if (started) {
				started();
			}
			auto lifetime = std::make_shared<rpl::lifetime>();
			data->session().data().documentLoadProgress(
			) | rpl::filter([=](not_null<DocumentData*> doc) {
				return (doc == data);
			}
			) | rpl::on_next([=](not_null<DocumentData*> doc) {
				if (doc->loading()) {
					return;
				}
				if (doc->downloadPaused()
					&& !IsDocumentFileComplete(doc)) {
					return;
				}
				auto path = doc->filepath(true);
				if (path.isEmpty()) {
					path = doc->downloadTargetPath();
				}
				if (!path.isEmpty()) {
					if (batch) {
						batch->displayName = QFileInfo(savename).fileName();
						batch->addDownloaded();
					}
					if (batchId) {
						Core::App().downloadManager().commitDlTmpFile(
							data->session().uniqueId(),
							batchId,
							doc->id,
							path);
					}
				} else if (batch && !batch->paused) {
					batch->addFailed();
				}
				lifetime->destroy();
			}, *lifetime);
		};
		Core::App().downloadManager().checkDuplicate(
			&data->session(),
			data,
			[=](bool skip) {
				if (skip) {
					if (batch) {
						if (batch->displayName.isEmpty()
							&& !savename.isEmpty()) {
							batch->displayName = QFileInfo(
								savename).fileName();
						}
						batch->addDuplicate();
					} else {
						Core::App().downloadManager().reportDuplicateSkipped(
							Data::DedupDb::Table::Downloads);
					}
					retouch();
					return;
				}
				proceed();
			},
			batchId);
	}));
}

void DocumentSaveClickHandler::SaveAndTrack(
		FullMsgId itemId,
		not_null<DocumentData*> document,
		Mode mode,
		Fn<void()> started,
		std::shared_ptr<DownloadBatch> batch) {
	const auto item = document->owner().message(itemId);
	const auto peer = item ? item->history()->peer.get() : nullptr;
	auto topicName = QString();
	if (item && peer && peer->isForum()) {
		const auto rootId = item->topicRootId();
		if (rootId != Data::ForumTopic::kGeneralId) {
			const auto topic = peer->forumTopicFor(rootId);
			if (topic) {
				topicName = topic->title();
			}
		}
	}
	const auto saveStarted
		= Core::App().downloadManager().computeNextStartDate();
	Save(itemId ? itemId : Data::FileOrigin(), document, mode, [=] {
		const auto watchFinish = [=] {
			auto lifetime = std::make_shared<rpl::lifetime>();
			document->session().data().documentLoadProgress(
			) | rpl::filter([=](not_null<DocumentData*> doc) {
				return (doc == document);
			}
			) | rpl::on_next([=](not_null<DocumentData*> doc) {
				if (doc->loading()) {
					return;
				}
				if (doc->downloadPaused()
					&& !IsDocumentFileComplete(doc)) {
					return;
				}
				auto path = doc->filepath(true);
				if (path.isEmpty()) {
					path = doc->downloadTargetPath();
				}
				if (!path.isEmpty()) {
					if (const auto item = document->owner().message(itemId)) {
						auto &manager = Core::App().downloadManager();
						manager.noteUntrackedSave(
							item,
							document,
							path,
							saveStarted,
							(batch && batch->total > 1) ? batch->id : 0);
					}
				}
				lifetime->destroy();
			}, *lifetime);
		};
		if (document->loading() && !document->loadingFilePath().isEmpty()) {
			if (const auto item = document->owner().message(itemId)) {
				Core::App().downloadManager().addLoading({
					.item = item,
					.document = document,
				}, false, (batch && batch->total > 1) ? batch->id : 0);
			}
			watchFinish();
		} else if (document->loading()) {
			TrackSaveDownload(
				itemId,
				document,
				(batch && batch->total > 1) ? batch->id : 0);
			watchFinish();
		} else if (!document->filepath(true).isEmpty()) {
			if (const auto item = document->owner().message(itemId)) {
				auto &manager = Core::App().downloadManager();
				manager.noteUntrackedSave(
					item,
					document,
					document->filepath(true),
					saveStarted,
					(batch && batch->total > 1) ? batch->id : 0);
			}
			if (batch) {
				if (batch->displayName.isEmpty()) {
					batch->displayName = QFileInfo(
						document->filepath(true)).fileName();
				}
				batch->addDownloaded();
			}
		} else if (batch) {
			batch->addFailed();
		}
		if (started) {
			started();
		}
	}, peer, topicName, batch);
}

void DocumentSaveClickHandler::onClickImpl() const {
	SaveAndTrack(context(), document());
}

void DocumentBotDownloadClickHandler::onClickImpl() const {
	const auto item = document()->owner().message(context());
	if (!item) {
		return;
	}
	auto &session = item->history()->session();
	auto &manager = Core::App().downloadManager();
	if (const auto state = manager.loadingExternalState(document());
		state && !state->done) {
		manager.cancelWithConfirmationByDocument(document());
		return;
	}
	BotUse::DownloadOrFallback(
		&session,
		context(),
		File::DefaultDownloadPath(&session));
}

DocumentCancelClickHandler::DocumentCancelClickHandler(
	not_null<DocumentData*> document,
	Fn<void(FullMsgId)> &&callback,
	FullMsgId context)
: DocumentClickHandler(document, context)
, _handler(std::move(callback)) {
}

void DocumentCancelClickHandler::onClickImpl() const {
	const auto data = document();
	if (data->isNull()) {
		return;
	}
	if (const auto item = data->owner().message(context())) {
		if (EnhancedForward::isEnhancedForwardItem(
				&item->history()->session(),
				item)) {
			const auto weak = base::make_weak(&item->history()->session());
			const auto id = item->fullId();
			auto box = Box([=](not_null<Ui::GenericBox*> box) {
				box->addRow(object_ptr<Ui::FlatLabel>(
					box.get(),
					tr::lng_tm_fw_cancel_confirm(tr::now),
					st::boxLabel));
				box->setStyle(st::defaultBox);
				box->addButton(tr::lng_box_yes(), [=] {
					box->closeBox();
					if (const auto strong = weak.get()) {
						if (const auto live = strong->data().message(id)) {
							EnhancedForward::cancelItemByMessage(strong, live);
						}
					}
				}, st::attentionBoxButton);
				box->addButton(tr::lng_box_no(), [=] {
					box->closeBox();
				});
			});
			if (const auto window = Core::App().windowFor(
					not_null(&item->history()->session().account()))) {
				window->show(std::move(box));
			}
			return;
		}
	}
	if (data->uploading()) {
		if (_handler) {
			_handler(context());
		} else if (const auto item = data->owner().message(context())) {
			// Ask before cancelling an in-progress upload, the same way the
			// download branch below and the transfer manager context menu do,
			// so an accidental tap on the X doesn't silently drop it.
			const auto &session = item->history()->session();
			const auto window = Core::App().windowFor(
				not_null(&session.account()));
			if (!window) {
				session.uploader().cancel(item->fullId());
				return;
			}
			const auto weak = base::make_weak(&session);
			const auto id = item->fullId();
			auto box = Box([=](not_null<Ui::GenericBox*> box) {
				box->addRow(object_ptr<Ui::FlatLabel>(
					box.get(),
					tr::lng_tm_ul_cancel_confirm(tr::now),
					st::boxLabel));
				box->setStyle(st::defaultBox);
				box->addButton(tr::lng_box_yes(), [=] {
					box->closeBox();
					if (const auto strong = weak.get()) {
						strong->uploader().cancel(id);
					}
				}, st::attentionBoxButton);
				box->addButton(tr::lng_box_no(), [=] {
					box->closeBox();
				});
			});
			window->show(std::move(box));
		} else {
			data->owner().session().uploader().cancel(context());
		}
	} else if (const auto item = data->owner().message(context())) {
		// Ask before cancelling an in-progress download, so an accidental
		// tap on the X (the progress circle in the chat bubble) doesn't
		// silently drop it.
		if (!Core::App().downloadManager().cancelExternalWithConfirmation(data)) {
			Core::App().downloadManager().cancelWithConfirmation(item);
		}
	} else {
		data->cancel();
	}
}

void DocumentOpenWithClickHandler::Open(
		Data::FileOrigin origin,
		not_null<DocumentData*> data) {
	if (data->isNull()) {
		return;
	}

	data->saveFromDataSilent();
	const auto path = data->filepath(true);
	if (!path.isEmpty()) {
		const auto session = &data->session();
		const auto itemId = v::is<FullMsgId>(origin.data)
			? v::get<FullMsgId>(origin.data)
			: FullMsgId();
		File::OpenWith(path, crl::guard(session, [=] {
			Data::LaunchWithWarning(path, session->data().message(itemId));
		}));
	} else {
		DocumentSaveClickHandler::Save(
			origin,
			data,
			DocumentSaveClickHandler::Mode::ToFile);
	}
}

void DocumentOpenWithClickHandler::onClickImpl() const {
	Open(context(), document());
}

PhotoClickHandler::PhotoClickHandler(
	not_null<PhotoData*> photo,
	FullMsgId context,
	PeerData *peer)
: FileClickHandler(context)
, _photo(photo)
, _peer(peer) {
	setProperty(
		kPhotoLinkMediaProperty,
		reinterpret_cast<qulonglong>(_photo.get()));
}

not_null<PhotoData*> PhotoClickHandler::photo() const {
	return _photo;
}

PeerData *PhotoClickHandler::peer() const {
	return _peer;
}

PhotoOpenClickHandler::PhotoOpenClickHandler(
	not_null<PhotoData*> photo,
	Fn<void(FullMsgId)> &&callback,
	FullMsgId context)
: PhotoClickHandler(photo, context)
, _handler(std::move(callback)) {
	Expects(_handler != nullptr);
}

void PhotoOpenClickHandler::onClickImpl() const {
	_handler(context());
}

void PhotoSaveClickHandler::onClickImpl() const {
	const auto data = photo();
	if (data->isNull()) {
		return;
	} else {
		data->clearFailed(Data::PhotoSize::Large);
		data->load(context());
	}
}

PhotoCancelClickHandler::PhotoCancelClickHandler(
	not_null<PhotoData*> photo,
	Fn<void(FullMsgId)> &&callback,
	FullMsgId context)
: PhotoClickHandler(photo, context)
, _handler(std::move(callback)) {
}

void PhotoCancelClickHandler::onClickImpl() const {
	const auto data = photo();
	if (data->isNull()) {
		return;
	} else if (data->uploading() && _handler) {
		_handler(context());
	} else {
		data->cancel();
	}
}
