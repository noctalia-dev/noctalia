#include "compositors/sway/sway_runtime.h"
#include "compositors/sway/sway_workspace_backend.h"
#include "tests/test_check.h"

#include <nlohmann/json.hpp>
#include <optional>
#include <string>
#include <vector>

namespace {

  // nullptr models sway's own gap: XWayland views carry no app_id.
  nlohmann::json viewNode(const char* name, const char* appId, bool focused, const char* extIdentifier) {
    nlohmann::json node = {
        {"type", "con"},
        {"name", name},
        {"app_id", appId == nullptr ? nlohmann::json(nullptr) : nlohmann::json(appId)},
        {"focused", focused},
        {"nodes", nlohmann::json::array()},
        {"floating_nodes", nlohmann::json::array()},
    };
    if (extIdentifier != nullptr) {
      node["foreign_toplevel_identifier"] = extIdentifier;
    }
    return node;
  }

  // A GET_TREE payload with a single workspace holding `views`. When workspaceFocused is true no
  // view is focused, which is what sway reports after focusing the workspace itself.
  std::string tree(bool workspaceFocused, const std::vector<nlohmann::json>& view) {
    return nlohmann::json{
        {"type", "root"},
        {"nodes",
         nlohmann::json::array(
             {{{"type", "output"},
               {"nodes",
                nlohmann::json::array(
                    {{{"type", "workspace"}, {"name", "1"}, {"num", 1}, {"focused", workspaceFocused}, {"nodes", view}}}
                )}}}
         )},
    }
        .dump();
  }

} // namespace

int main() {
  compositors::sway::SwayRuntime runtime;
  SwayWorkspaceBackend backend({}, runtime);

  // Selection follows `focused`, not document order: the focused XWayland view is listed second
  // and has no app_id, the case the wlr/ext app_id asymmetry used to break.
  backend.parseTree(
      tree(false, {viewNode("foot", "foot", false, "tok-native"), viewNode("Steam", nullptr, true, "tok-x11")})
  );
  TEST_CHECK(backend.focusedExtToplevelIdentifier() == std::optional<std::string>("tok-x11"));

  // Reversed order must resolve to the other token, proving no first-match-wins.
  backend.parseTree(
      tree(false, {viewNode("Steam", nullptr, true, "tok-x11"), viewNode("foot", "foot", false, "tok-native")})
  );
  TEST_CHECK(backend.focusedExtToplevelIdentifier() == std::optional<std::string>("tok-x11"));

  // Focus on the workspace: no view is focused, so the one remaining identifier must NOT be
  // used. Capturing it would be a wrong-window capture.
  backend.parseTree(tree(true, {viewNode("foot", "foot", false, "tok-native")}));
  TEST_CHECK(!backend.focusedExtToplevelIdentifier().has_value());

  // No sway IPC socket in a test, so the capability stays off and callers keep their fallback.
  TEST_CHECK(!backend.publishesExtToplevelIdentity());

  // Window geometry: rect plus window_rect, hidden views and views without an identifier left
  // out, fullscreen over floating (last listed = raised) over tiles.
  const auto view = [](int id, const char* ext, bool visible, int x, int y, int fullscreen) {
    return nlohmann::json{
        {"id", id},
        {"type", "con"},
        {"visible", visible},
        {"fullscreen_mode", fullscreen},
        {"foreign_toplevel_identifier", ext == nullptr ? nlohmann::json(nullptr) : nlohmann::json(ext)},
        {"rect", {{"x", x}, {"y", y}, {"width", 500}, {"height", 400}}},
        {"window_rect", {{"x", 2}, {"y", 20}, {"width", 496}, {"height", 378}}},
        {"nodes", nlohmann::json::array()},
        {"floating_nodes", nlohmann::json::array()},
    };
  };
  const nlohmann::json geometryTree{
      {"type", "root"},
      {"nodes",
       {{{"type", "output"},
         {"nodes",
          {{{"type", "workspace"},
            {"nodes",
             {view(1, "tile", true, 0, 0, 0), view(2, "tab-behind", false, 0, 0, 0), view(3, nullptr, true, 500, 0, 0),
              view(4, "full", true, 0, 0, 1)}},
            {"floating_nodes",
             {view(5, "float-low", true, 100, 100, 0), view(6, "float-high", true, 150, 150, 0)}}}}}}}},
  };
  const auto geometries = SwayWorkspaceBackend::windowGeometriesFromTree(geometryTree);
  std::vector<std::string> extIds;
  extIds.reserve(geometries.size());
  for (const auto& geometry : geometries) {
    extIds.push_back(geometry.extIdentifier);
  }
  TEST_CHECK(extIds == std::vector<std::string>({"full", "float-high", "float-low", "tile"}));
  TEST_CHECK(
      geometries.size() == 4
      && geometries[1].windowId == "6"
      && geometries[1].x == 152
      && geometries[1].y == 170
      && geometries[1].width == 496
      && geometries[1].height == 378
  );
  // Scroll: views of a scaled workspace are left out, others stay.
  const nlohmann::json twoWorkspaces{
      {"type", "root"},
      {"nodes",
       {{{"type", "output"},
         {"nodes",
          {{{"type", "workspace"}, {"name", "1"}, {"nodes", {view(7, "ws1", true, 0, 0, 0)}}},
           {{"type", "workspace"}, {"name", "2"}, {"nodes", {view(8, "ws2", true, 1920, 0, 0)}}}}}}}},
  };
  const auto scrollGeometries = SwayWorkspaceBackend::windowGeometriesFromTree(twoWorkspaces, "1");
  TEST_CHECK(scrollGeometries.size() == 1 && scrollGeometries[0].extIdentifier == "ws2");
  TEST_CHECK(SwayWorkspaceBackend::windowGeometriesFromTree(twoWorkspaces).size() == 2);
  return 0;
}
