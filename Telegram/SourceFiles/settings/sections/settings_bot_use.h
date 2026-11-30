#pragma once

#include "settings/settings_common_session.h"
#include "settings/settings_type.h"

#include "bot_use/bot_use_settings.h"
#include "bot_use/bot_use_types.h"
#include "data/data_peer_id.h"

#include <QPointer>
#include <rpl/variable.h>

#include <map>
#include <optional>
#include <utility>
#include <vector>

namespace Ui {
class RpWidget;
class VerticalLayout;
} // namespace Ui

namespace Settings {

[[nodiscard]] Type BotUseSettingsId();

class BotUseSettings final : public Section<BotUseSettings> {
public:
	BotUseSettings(
		QWidget *parent,
		not_null<Window::SessionController*> controller);
	[[nodiscard]] rpl::producer<QString> title() override;
	void showFinished() override;

private:
	void setupContent();
	void refreshBots();
	void resolveAvatar(const BotUse::BotInfo &info);
	void showApiSettings();
	void showBot(const BotUse::BotInfo &info);
	void addBot();
	void addToggleOption(
		not_null<Ui::VerticalLayout*> content,
		BotUse::Settings::Key<bool> key);
	void registerOption(
		BotUse::Settings::OptionId id,
		not_null<Ui::RpWidget*> widget);

	Ui::VerticalLayout *_bots = nullptr;
	std::map<BotUse::BotId, std::pair<UserId, QString>> _avatarRequested;
	std::vector<std::pair<QString, QPointer<QWidget>>> _highlightControls;

};

} // namespace Settings
