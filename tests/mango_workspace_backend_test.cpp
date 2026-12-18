#include "compositors/mango/mango_workspace_backend.h"
#include "tests/test_check.h"

#include <nlohmann/json.hpp>
#include <string>
#include <vector>

int main() {
  // Window geometry from `get all-clients`: hidden, minimized and identifier-less clients left out;
  // overlay over fullscreen over floating over tiles, the focused client first within a layer.
  const auto client = [](int id, const char* ext, bool visible, const char* state, bool focused, int x) {
    nlohmann::json json{
        {"id", id},
        {"is_visible", visible},
        {"is_minimized", std::string(state) == "minimized"},
        {"is_overlay", std::string(state) == "overlay"},
        {"is_fullscreen", std::string(state) == "fullscreen"},
        {"is_floating", std::string(state) == "floating"},
        {"is_focused", focused},
        {"x", x},
        {"y", 10},
        {"width", 640},
        {"height", 480},
    };
    if (ext != nullptr) {
      json["foreign_toplevel_id"] = ext;
    }
    return json;
  };
  const nlohmann::json reply{
      {"clients",
       {client(1, "tile-a", true, "tiled", false, 0), client(2, "tile-b", true, "tiled", true, 640),
        client(3, "float", true, "floating", false, 100), client(4, "overlay", true, "overlay", false, 200),
        client(5, "other-tag", false, "tiled", false, 0), client(6, "min", true, "minimized", false, 0),
        client(7, nullptr, true, "tiled", false, 0), client(8, "full", true, "fullscreen", false, 1920)}},
  };
  const auto geometries = MangoWorkspaceBackend::windowGeometriesFromJson(reply);
  std::vector<std::string> extIds;
  extIds.reserve(geometries.size());
  for (const auto& geometry : geometries) {
    extIds.push_back(geometry.extIdentifier);
  }
  TEST_CHECK(extIds == std::vector<std::string>({"overlay", "full", "float", "tile-b", "tile-a"}));
  TEST_CHECK(
      geometries.size() == 5
      && geometries[1].windowId == "8"
      && geometries[1].x == 1920
      && geometries[1].y == 10
      && geometries[1].width == 640
      && geometries[1].height == 480
  );
  return 0;
}
