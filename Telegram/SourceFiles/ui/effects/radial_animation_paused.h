// This file is part of Telegram Desktop,
// the official desktop application for the Telegram messaging service.
//
// For license and copyright information please follow this link:
// https://github.com/telegramdesktop/tdesktop/blob/master/LEGAL
//
#pragma once

#include "base/algorithm.h"
#include "ui/effects/radial_animation.h"
#include "ui/arc_angles.h"
#include "ui/painter.h"
#include "styles/style_basic.h"

namespace Ui {

class PausableRadialAnimation {
public:
	template <typename Callback>
	PausableRadialAnimation(Callback &&callback)
	: _arcStart(0, RadialState::kFull)
	, _animation(std::forward<Callback>(callback)) {
	}

	[[nodiscard]] float64 opacity() const {
		return _paused ? 1. : _opacity;
	}
	[[nodiscard]] bool animating() const {
		return _paused || _animation.animating();
	}
	[[nodiscard]] bool paused() const {
		return _paused;
	}

	void start(float64 prg) {
		_firstStart = _lastStart = _lastTime = crl::now();
		const auto safe = std::max(prg, 0.0001) * arc::kAlmostFullLength;
		const auto iprg = int(base::SafeRound(safe));
		const auto strict = prg * arc::kAlmostFullLength;
		const auto iprgstrict = int(base::SafeRound(strict));
		_arcEnd = anim::value(iprgstrict, iprg);
		_drawn = false;
		_drawnLength = 0;
		_animation.start();
	}

	bool update(float64 prg, bool finished, crl::time ms) {
		if (_paused) {
			return false;
		}
		const auto safe = std::max(prg, 0.0001) * arc::kAlmostFullLength;
		const auto iprg = int(base::SafeRound(safe));
		const auto result = (iprg != int(base::SafeRound(_arcEnd.to())))
			|| (_finished != finished);
		if (_finished != finished) {
			_arcEnd.start(iprg);
			_finished = finished;
			_lastStart = _lastTime;
		} else if (result) {
			_arcEnd.start(iprg);
			_lastStart = _lastTime;
		}
		_lastTime = ms;

		const auto dt = float64(ms - _lastStart);
		const auto fulldt = float64(ms - _firstStart);
		const auto opacitydt = _finished
			? (_lastStart - _firstStart)
			: fulldt;
		_opacity = std::min(opacitydt / st::radialDuration, 1.);
		if (anim::Disabled()) {
			_arcEnd.update(1., anim::linear);
			if (finished) {
				stop();
			}
		} else if (!finished) {
			_arcEnd.update(
				1. - (st::radialDuration / (st::radialDuration + dt)),
				anim::linear);
		} else if (dt >= st::radialDuration) {
			_arcEnd.update(1., anim::linear);
			stop();
		} else {
			auto r = dt / st::radialDuration;
			_arcEnd.update(r, anim::linear);
			_opacity *= 1 - r;
		}
		auto fromstart = fulldt / st::radialPeriod;
		_arcStart.update(fromstart - std::floor(fromstart), anim::linear);
		return result;
	}

	void stop() {
		_firstStart = _lastStart = _lastTime = 0;
		_arcEnd = anim::value();
		_paused = false;
		_drawn = false;
		_drawnLength = 0;
		_animation.stop();
	}

	void pause(float64 prg) {
		_paused = true;
		const auto computed = arc::kMinLength + int(base::SafeRound(
			std::max(prg, 0.0001) * arc::kAlmostFullLength));
		const auto length = std::max(_drawnLength, computed);
		_arcEnd = anim::value(length - arc::kMinLength);
		if (!_drawn) {
			_arcStart = anim::value(0, RadialState::kFull);
		}
		_opacity = 1.;
		_animation.stop();
	}

	void resume() {
		if (!_paused) {
			return;
		}
		_paused = false;
		if (!_finished) {
			const auto now = crl::now();
			if (!_firstStart) {
				_firstStart = now - st::radialDuration;
			}
			_lastStart = _lastTime = now;
			_animation.start();
		}
	}

	void draw(
			QPainter &p,
			const QRectF &inner,
			float64 thickness,
			style::color color) const {
		const auto state = computeState();

		auto o = p.opacity();
		p.setOpacity(o * state.shown);

		auto pen = color->p;
		auto was = p.pen();
		pen.setWidthF(thickness);
		pen.setCapStyle(Qt::RoundCap);
		p.setPen(pen);

		{
			PainterHighQualityEnabler hq(p);
			p.drawArc(inner, state.arcFrom, state.arcLength);
		}

		p.setPen(was);
		p.setOpacity(o);
	}

	[[nodiscard]] RadialState computeState() const {
		auto length = arc::kMinLength + int(base::SafeRound(_arcEnd.current()));
		auto from = arc::kQuarterLength
			- length
			- (anim::Disabled() ? 0 : int(base::SafeRound(_arcStart.current())));
		if (style::RightToLeft()) {
			from = arc::kQuarterLength - (from - arc::kQuarterLength) - length;
			if (from < 0) from += arc::kFullLength;
		}
		_drawn = true;
		_drawnLength = length;
		return { _paused ? 1. : _opacity, from, length };
	}

private:
	crl::time _firstStart = 0;
	crl::time _lastStart = 0;
	crl::time _lastTime = 0;
	float64 _opacity = 0.;
	anim::value _arcEnd;
	anim::value _arcStart;
	Ui::Animations::Basic _animation;
	bool _finished = false;
	bool _paused = false;
	mutable int _drawnLength = 0;
	mutable bool _drawn = false;

};

} // namespace Ui
