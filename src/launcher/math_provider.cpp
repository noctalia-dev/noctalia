#include "launcher/math_provider.h"

#include "config/config_service.h"
#include "core/log.h"
#include "i18n/i18n.h"
#include "net/http_client.h"
#include "shell/wayland/clipboard_service.h"

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <libqalculate/BuiltinFunctions.h>
#include <libqalculate/Calculator.h>
#include <libqalculate/Function.h>
#include <libqalculate/util.h>
#include <memory>
#include <string>

namespace {

  constexpr Logger kLog("math");

  constexpr Inotify::WatchMask kDefinitionsWatchMask =
      IN_CLOSE_WRITE | IN_CREATE | IN_DELETE | IN_MOVED_FROM | IN_MOVED_TO | IN_DELETE_SELF | IN_MOVE_SELF;

  // Cheap pre-filter: the provider participates in global search on every keystroke,
  // so reject anything without a digit to avoid evaluating plain search text
  // (e.g. "firefox"). Letters/spaces are kept so unit and currency conversions
  // like "10 cm to in" or "5 USD to EUR" still reach libqalculate.
  bool looksLikeMath(std::string_view text) {
    return std::ranges::any_of(text, [&](char c) { return c >= '0' && c <= '9'; });
  }

  std::string trimmed(std::string_view text) {
    std::size_t begin = 0;
    std::size_t end = text.size();
    while (begin < end && std::isspace(static_cast<unsigned char>(text[begin]))) {
      ++begin;
    }
    while (end > begin && std::isspace(static_cast<unsigned char>(text[end - 1]))) {
      --end;
    }
    return std::string(text.substr(begin, end - begin));
  }

  bool shouldRefreshExchangeRateSource(std::string_view url) { return !url.contains("nbrb.by"); }

} // namespace

MathProvider::MathProvider(ClipboardService* clipboard, ConfigService* config, HttpClient* httpClient)
    : m_clipboard(clipboard), m_config(config), m_httpClient(httpClient) {}

MathProvider::~MathProvider() = default;

std::string MathProvider::displayName() const { return i18n::tr("launcher.providers.calculator.title"); }

void MathProvider::initialize() {
  m_definitionsDir = std::filesystem::path(getLocalDataDir()) / "definitions";
  watchDefinitionsDir();
}

Calculator* MathProvider::calculator() const {
  if (!m_calc) {
    rebuildCalculator();
    refreshExchangeRates();
  }
  return m_calc.get();
}

void MathProvider::reset() { m_calc.reset(); }

void MathProvider::onLauncherOpened() {
  bool changed = false;
  bool watchLost = false;
  m_inotify.drain([&changed, &watchLost](const inotify_event* event) {
    changed = true;
    if ((event->mask & (IN_DELETE_SELF | IN_MOVE_SELF)) != 0) {
      watchLost = true;
    }
  });
  if (watchLost && m_definitionsWatcher.has_value()) {
    m_inotify.unwatch(*m_definitionsWatcher);
    m_definitionsWatcher.reset();
  }

  // No watch but the directory exists: it was created since the last open.
  if (!m_definitionsWatcher.has_value() && watchDefinitionsDir()) {
    changed = true;
  }
  // Without a calculator yet there is nothing to reload: the first build reads the current definitions.
  if (!changed || !m_calc) {
    return;
  }

  kLog.debug("libqalculate user definitions changed, reloading");
  rebuildCalculator();
}

void MathProvider::rebuildCalculator() const {
  // Calculator::reset() leaves lazily cached items (e.g. the radian unit) dangling, full recreation instead.
  // Destroy the old instance first: ~Calculator clears the global CALCULATOR pointer the new one sets.
  m_calc.reset();
  m_calc = std::make_unique<Calculator>();
#if QALCULATE_MAJOR_VERSION == 5 && QALCULATE_MINOR_VERSION == 10 && QALCULATE_MICRO_VERSION == 0
  // 5.10.0 always clears GMP state on destruction and leaves its initialized flag set (Qalculate/libqalculate#951).
  // Use the library's exported initializer for each instance, including rebuilds after a definitions change.
  extern void init_randstate();
  init_randstate();
#endif
  // Load any cached rates before definitions so currency units pick them up.
  m_calc->loadExchangeRates();
  m_calc->loadGlobalDefinitions();
  m_calc->loadLocalDefinitions();
  // These run programs or touch files, so a pasted expression could execute code while it is typed.
  // Must run after loadLocalDefinitions(), which re-activates any inactive non-local function.
  for (const int id : {FUNCTION_ID_COMMAND, FUNCTION_ID_PLOT, FUNCTION_ID_LOAD, FUNCTION_ID_EXPORT}) {
    if (MathFunction* function = m_calc->getFunctionById(id); function != nullptr) {
      function->setActive(false);
    }
  }
}

