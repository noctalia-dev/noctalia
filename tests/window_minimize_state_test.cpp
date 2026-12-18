#include "compositors/umbriel/umbriel_runtime.h"
#include "compositors/umbriel/umbriel_workspace_backend.h"
#include "tests/test_check.h"

#include <algorithm>
#include <array>
#include <nlohmann/json.hpp>
#include <string_view>
#include <vector>

namespace {

  struct Fixture {
    int workspaceChanges = 0;
    int windowChanges = 0;
    compositors::umbriel::UmbrielRuntime runtime;
    UmbrielWorkspaceBackend backend{runtime};

    Fixture() {
      backend.setChangeCallback([this] { ++workspaceChanges; });
      backend.setWindowChangeCallback([this] { ++windowChanges; });
    }
  };

  nlohmann::json windowSnapshot(std::string_view id, bool minimized, bool minimizable) {
    return {
        {"id", id},
        {"workspace", "ws-1"},
        {"output", "DP-1"},
        {"app_id", "sample.app"},
        {"title", "Shared title"},
        {"active", false},
        {"x", 10},
        {"y", 20},
        {"minimized", minimized},
        {"minimizable", minimizable},
    };
  }

  const WorkspaceWindow& windowForId(const std::vector<WorkspaceWindow>& windows, std::string_view id) {
    const auto it = std::ranges::find(windows, id, &WorkspaceWindow::windowId);
    TEST_CHECK(it != windows.end());
    return *it;
  }

  void checkState(const UmbrielWorkspaceBackend& backend, std::string_view id, bool minimized, bool minimizable) {
    const auto windows = backend.workspaceWindows();
    const auto& window = windowForId(windows, id);
    TEST_CHECK(window.minimizeState.has_value());
    TEST_CHECK(window.minimizeState->minimized == minimized);
    TEST_CHECK(window.minimizeState->minimizable == minimizable);
  }

  void checkUnknownState(const UmbrielWorkspaceBackend& backend, std::string_view id) {
    const auto windows = backend.workspaceWindows();
    TEST_CHECK(!windowForId(windows, id).minimizeState.has_value());
  }

  void checkSnapshotChanges() {
    Fixture fixture;
    auto snapshot = nlohmann::json::array({windowSnapshot("first", false, true), windowSnapshot("second", true, true)});
    snapshot[0]["active"] = true;
    fixture.backend.handleEvent("windows", snapshot);

    TEST_CHECK(fixture.windowChanges == 1);
    TEST_CHECK(fixture.backend.focusedWindowId() == "first");
    const auto windows = fixture.backend.workspaceWindows("DP-1");
    TEST_CHECK(windows.size() == 2);
    TEST_CHECK(windowForId(windows, "first").title == windowForId(windows, "second").title);
    checkState(fixture.backend, "first", false, true);
    checkState(fixture.backend, "second", true, true);

    fixture.backend.handleEvent("windows", snapshot);
    TEST_CHECK(fixture.windowChanges == 1);

    // Eligibility and minimise state can change without any presentation metadata changing.
    fixture.backend.setChangeCallback({});
    snapshot[0]["minimizable"] = false;
    fixture.backend.handleEvent("windows", snapshot);
    TEST_CHECK(fixture.windowChanges == 2);
    checkState(fixture.backend, "first", false, false);
    checkState(fixture.backend, "second", true, true);

    snapshot[1]["minimized"] = false;
    fixture.backend.handleEvent("windows", snapshot);
    TEST_CHECK(fixture.windowChanges == 3);
    checkState(fixture.backend, "first", false, false);
    checkState(fixture.backend, "second", false, true);

    fixture.backend.setChangeCallback([&fixture] { ++fixture.workspaceChanges; });
    const int workspaceChangesBeforeReset = fixture.workspaceChanges;
    fixture.backend.handleStreamReset();
    TEST_CHECK(fixture.backend.workspaceWindows().empty());
    TEST_CHECK(!fixture.backend.focusedWindowId().has_value());
    TEST_CHECK(fixture.windowChanges == 4);
    TEST_CHECK(fixture.workspaceChanges == workspaceChangesBeforeReset + 1);

    snapshot[0]["minimized"] = true;
    snapshot[0]["minimizable"] = true;
    snapshot[0]["active"] = false;
    fixture.backend.handleEvent("windows", snapshot);
    TEST_CHECK(fixture.windowChanges == 5);
    checkState(fixture.backend, "first", true, true);

    fixture.backend.handleEvent("windows", nlohmann::json::array());
    TEST_CHECK(fixture.backend.workspaceWindows().empty());
    TEST_CHECK(fixture.windowChanges == 6);
    fixture.backend.handleEvent("windows", nlohmann::json::array());
    TEST_CHECK(fixture.windowChanges == 6);
  }

