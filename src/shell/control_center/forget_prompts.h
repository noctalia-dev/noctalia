#pragma once

#include <functional>
#include <memory>
#include <string>
#include <unordered_map>

class Button;
class Flex;

// Confirmation before a paired Bluetooth device or a saved Wi-Fi network is forgotten: the row's trash button opens a
// prompt below the row, and only the prompt's own button forgets. One prompt is open at a time, and it stays open when
// the list is rebuilt.
class ForgetPrompts {
public:
  // Trash button for a row header. Opens the prompt with the same id, or closes it when it is open.
  std::unique_ptr<Button> makeButton(const std::string& id, float scale);
  // Prompt to add right after the row.
  std::unique_ptr<Flex> makePrompt(
      const std::string& id, const std::string& name, const std::string& description, float scale,
      std::function<void()> onForget
  );

  // Moves focus to Cancel once after a prompt opens, which also scrolls the prompt into view. Call when the list has
  // been laid out.
  void focusOpenedPrompt();

  // Drops the node pointers. Call before the rows are destroyed.
  void clearNodes();
  // Also closes the open prompt.
  void reset();

private:
  struct Nodes {
    Button* trash = nullptr;
    Flex* prompt = nullptr;
    Button* cancel = nullptr;
  };

  void open(const std::string& id);
  void close();
  void syncVisibility();

  std::unordered_map<std::string, Nodes> m_nodes;
  std::string m_openId;
  bool m_focusPending = false;
};
