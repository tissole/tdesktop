/*
This file is part of Telegram Desktop,
the official desktop application for the Telegram messaging service.

For license and copyright information please follow this link:
https://github.com/telegramdesktop/tdesktop/blob/master/LEGAL
*/
#pragma once

#include <crl/crl_time.h>

namespace Storage::UploadLimits {

// Total part requests per second for free accounts, across all sessions:
// bursts above the rate the server accepts are answered with FLOOD_WAIT.
constexpr auto kRequestsPerSecond = 39;
constexpr auto kPace = crl::time(1000) / kRequestsPerSecond;

// The pace is whole milliseconds, so spread the remainder over the sends.
constexpr auto kPaceRemainder = 1000 % kRequestsPerSecond;

constexpr auto kSessionsCount = 8;
constexpr auto kMaxBytesPerSession = 1024 * 1024;

} // namespace Storage::UploadLimits
