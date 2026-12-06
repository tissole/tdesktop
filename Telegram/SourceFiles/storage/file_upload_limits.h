/*
This file is part of Telegram Desktop,
the official desktop application for the Telegram messaging service.

For license and copyright information please follow this link:
https://github.com/telegramdesktop/tdesktop/blob/master/LEGAL
*/
#pragma once

#include <crl/crl_time.h>

#include <cstdint>

namespace Storage::UploadLimits {

// Total part requests per second for free accounts, across all sessions:
// bursts above the rate the server accepts are answered with FLOOD_WAIT.
constexpr auto kRequestsPerSecond = 39;
constexpr auto kPace = crl::time(1000) / kRequestsPerSecond;

// The pace is whole milliseconds, so spread the remainder over the sends.
constexpr auto kPaceRemainder = 1000 % kRequestsPerSecond;

constexpr auto kSessionsCount = 8;
constexpr auto kMaxBytesPerSession = 1024 * 1024;

// Resume snapshots, whichever comes first: bounds what a crash re-uploads.
constexpr auto kResumeSaveProgress = 32 * 1024 * 1024;
constexpr auto kResumeSaveInterval = crl::time(2000);

// Photos are uploaded in small parts; the part size is part of a resume record.
constexpr auto kPhotoPartSize = 32 * 1024;

// The progress text is printed in whole units, so refresh it per unit.
[[nodiscard]] constexpr std::int64_t ProgressUiStep(std::int64_t total) {
	constexpr auto kKb = std::int64_t(1024);
	constexpr auto kMb = kKb * 1024;
	constexpr auto kGb = kMb * 1024;
	if (total >= kGb * 1024) {
		return kGb;
	} else if (total >= kMb) {
		return kMb;
	} else if (total >= kKb) {
		return kKb;
	}
	return 1;
}

} // namespace Storage::UploadLimits