bool MathProvider::watchDefinitionsDir() {
  std::error_code ec;
  if (!std::filesystem::is_directory(m_definitionsDir, ec)) {
    return false;
  }
  m_definitionsWatcher = m_inotify.watch(m_definitionsDir, kDefinitionsWatchMask);
  return m_definitionsWatcher.has_value();
}

void MathProvider::refreshExchangeRates() const {
  if (m_exchangeRatesRequested || m_httpClient == nullptr || m_config == nullptr || !m_calc) {
    return;
  }
  if (m_config->config().shell.offlineMode
      || !m_config->config().shell.launcher.fetchExchangeRates
      || !m_calc->canFetch()) {
    return;
  }
  // The calculator is rebuilt per launcher session; one download per process is enough.
  m_exchangeRatesRequested = true;

  std::vector<std::pair<std::string, std::filesystem::path>> sources;
  for (int i = 1;; ++i) {
    std::string url = m_calc->getExchangeRatesUrl(i);
    std::string file = m_calc->getExchangeRatesFileName(i);
    if (url.empty() || file.empty()) {
      break;
    }
    if (!shouldRefreshExchangeRateSource(url)) {
      continue;
    }
    sources.emplace_back(std::move(url), std::filesystem::path(std::move(file)));
  }
  if (sources.empty()) {
    return;
  }

  auto remaining = std::make_shared<int>(static_cast<int>(sources.size()));
  for (auto& [url, path] : sources) {
    std::error_code ec;
    std::filesystem::create_directories(path.parent_path(), ec);
    m_httpClient->download(url, path, [this, remaining](bool) {
      if (--(*remaining) == 0 && m_calc) {
        // All sources settled; reload whatever landed on disc. Without a calculator the next build loads them.
        m_calc->loadExchangeRates();
      }
    });
  }
}

std::vector<LauncherResult> MathProvider::query(std::string_view text) const {
  if (!looksLikeMath(text)) {
    return {};
  }
  return evaluate(text);
}

std::vector<LauncherResult> MathProvider::queryPrefixed(std::string_view text) const { return evaluate(text); }

std::vector<LauncherResult> MathProvider::evaluate(std::string_view text) const {
  const std::string localized = trimmed(text);
  if (localized.empty() || calculator() == nullptr) {
    return {};
  }

  // Drop any messages left over from a previous evaluation.
  m_calc->clearMessages();

  EvaluationOptions eo = default_user_evaluation_options;
  eo.parse_options.dot_as_separator = m_calc->default_dot_as_separator;
  PrintOptions po = default_print_options;
  po.use_unicode_signs = false;
  // Collapse interval arithmetic to a single rounded value instead of "interval(a, b)".
  po.interval_display = INTERVAL_DISPLAY_SIGNIFICANT_DIGITS;

  // libqalculate expects '.' decimals internally; convert locale signs first.
  const std::string input = m_calc->unlocalizeExpression(localized, eo.parse_options);
  if (input.empty()) {
    return {};
  }

  std::string output = m_calc->calculateAndPrint(input, /*msecs=*/200, eo, po);

  bool hadError = false;
  for (CalculatorMessage* m = m_calc->message(); m != nullptr; m = m_calc->nextMessage()) {
    if (m->type() == MESSAGE_ERROR) {
      hadError = true;
    }
  }

  // Reject errors and no-ops (e.g. the user just typed a bare number).
  if (hadError || output.empty() || output == input || output == localized) {
    return {};
  }

  LauncherResult r;
  r.id = "math";
  r.title = "= " + output;
  r.subtitle = std::string(text);
  r.glyphName = "calculator";
  r.score = 10000;

  return {std::move(r)};
}

bool MathProvider::activate(const LauncherResult& result) {
  if (result.id != "math") {
    return false;
  }

  std::string value = result.title.substr(2);
  return m_clipboard != nullptr && m_clipboard->copyText(std::move(value));
}
