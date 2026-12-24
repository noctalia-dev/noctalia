#include "scripting/luau_host.h"
#include "scripting/script_api_context.h"
#include "tests/test_check.h"

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <optional>
#include <string>
#include <unistd.h>
#include <utility>

namespace {

  struct ReadResult {
    bool ok = false;
    std::string contents;
    std::string error;
  };

} // namespace

int main() {
  scripting::ScriptApiContext api;
  LuauHost host(api, "test/plugin:service");

  std::mutex mutex;
  std::condition_variable ready;
  std::optional<ReadResult> result;
  host.setAsyncFileResultHandler([&](std::uint64_t /*hostId*/, int /*ref*/, bool ok, std::string contents,
                                     std::string error) {
    {
      std::scoped_lock lock(mutex);
      result = ReadResult{.ok = ok, .contents = std::move(contents), .error = std::move(error)};
    }
    ready.notify_one();
  });

  int nextRef = 1;
  const auto read = [&](const std::filesystem::path& path) {
    TEST_CHECK(host.startAsyncFileRead(path, nextRef++));
    std::unique_lock lock(mutex);
    TEST_CHECK(ready.wait_for(lock, std::chrono::seconds(10), [&] { return result.has_value(); }));
    ReadResult out = std::move(*result);
    result.reset();
    return out;
  };

  // Some /proc/sys files reject a multi-megabyte read() with ENOMEM, so the first read must stay small.
  const std::filesystem::path bootId = "/proc/sys/kernel/random/boot_id";
  if (std::filesystem::exists(bootId)) {
    const ReadResult boot = read(bootId);
    TEST_CHECK(boot.ok);
    TEST_CHECK(boot.contents.size() == 37);
  }

  // Larger than the first read, so the second one has to append the rest.
  const auto file = std::filesystem::temp_directory_path() / ("noctalia-file-read-" + std::to_string(::getpid()));
  std::string expected(200 * 1024, 'a');
  expected.back() = 'z';
  std::ofstream(file, std::ios::binary) << expected;
  const ReadResult large = read(file);
  TEST_CHECK(large.ok);
  TEST_CHECK(large.contents == expected);

  std::ofstream(file, std::ios::binary) << std::string((4 * 1024 * 1024) + 1, 'a');
  const ReadResult tooLarge = read(file);
  TEST_CHECK(!tooLarge.ok);
  TEST_CHECK(tooLarge.error == "file too large");

  std::filesystem::remove(file);
  return 0;
}
