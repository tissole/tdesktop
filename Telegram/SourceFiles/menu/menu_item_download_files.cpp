/*
This file is part of Telegram Desktop,
the official desktop application for the Telegram messaging service.

For license and copyright information please follow this link:
https://github.com/telegramdesktop/tdesktop/blob/master/LEGAL
*/
#include "menu/menu_item_download_files.h"

#include "base/flat_set.h"
#include "base/unixtime.h"
#include "core/application.h"
#include "core/core_settings.h"
#include "core/file_utilities.h"
#include "data/data_document.h"
#include "data/data_document_media.h"
#include "data/data_download_manager.h"
#include "data/data_file_click_handler.h"
#include "data/data_file_hash.h"
#include "data/data_photo.h"
#include "data/data_photo_media.h"
#include "data/data_session.h"
#include "data/data_forum_topic.h"
#include "bot_use/bot_use_manager.h"
#include "bot_use/bot_use_sending.h"
#include "data/data_peer.h"
#include "history/history.h"
#include "history/history_inner_widget.h"
#include "history/history_item.h"
#include "history/view/history_view_list_widget.h" // HistoryView::SelectedItem.
#include "lang/lang_keys.h"
#include "main/main_domain.h"
#include "logs.h"
#include "main/main_session.h"
#include "mainwindow.h"
#include "rpl/rpl.h"
#include "settings.h"
#include "storage/storage_account.h"
#include "ui/text/text_utilities.h"
#include "ui/toast/toast.h"
#include "ui/widgets/popup_menu.h"
#include "window/window_session_controller.h"
#include "window/window_controller.h"
#include "styles/style_chat_helpers.h"
#include "styles/style_menu_icons.h"
#include "styles/style_widgets.h"

#include <QtCore/QFile>
#include <QtCore/QFileInfo>

