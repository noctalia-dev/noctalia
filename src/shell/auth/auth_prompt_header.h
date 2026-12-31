#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <string_view>

class Box;
class Flex;
class Glyph;
class Image;
class Label;
class Node;
class Renderer;

// What the shell's authentication prompts share, so they look alike: the same size, and the same
// centred header on top of their fields:
//
//   a round badge with a glyph saying what is asked for, in the same colours for every glyph and
//   the error colours after a failed answer, the asking app's icon as an emblem on its corner
//   (polkit);
//   a short translated title;
//   the details in the asker's own words (the action, the key, the host);
//   a status line: an instruction while waiting, or an error.
namespace auth_prompt {

  inline constexpr float kWidth = 460.0F;
  // The prompts fit their content; this is the maximum.
  inline constexpr float kMaxHeight = 640.0F;
  inline constexpr float kBadgeSize = 72.0F;
  inline constexpr float kBadgeGlyphRatio = 0.5F;
  inline constexpr float kEmblemSize = 28.0F;

  enum class BadgeState : std::uint8_t {
    Neutral, // asking for something to type or confirm
    Waiting, // waiting for a touch or a finger
    Error,   // the last answer failed
  };

} // namespace auth_prompt

class AuthPromptHeader {
public:
  // Builds the header for a panel's root column. `scale` is the panel's content scale.
  [[nodiscard]] std::unique_ptr<Flex> create(float scale);
  // The panel released its tree: forget the nodes.
  void reset();
  [[nodiscard]] bool ready() const noexcept;

  void setGlyph(std::string_view glyph);
  void setState(auth_prompt::BadgeState state);
  void setTitle(const std::string& title);
  // Hidden when empty.
  void setDetails(const std::string& details);
  // Hidden when empty; an instruction in the primary colour, an error in the error one.
  void setStatus(const std::string& status, bool isError);

  // The asking app's icon on the badge's corner, or none.
  void setEmblem(Renderer& renderer, const std::string& path);
  void clearEmblem(Renderer& renderer);
  [[nodiscard]] Image* emblem() const noexcept { return m_emblem; }

  // After the panel's layout: centres the glyph in the badge and puts the emblem on its corner.
  void layoutOverlay();

private:
  void applyBadge();
  void showEmblem(bool shown);

  float m_scale = 1.0F;
  Node* m_badgeContainer = nullptr;
  Box* m_badge = nullptr;
  Glyph* m_glyph = nullptr;
  Box* m_emblemRing = nullptr;
  Image* m_emblem = nullptr;
  Label* m_title = nullptr;
  Label* m_details = nullptr;
  Label* m_status = nullptr;
  std::string m_glyphName = "shield-lock";
  auth_prompt::BadgeState m_state = auth_prompt::BadgeState::Neutral;
};