  void checkOutputTransfer() {
    Fixture fixture;
    auto snapshot =
        nlohmann::json::array({windowSnapshot("first", false, true), windowSnapshot("second", false, true)});
    snapshot[1]["workspace"] = "ws-2";
    snapshot[1]["output"] = "DP-2";
    snapshot[1]["app_id"] = "other.app";
    fixture.backend.handleEvent("windows", snapshot);

    const auto firstOutput = fixture.backend.workspaceWindows("DP-1");
    const auto secondOutput = fixture.backend.workspaceWindows("DP-2");
    TEST_CHECK(firstOutput.size() == 1);
    TEST_CHECK(secondOutput.size() == 1);
    TEST_CHECK(firstOutput[0].windowId == "first");
    TEST_CHECK(firstOutput[0].outputName == "DP-1");
    TEST_CHECK(secondOutput[0].windowId == "second");
    TEST_CHECK(fixture.backend.workspaceWindows().size() == 2);
    TEST_CHECK(fixture.backend.appIdsByWorkspace("DP-1").at("ws-1") == std::vector<std::string>{"sample.app"});

    snapshot[0]["output"] = "DP-2";
    fixture.backend.handleEvent("windows", snapshot);
    TEST_CHECK(fixture.workspaceChanges == 2);
    TEST_CHECK(fixture.windowChanges == 2);
    TEST_CHECK(fixture.backend.workspaceWindows("DP-1").empty());
    TEST_CHECK(fixture.backend.appIdsByWorkspace("DP-1").empty());
    const auto transferred = fixture.backend.workspaceWindows("DP-2");
    TEST_CHECK(transferred.size() == 2);
    const auto& moved = windowForId(transferred, "first");
    TEST_CHECK(moved.workspaceKey == "ws-1");
    TEST_CHECK(moved.outputName == "DP-2");
    TEST_CHECK(fixture.backend.appIdsByWorkspace("DP-2").at("ws-1") == std::vector<std::string>{"sample.app"});

    fixture.backend.handleEvent("windows", snapshot);
    TEST_CHECK(fixture.workspaceChanges == 2);
    TEST_CHECK(fixture.windowChanges == 2);
  }

