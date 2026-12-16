/*
This file is part of Telegram Desktop,
the official desktop application for the Telegram messaging service.

For license and copyright information please follow this link:
https://github.com/telegramdesktop/tdesktop/blob/master/LEGAL
*/
#pragma once

#include "ui/effects/radial_animation_paused.h"
#include "ui/effects/radial_animation.h"
#include "ui/text/text.h"
#include "ui/widgets/shadow.h"
#include "ui/wrap/slide_wrap.h"

class QPainter;

namespace Ui {

class RippleButton;

struct DownloadBarProgress {
	int64 ready = 0;
	int64 total = 0;
	int64 uploadReady = 0;
	int64 uploadTotal = 0;
	int64 efReady = 0;
	int64 efTotal = 0;
	int nfDone = 0;
	int nfTotal = 0;
	int nfSkipped = 0;
	int nfFloodSeconds = 0;
};

struct DownloadBarContent {
	TextWithEntities singleName;
	QImage singleThumbnail;
	bool keepVisible = false;
	int count = 0;
	int done = 0;
	int dlTotal = 0;
	int dlSkipped = 0;
	int uploadCount = 0;
	int uploadDone = 0;
	int ulTotal = 0;
	int ulSkipped = 0;
	TextWithEntities singleUploadName;
	int efCount = 0;
	int efDone = 0;
	int efSkipped = 0;
	qint64 efSkippedBytes = 0;
	QString nfLastName;
	int nfCount = 0;
	int nfDone = 0;
	int nfFloodSeconds = 0;
	int64 uploadReady = 0;
	int64 uploadTotal = 0;
	int64 uploadSingleReady = 0;
	int64 uploadSingleTotal = 0;
	bool uploadPaused = false;
	bool downloadPaused = false;
};

class DownloadBar final {
public:
	DownloadBar(
		not_null<QWidget*> parent,
		rpl::producer<DownloadBarProgress> progress);
	~DownloadBar();

	void show(DownloadBarContent &&content);

	[[nodiscard]] bool isHidden() const;
	[[nodiscard]] int height() const;
	[[nodiscard]] rpl::producer<int> heightValue() const;
	[[nodiscard]] rpl::producer<bool> shownValue() const;
	void setGeometry(int left, int top, int width, int height);

	[[nodiscard]] rpl::producer<> clicks() const;

	[[nodiscard]] rpl::lifetime &lifetime();

private:
	void paint(QPainter &p, QRect clip);
	void refreshIcon();
	void refreshThumbnail();
	void refreshInfo(const DownloadBarProgress &progress);
	void radialAnimationCallback(crl::time now);
	[[nodiscard]] float64 computeProgress() const;

	SlideWrap<RippleButton> _button;
	PlainShadow _shadow;
	DownloadBarContent _content;
	rpl::variable<DownloadBarProgress> _progress;
	Ui::Animations::Simple _finishedAnimation;
	bool _finished = false;
	QImage _documentIconLarge;
	QImage _documentIcon;
	QImage _documentIconDone;
	qint64 _thumbnailCacheKey = 0;
	QImage _thumbnailLarge;
	QImage _thumbnail;
	QImage _thumbnailDone;
	Text::String _title;
	Text::String _info;
	PausableRadialAnimation _radial;
	int64 _lastUploadSize = 0;

};

} // namespace Ui
