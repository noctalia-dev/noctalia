#pragma once

#include "shell/desktop/desktop_widget.h"
#include "shell/profile/animated_avatar.h"
#include "ui/palette.h"

#include <cstdint>
#include <string>

class AccountsService;
class ConfigService;
class Image;
class Label;

class DesktopWelcomeWidget : public DesktopWidget {
public:
  enum class AvatarShape : std::uint8_t {
    Circular,
    Square,
  };

  struct Options {
    bool showAvatar = true;
    bool showName = true;
    std::string nameText;
    std::string greetingText;
    int avatarSize = 96;
    AvatarShape avatarShape = AvatarShape::Circular;
    bool showAvatarBorder = false;
    ColorSpec color = colorSpecFromRole(ColorRole::OnSurface);
    bool shadow = true;
  };

  DesktopWelcomeWidget(AccountsService* accounts, ConfigService* config, Options options);
  ~DesktopWelcomeWidget() override;

  void create() override;
  bool applySetting(
      const std::string& key, const WidgetSettingValue& value,
      const std::unordered_map<std::string, WidgetSettingValue>& allSettings, Renderer& renderer
  ) override;

private:
  void doLayout(Renderer& renderer) override;
  void doUpdate(Renderer& renderer) override;
  void onFontFamilyChanged(const std::string& family, Renderer& renderer) override;
  bool stabilizeNaturalSize() const noexcept override { return false; }
  void doRebindRenderer(Renderer& renderer) override { m_animatedAvatar.rebindRenderer(renderer); }

  void refreshAvatar(Renderer& renderer);
  void syncName();
  void applyAvatarChrome();
  void applyTextColors();
  void applyShadow();

  AccountsService* m_accounts;
  ConfigService* m_config;
  bool m_showAvatar;
  bool m_showName;
  std::string m_nameText;
  std::string m_greetingText;
  int m_avatarSize;
  AvatarShape m_avatarShape;
  bool m_showAvatarBorder;
  ColorSpec m_color;
  bool m_shadow;
  shell::AnimatedAvatar m_animatedAvatar;
  Image* m_avatar = nullptr;
  Label* m_greetingLabel = nullptr;
  Label* m_nameLabel = nullptr;
};