  void checkMalformedStates() {
    Fixture fixture;
    const auto valid = nlohmann::json::array({windowSnapshot("first", true, true)});
    const std::array<nlohmann::json, 5> invalidValues = {
        nullptr, "true", 1, nlohmann::json::object(), nlohmann::json::array()
    };
    for (const auto* key : {"minimized", "minimizable"}) {
      fixture.backend.handleEvent("windows", valid);
      auto snapshot = valid;
      snapshot[0].erase(key);
      fixture.backend.handleEvent("windows", snapshot);
      checkUnknownState(fixture.backend, "first");

      for (const auto& invalid : invalidValues) {
        fixture.backend.handleEvent("windows", valid);
        checkState(fixture.backend, "first", true, true);
        const int changesBeforeInvalid = fixture.windowChanges;
        snapshot = valid;
        snapshot[0][key] = invalid;
        fixture.backend.handleEvent("windows", snapshot);
        checkUnknownState(fixture.backend, "first");
        TEST_CHECK(fixture.windowChanges == changesBeforeInvalid + 1);
      }
    }

    // A different spelling cannot supply a missing canonical field.
    auto snapshot = valid;
    snapshot[0].erase("minimized");
    snapshot[0]["minimised"] = true;
    fixture.backend.handleEvent("windows", snapshot);
    checkUnknownState(fixture.backend, "first");

    fixture.backend.handleEvent("windows", valid);
    const int changesBeforeInvalidSnapshot = fixture.windowChanges;
    fixture.backend.handleEvent("windows", nlohmann::json::object());
    checkUnknownState(fixture.backend, "first");
    TEST_CHECK(fixture.windowChanges == changesBeforeInvalidSnapshot + 1);
  }

  void checkWorkspaceSnapshots() {
    Fixture fixture;
    std::vector<Workspace> firstOutput{{.id = "ws-1", .active = true}, {.id = "ws-2"}};
    std::vector<Workspace> secondOutput{{.id = "ws-3"}};
    auto snapshot = nlohmann::json::array({
        {{"id", "ws-1"}, {"occupied", false}},
        {{"id", "ws-2"}, {"occupied", true}},
        {{"id", "ws-3"}, {"occupied", true}},
    });

    fixture.backend.handleEvent("workspaces", snapshot);
    TEST_CHECK(fixture.workspaceChanges == 1);
    TEST_CHECK(fixture.windowChanges == 0);
    fixture.backend.apply(firstOutput, "DP-1");
    fixture.backend.apply(secondOutput, "DP-2");
    TEST_CHECK(!firstOutput[0].occupied);
    TEST_CHECK(firstOutput[1].occupied);
    TEST_CHECK(secondOutput[0].occupied);

    // A pinned window has a workspace ID without making that workspace occupied.
    fixture.backend.handleEvent("windows", nlohmann::json::array({windowSnapshot("pinned", false, false)}));
    fixture.backend.apply(firstOutput, "DP-1");
    TEST_CHECK(!firstOutput[0].occupied);
    TEST_CHECK(firstOutput[1].occupied);
    const int changesBeforeRepeat = fixture.workspaceChanges;
    fixture.backend.handleEvent("workspaces", snapshot);
    TEST_CHECK(fixture.workspaceChanges == changesBeforeRepeat);

    const std::array<nlohmann::json, 4> invalidSnapshots = {
        nlohmann::json::object(),
        nlohmann::json::array({nullptr}),
        nlohmann::json::array({{{"id", "ws-2"}}}),
        nlohmann::json::array({{{"id", "ws-2"}, {"occupied", "true"}}}),
    };
    for (const auto& invalid : invalidSnapshots) {
      fixture.backend.handleEvent("workspaces", invalid);
      fixture.backend.apply(firstOutput, "DP-1");
      TEST_CHECK(firstOutput[1].occupied);
      TEST_CHECK(fixture.workspaceChanges == changesBeforeRepeat);
    }

    snapshot[1]["occupied"] = false;
    fixture.backend.handleEvent("workspaces", snapshot);
    fixture.backend.apply(firstOutput, "DP-1");
    fixture.backend.apply(secondOutput, "DP-2");
    TEST_CHECK(!firstOutput[1].occupied);
    TEST_CHECK(secondOutput[0].occupied);
    TEST_CHECK(fixture.workspaceChanges == changesBeforeRepeat + 1);

    snapshot.erase(2);
    fixture.backend.handleEvent("workspaces", snapshot);
    fixture.backend.apply(secondOutput, "DP-2");
    TEST_CHECK(!secondOutput[0].occupied);

    snapshot[0]["occupied"] = true;
    fixture.backend.handleEvent("workspaces", snapshot);
    fixture.backend.handleStreamReset();
    fixture.backend.apply(firstOutput, "DP-1");
    TEST_CHECK(!firstOutput[0].occupied);
    TEST_CHECK(!firstOutput[1].occupied);
  }