namespace Menu {
namespace {

using Documents = std::vector<std::pair<not_null<DocumentData*>, FullMsgId>>;
using Photos = std::vector<std::pair<not_null<PhotoData*>, FullMsgId>>;

[[nodiscard]] bool Collected(
		HistoryItem *item,
		Documents &documents,
		Photos &photos) {
	if (!item) {
		return false;
	} else if (item->forbidsSaving()) {
		return true;
	} else if (const auto media = item->media()) {
		if (const auto photo = media->photo()) {
			photos.emplace_back(photo, item->fullId());
			return true;
		} else if (const auto document = media->document()) {
			documents.emplace_back(document, item->fullId());
			return true;
		}
	}
	return false;
}

void AddAction(
		not_null<Ui::PopupMenu*> menu,
		not_null<Window::SessionController*> controller,
		Documents &&documents,
		Photos &&photos,
		Fn<void()> callback) {
	const auto singleDownload = (documents.size() + photos.size() == 1);
	const auto text = singleDownload
		? tr::lng_media_download(tr::now)
		: documents.empty()
			? tr::lng_context_save_images_selected(tr::now)
			: tr::lng_context_save_documents_selected(tr::now);
	const auto icon = documents.empty()
		? &st::menuIconSaveImage
		: &st::menuIconDownload;
	const auto shouldShowToast = documents.empty();

	const auto weak = base::make_weak(controller);
	const auto saveImages = [=](const QString &folderPath) {
		const auto controller = weak.get();
		if (!controller) {
			return;
		}
		const auto session = &controller->session();
		const auto downloadPath = folderPath.isEmpty()
			? Core::App().settings().downloadPath()
			: folderPath;
		const auto path = downloadPath.isEmpty()
			? File::DefaultDownloadPath(session)
			: (downloadPath == FileDialog::Tmp())
			? session->local().tempDirectory()
			: downloadPath;
		if (path.isEmpty()) {
			return;
		}
		auto basePath = path;
		if (!basePath.endsWith('/')) {
			basePath += '/';
		}
		QDir().mkpath(basePath);

		const auto showToast = !shouldShowToast
			? Fn<void(const QString &)>(nullptr)
			: [=](const QString &lastPath) {
				const auto filter = [lastPath](const auto ...) {
					File::ShowInFolder(lastPath);
					return false;
				};
				controller->showToast({
					.text = (photos.size() > 1
							? tr::lng_mediaview_saved_images_to
							: tr::lng_mediaview_saved_to)(
						tr::now,
						lt_downloads,
						tr::link(
							tr::lng_mediaview_downloads(tr::now),
							"internal:show_saved_message"),
						tr::marked),
					.filter = filter,
					.iconLottie = u"toast/save_to_gallery"_q,
					.iconLottieSize = st::toastLottieIconSize,
					.st = &st::defaultToast,
				});
			};

		auto views = std::vector<std::shared_ptr<Data::PhotoMedia>>();
		auto dates = std::vector<TimeId>();
		for (const auto &[photo, fullId] : photos) {
			if (const auto view = photo->createMediaView()) {
				view->wanted(Data::PhotoSize::Large, fullId);
				views.push_back(view);
				const auto photoDate = photo->date();
				const auto item = session->data().message(fullId);
				dates.push_back(photoDate
					? photoDate
					: (item ? item->date() : TimeId(0)));
			}
		}

		const auto finalCheck = [=] {
			for (const auto &[photo, _] : photos) {
				if (photo->loading()) {
					return false;
				}
			}
			return true;
		};

		const auto photoPeers = [&] {
			auto result = std::vector<PeerData*>();
			result.reserve(photos.size());
			for (const auto &[photo, fullId] : photos) {
				const auto item = session->data().message(fullId);
				result.push_back(item ? item->history()->peer.get() : nullptr);
			}
			return result;
		}();
		const auto photoTopicNames = [&] {
			auto result = std::vector<QString>(photos.size());
			for (auto i = 0; i < photos.size(); i++) {
				const auto &fullId = photos[i].second;
				const auto item = session->data().message(fullId);
				if (!item) continue;
				const auto peer = item->history()->peer.get();
				if (!peer->isForum()) continue;
				const auto rootId = item->topicRootId();
				if (rootId == Data::ForumTopic::kGeneralId) continue;
				const auto topic = peer->forumTopicFor(rootId);
				if (topic) {
					result[i] = topic->title();
				}
			}
			return result;
		}();
		const auto saveToFiles = [=] {
			const auto batch = (views.size() > 1)
				? MakeDownloadBatch(int(views.size()))
				: nullptr;
			const auto batchId = batch ? batch->id : 0;
			if (batch) {
				batch->sessionId = session->uniqueId();
				batch->destDir = basePath;
				if (const auto item = session->data().message(
						photos.front().second)) {
					if (const auto peer = item->history()->peer.get()) {
						batch->srcName = peer->name();
					}
				}
				batch->onDone = [=](int, int) {
					Core::App().downloadManager().ensureDedupDb(
						).clearDlTmpRun(session->uniqueId(), batchId);
					Core::App().downloadManager().holdFinishedDlBatch(batch);
					Core::App().downloadManager().noteDlBatchFinished(batch);
				};
			}
			auto &manager = Core::App().downloadManager();
			const auto sessionId = session->uniqueId();
			const auto dedupOff = !GetEnhancedBool(
				"prevent_download_duplicates");
			const auto fullPath = [&](int i) {
				auto dir = basePath;
				if (folderPath.isEmpty()) {
					const auto peer = (i < int(photoPeers.size()))
						? photoPeers[i]
						: nullptr;
					const auto subfolder = DownloadSubfolderForPhoto(
						peer,
						(i < int(photoTopicNames.size()))
							? photoTopicNames[i]
							: QString());
					if (!subfolder.isEmpty()) {
						dir += subfolder + '/';
						QDir().mkpath(dir);
					}
				}
				return filedialogDefaultName(
					u"photo_"_q + QString::number(i + 1),
					u".jpg"_q,
					dir);
			};
			auto lastPath = QString();
			auto skippedCount = 0;
			for (auto i = 0; i < views.size(); i++) {
				const auto &photo = photos[i].first;
				if (batch
					&& !dedupOff
					&& manager.ensureDedupDb().containsDocId(
						Data::DedupDb::Table::Downloads,
						uint64(photo->id),
						true)) {
					batch->displayName = QFileInfo(fullPath(i)).fileName();
					batch->addDuplicate();
					skippedCount++;
					continue;
				}
				auto hash = QByteArray();
				if (!dedupOff) {
					if (const auto video = views[i]->videoContent(Data::PhotoSize::Large);
						!video.isEmpty()) {
						hash = Data::ContentFingerprint(video);
					} else if (const auto image = views[i]->imageBytes(Data::PhotoSize::Large);
						!image.isEmpty()) {
						hash = Data::ContentFingerprint(image);
					}
					if (!hash.isEmpty()
						&& manager.ensureDedupDb().containsHash(
							Data::DedupDb::Table::Downloads,
							hash)) {
						if (batch) {
							batch->displayName = QFileInfo(fullPath(i)).fileName();
							batch->addDuplicate();
						}
						skippedCount++;
						continue;
					}
				}
				if (batch
					&& dedupOff
					&& manager.ensureDedupDb().containsDlTmpDocId(
						sessionId,
						batchId,
						photo->id,
						true)) {
					batch->displayName = QFileInfo(fullPath(i)).fileName();
					batch->addDuplicate();
					skippedCount++;
					continue;
				}
				lastPath = fullPath(i);
				views[i]->saveToFile(lastPath);
				const auto fullId = photos[i].second;
				const auto item = session->data().message(fullId);
				if (item) {
					manager.addLoaded({
						.item = item,
						.photo = photo,
					}, lastPath, manager.computeNextStartDate(), batchId);
				}
				if (dates[i] > 0) {
					auto f = QFile(lastPath);
					if (f.open(QIODevice::ReadWrite)) {
						const auto when = base::unixtime::parse(dates[i]);
						f.setFileTime(
							when,
							QFileDevice::FileModificationTime);
						f.setFileTime(
							when,
							QFileDevice::FileAccessTime);
					}
				}
				if (!QFile::exists(lastPath)) {
					skippedCount++;
					if (batch) {
						batch->displayName = QFileInfo(lastPath).fileName();
						batch->addDuplicate();
					}
				} else if (batch) {
					batch->displayName = QFileInfo(lastPath).fileName();
					manager.ensureDedupDb().insert(
						Data::DedupDb::Table::Downloads, {
							.hash = hash,
							.documentId = uint64(photo->id),
							.isPhoto = true,
							.status = u"f"_q,
						});
					batch->addDownloaded();
				}
			}
			if (showToast) {
				if (skippedCount > 0) {
					controller->showToast(
						tr::lng_tm_dl_duplicates_skipped(
							tr::now,
							lt_count,
							skippedCount));
				} else {
					showToast(lastPath);
				}
			}
		};

		if (finalCheck()) {
			saveToFiles();
		} else {
			auto lifetime = std::make_shared<rpl::lifetime>();
			session->downloaderTaskFinished(
			) | rpl::on_next([=]() mutable {
				if (finalCheck()) {
					saveToFiles();
					base::take(lifetime)->destroy();
				}
			}, *lifetime);
		}
	};
	const auto saveDocuments = [=](const QString &folderPath) {
		const auto batch = documents.empty()
			? nullptr
			: MakeDownloadBatch(int(documents.size()));
		if (batch && !documents.empty()
			&& batch->displayName.isEmpty()) {
			batch->displayName = documents.front().first->filename();
		}
		if (batch && batch->total > 1) {
			auto &session = documents.front().first->session();
			batch->sessionId = session.uniqueId();
			const auto downloadPath = Core::App().settings().downloadPath();
			batch->destDir = folderPath.isEmpty()
				? (downloadPath.isEmpty()
					? File::DefaultDownloadPath(&session)
					: downloadPath)
				: folderPath;
			if (const auto item = session.data().message(
					documents.front().second)) {
				if (const auto peer = item->history()->peer.get()) {
					batch->srcName = peer->name();
				}
			}
		}
		const auto batchId = (batch && batch->total > 1) ? batch->id : 0;
		const auto nameKey = [](const QString &path) {
			return QFileInfo(path).fileName().normalized(
				QString::NormalizationForm_C).toCaseFolded();
		};
		const auto directory = QDir(folderPath);
		auto usedNames = base::flat_set<QString>();
		auto savedDocuments = base::flat_set<not_null<DocumentData*>>();
		for (const auto &[document, origin] : documents) {
			if (!savedDocuments.emplace(document).second) {
				batch->addDuplicate();
				continue;
			}
			if (folderPath.isEmpty()) {
				DocumentSaveClickHandler::SaveAndTrack(origin, document, DocumentSaveClickHandler::Mode::ToCacheOrFile, nullptr, batch);
				continue;
			}
			if (batch) {
				batch->sessionId = document->session().uniqueId();
			}
			auto path = DocumentFileNameForSave(
				document,
				false,
				QString(),
				directory);
			if (path.isEmpty()) {
				batch->addFailed();
				continue;
			}
			if (usedNames.contains(nameKey(path))) {
				const auto info = QFileInfo(path);
				const auto suffix = info.suffix();
				const auto extension = suffix.isEmpty()
					? QString()
					: ('.' + suffix);
				const auto prefix = path.chopped(extension.size());
				for (auto i = 2;; ++i) {
					path = prefix + u" (%1)"_q.arg(i) + extension;
					if (!usedNames.contains(nameKey(path))
						&& !QFileInfo::exists(path)) {
						break;
					}
				}
			}
			usedNames.emplace(nameKey(path));
			auto &manager = Core::App().downloadManager();
			manager.checkDuplicate(
				&document->session(),
				document,
				[=](bool skip) {
					if (skip) {
						batch->displayName = document->filename();
						batch->addDuplicate();
						return;
					}
					if (batchId
						&& Core::App().downloadManager().ensureDedupDb().containsDlTmpDocId(
							document->session().uniqueId(),
							batchId,
							document->id,
							false)) {
						batch->displayName = QFileInfo(path).fileName();
						batch->addDuplicate();
						return;
					}
					document->save(
						origin,
						path,
						LoadFromCloudOrLocal,
						false,
						true);
					auto &manager = Core::App().downloadManager();
					const auto saveStarted = manager.computeNextStartDate();
					TrackSaveDownload(
						origin,
						document,
						batchId);
					auto lifetime = std::make_shared<rpl::lifetime>();
					document->session().data().documentLoadProgress(
					) | rpl::filter([=](not_null<DocumentData*> doc) {
						return (doc == document);
					}) | rpl::on_next([=](not_null<DocumentData*> doc) {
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
								batch->displayName = QFileInfo(path).fileName();
							}
							if (const auto item = doc->owner().message(origin)) {
								Core::App().downloadManager().noteUntrackedSave(
									item,
									doc,
									path,
									saveStarted,
									batchId);
							}
							batch->addDownloaded();
							if (batchId) {
								Core::App().downloadManager().commitDlTmpFile(
									document->session().uniqueId(),
									batchId,
									doc->id,
									path);
							}
						} else if (!batch->paused) {
							batch->addFailed();
						}
						lifetime->destroy();
					}, *lifetime);
				},
				batchId);
		}
	};

