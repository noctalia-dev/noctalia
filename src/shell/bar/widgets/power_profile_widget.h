#pragma once

#include "shell/bar/widget.h"

#include <string>

class Glyph;
class Label;
class InputArea;
class PowerProfilesService;

class PowerProfileWidget : public Widget {
public:
  struct Options {
    bool showGlyph = true;
    bool showLabel = false;
    std::string format = "{label}";
    bool operator==(const Options&) const = default;
  };

  PowerProfileWidget(PowerProfilesService* powerProfiles, Options options);

  void create() override;

private:
  void doLayout(Renderer& renderer, float containerWidth, float containerHeight) override;
  void doUpdate(Renderer& renderer) override;
  void syncState(Renderer& renderer);

  PowerProfilesService* m_powerProfiles = nullptr;
  InputArea* m_area = nullptr;
  Options m_options;
  Label* m_label = nullptr;
  std::uint64_t m_revision = 0;
  Glyph* m_glyph = nullptr;
  std::string m_lastProfile;
  bool m_available = false;
};