  void checkWorkspaceNotificationRouting() {
    Fixture fixture;
    auto snapshot = nlohmann::json::array({windowSnapshot("first", false, true)});
    snapshot[0]["active"] = true;
    fixture.backend.handleEvent("windows", snapshot);
    TEST_CHECK(fixture.workspaceChanges == 1);

    snapshot[0]["x"] = 50;
    snapshot[0]["y"] = 60;
    fixture.backend.handleEvent("windows", snapshot);
    TEST_CHECK(fixture.workspaceChanges == 1);
    TEST_CHECK(fixture.windowChanges == 2);
    const auto windows = fixture.backend.workspaceWindows();
    TEST_CHECK(windowForId(windows, "first").x == 50);
    TEST_CHECK(windowForId(windows, "first").y == 60);

    snapshot[0]["minimizable"] = false;
    fixture.backend.handleEvent("windows", snapshot);
    TEST_CHECK(fixture.workspaceChanges == 1);
    TEST_CHECK(fixture.windowChanges == 3);
    checkState(fixture.backend, "first", false, false);

    snapshot[0]["active"] = false;
    fixture.backend.handleEvent("windows", snapshot);
    TEST_CHECK(fixture.workspaceChanges == 2);
    TEST_CHECK(!fixture.backend.focusedWindowId().has_value());

    snapshot[0]["workspace"] = "ws-3";
    fixture.backend.handleEvent("windows", snapshot);
    TEST_CHECK(fixture.workspaceChanges == 3);

    snapshot[0]["title"] = "Updated title";
    fixture.backend.handleEvent("windows", snapshot);
    TEST_CHECK(fixture.workspaceChanges == 4);

    fixture.backend.handleEvent("windows", nlohmann::json::array());
    TEST_CHECK(fixture.workspaceChanges == 5);
    TEST_CHECK(fixture.windowChanges == 7);
  }

  void checkTabOrder() {
    Fixture fixture;
    // Every tab of a group reports the same box, so only its tab index orders it.
    auto snapshot = nlohmann::json::array({windowSnapshot("tab1", false, true), windowSnapshot("tab0", false, true)});
    snapshot[0]["tab_index"] = 1;
    snapshot[1]["tab_index"] = 0;
    fixture.backend.handleEvent("windows", snapshot);
    const auto windows = fixture.backend.workspaceWindows();
    TEST_CHECK(windowForId(windows, "tab0").y < windowForId(windows, "tab1").y);
  }

  void checkTabGeometry() {
    Fixture fixture;
    // Only the shown tab can be picked, at the group's box: its tab index must not shift it.
    auto snapshot = nlohmann::json::array({windowSnapshot("tab0", false, true), windowSnapshot("tab1", false, true)});
    for (std::size_t i = 0; i < snapshot.size(); ++i) {
      snapshot[i]["x"] = 10;
      snapshot[i]["y"] = 20;
      snapshot[i]["w"] = 300;
      snapshot[i]["h"] = 200;
      snapshot[i]["visible"] = true;
      snapshot[i]["tab_index"] = i;
      snapshot[i]["tab_hidden"] = i == 0;
    }
    fixture.backend.handleEvent("windows", snapshot);
    const auto geometries = fixture.backend.visibleWindowGeometries();
    TEST_CHECK(geometries.size() == 1);
    TEST_CHECK(geometries[0].windowId == "tab1");
    TEST_CHECK(geometries[0].y == 20);
  }

} // namespace

int main() {
  checkSnapshotChanges();
  checkOutputTransfer();
  checkMalformedStates();
  checkWorkspaceSnapshots();
  checkWorkspaceNotificationRouting();
  checkTabOrder();
  checkTabGeometry();
  return 0;
}