	menu->addAction(text, [=] {
		const auto save = [=](const QString &folderPath) {
			saveImages(folderPath);
			saveDocuments(folderPath);
			callback();
		};
		const auto controller = weak.get();
		if (!controller) {
			return;
		}
		if (Core::App().settings().askDownloadPath()) {
			const auto initialPath = [] {
				const auto path = Core::App().settings().downloadPath();
				if (!path.isEmpty() && path != FileDialog::Tmp()) {
					return path.left(path.size()
						- (path.endsWith('/') ? 1 : 0));
				}
				return QString();
			}();
			const auto handleFolder = [=](const QString &result) {
				if (!result.isEmpty()) {
					const auto folderPath = result.endsWith('/')
						? result
						: (result + '/');
					save(folderPath);
				}
			};
			FileDialog::GetFolder(
				controller->window().widget().get(),
				tr::lng_download_path_choose(tr::now),
				initialPath,
				handleFolder);
		} else {
			save(QString());
		}
	}, icon);

	if (controller->session().domain().botUse().hasUsableBot()) {
		auto origins = std::vector<FullMsgId>();
		for (const auto &[document, origin] : documents) {
			origins.push_back(origin);
		}
		for (const auto &[photo, origin] : photos) {
			origins.push_back(origin);
		}
		const auto startBotDownloads = [weak, origins, callback](
				const QString &folder) {
			const auto controller = weak.get();
			if (!controller) {
				return;
			}
			const auto batch = (origins.size() > 1)
				? MakeDownloadBatch(int(origins.size()))
				: std::shared_ptr<DownloadBatch>();
			if (batch) {
				batch->sessionId = controller->session().uniqueId();
				batch->destDir = folder.isEmpty()
					? File::DefaultDownloadPath(&controller->session())
					: folder;
				if (const auto item = controller->session().data().message(
						origins.front())) {
					batch->srcName = item->history()->peer->name();
				}
			}
			for (const auto &origin : origins) {
				BotUse::DownloadOrFallback(
					&controller->session(),
					origin,
					folder,
					batch ? batch->id : 0,
					batch);
			}
			callback();
		};
		if (!documents.empty() || !photos.empty()) {
			menu->addAction(
				tr::lng_bot_use_download_selected_via_bot(tr::now),
				[=] {
					const auto controller = weak.get();
					if (!controller) {
						startBotDownloads(QString());
						return;
					}
					const auto downloadPath = Core::App().settings().downloadPath();
					const auto folder = downloadPath.isEmpty()
						? File::DefaultDownloadPath(&controller->session())
						: downloadPath;
					startBotDownloads(folder);
				},
				icon);
		}
	}
}

} // namespace

void AddDownloadFilesAction(
		not_null<Ui::PopupMenu*> menu,
		not_null<Window::SessionController*> window,
		const std::vector<HistoryView::SelectedItem> &selectedItems,
		not_null<HistoryView::ListWidget*> list) {
	if (selectedItems.empty()) {
		return;
	}
	auto docs = Documents();
	auto photos = Photos();
	for (const auto &selectedItem : selectedItems) {
		const auto &id = selectedItem.msgId;
		const auto item = window->session().data().message(id);

		if (!Collected(item, docs, photos)) {
			return;
		}
	}
	if (docs.empty() && photos.empty()) {
		return;
	}
	const auto done = [weak = base::make_weak(list)] {
		if (const auto strong = weak.get()) {
			strong->cancelSelection();
		}
	};
	AddAction(menu, window, std::move(docs), std::move(photos), done);
}

void AddDownloadFilesAction(
		not_null<Ui::PopupMenu*> menu,
		not_null<Window::SessionController*> window,
		const std::vector<not_null<HistoryItem*>> &items,
		not_null<HistoryInner*> list) {
	if (items.empty()) {
		return;
	}
	auto docs = Documents();
	auto photos = Photos();
	for (const auto &item : items) {
		if (!Collected(item, docs, photos)) {
			return;
		}
	}
	if (docs.empty() && photos.empty()) {
		return;
	}
	const auto done = [weak = base::make_weak(list)] {
		if (const auto strong = weak.get()) {
			strong->clearSelected();
		}
	};
	AddAction(menu, window, std::move(docs), std::move(photos), done);
}

void AddDownloadFilesAction(
	not_null<Ui::PopupMenu*> menu,
	not_null<Window::SessionController*> window,
	const std::vector<not_null<HistoryItem*>> &items,
	std::function<void()> done) {
	if (items.empty()) {
		return;
	}
	auto docs = Documents();
	auto photos = Photos();
	for (const auto &item : items) {
		if (!Collected(item, docs, photos)) {
			return;
		}
	}
	if (docs.empty() && photos.empty()) {
		return;
	}
	AddAction(menu, window, std::move(docs), std::move(photos),
		[done = std::move(done)] {
			if (done) {
				done();
			}
		});
}

} // namespace Menu
