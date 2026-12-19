#include "calendar/caldav_client.h"

#include "calendar/ical_parser.h"
#include "core/deferred_call.h"
#include "core/log.h"
#include "time/time_format.h"

#include <algorithm>
#include <cctype>
#include <condition_variable>
#include <deque>
#include <libxml/parser.h>
#include <libxml/tree.h>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_set>
#include <utility>

namespace calendar {

  namespace {
    constexpr Logger kLog("calendar-caldav");
    constexpr std::size_t kMultiGetBatchSize = 50;

    std::string secretString(const std::shared_ptr<const security::SecureBuffer>& value) {
      if (!value) {
        return {};
      }
      const auto bytes = value->bytes();
      return std::string(reinterpret_cast<const char*>(bytes.data()), bytes.size());
    }

    std::string
    buildReportBody(std::chrono::system_clock::time_point start, std::chrono::system_clock::time_point end) {
      const std::string s = formatUtcTime(start, "%Y%m%dT%H%M%SZ");
      const std::string e = formatUtcTime(end, "%Y%m%dT%H%M%SZ");
      return "<?xml version=\"1.0\" encoding=\"utf-8\" ?>"
             "<C:calendar-query xmlns:D=\"DAV:\" xmlns:C=\"urn:ietf:params:xml:ns:caldav\">"
             "<D:prop><C:calendar-data><C:expand start=\""
          + s
          + "\" end=\""
          + e
          + "\"/></C:calendar-data></D:prop>"
            "<C:filter><C:comp-filter name=\"VCALENDAR\"><C:comp-filter name=\"VEVENT\">"
            "<C:time-range start=\""
          + s
          + "\" end=\""
          + e
          + "\"/></C:comp-filter></C:comp-filter></C:filter>"
            "</C:calendar-query>";
    }

    std::string xmlEscape(std::string_view value) {
      std::string escaped;
      escaped.reserve(value.size());
      for (const char ch : value) {
        switch (ch) {
        case '&':
          escaped += "&amp;";
          break;
        case '<':
          escaped += "&lt;";
          break;
        case '>':
          escaped += "&gt;";
          break;
        case '"':
          escaped += "&quot;";
          break;
        case '\'':
          escaped += "&apos;";
          break;
        default:
          escaped.push_back(ch);
          break;
        }
      }
      return escaped;
    }

    std::string buildMultiGetBody(std::span<const std::string> hrefs) {
      std::string body = "<?xml version=\"1.0\" encoding=\"utf-8\" ?>"
                         "<C:calendar-multiget xmlns:D=\"DAV:\" xmlns:C=\"urn:ietf:params:xml:ns:caldav\">"
                         "<D:prop><C:calendar-data/></D:prop>";
      for (const std::string& href : hrefs) {
        body += "<D:href>";
        body += xmlEscape(href);
        body += "</D:href>";
      }
      body += "</C:calendar-multiget>";
      return body;
    }

    HttpRequest makeReportRequest(const CalDavAccount& account, std::string body, bool allowRedirectAuth) {
      HttpRequest req;
      req.method = "REPORT";
      req.url = account.url;
      req.body = std::move(body);
      req.followRedirects = true;
      req.allowRedirectAuth = allowRedirectAuth;
      req.basicUsername = account.username;
      req.basicPassword = secretString(account.password);
      req.tlsClientCert = account.tls;
      req.headers = {
          "Depth: 1",
          "Content-Type: application/xml; charset=utf-8",
      };
      return req;
    }

    std::string trimWhitespace(std::string_view text) {
      std::size_t begin = 0;
      while (begin < text.size() && std::isspace(static_cast<unsigned char>(text[begin])) != 0) {
        ++begin;
      }
      std::size_t end = text.size();
      while (end > begin && std::isspace(static_cast<unsigned char>(text[end - 1])) != 0) {
        --end;
      }
      return std::string(text.substr(begin, end - begin));
    }

    std::string_view normalizedPath(std::string_view urlOrHref) {
      std::string_view path = urlOrHref;
      if (const std::size_t scheme = path.find("://"); scheme != std::string_view::npos) {
        const std::size_t slash = path.find('/', scheme + 3);
        path = slash == std::string_view::npos ? std::string_view{} : path.substr(slash);
      }
      if (const std::size_t query = path.find_first_of("?#"); query != std::string_view::npos) {
        path = path.substr(0, query);
      }
      while (path.size() > 1 && path.back() == '/') {
        path.remove_suffix(1);
      }
      return path;
    }

    int hexValue(char ch) {
      if (ch >= '0' && ch <= '9') {
        return ch - '0';
      }
      if (ch >= 'a' && ch <= 'f') {
        return 10 + (ch - 'a');
      }
      if (ch >= 'A' && ch <= 'F') {
        return 10 + (ch - 'A');
      }
      return -1;
    }

    bool isUnreserved(char ch) {
      return std::isalnum(static_cast<unsigned char>(ch)) != 0 || ch == '-' || ch == '.' || ch == '_' || ch == '~';
    }

    // Canonicalize a resource href for matching calendar-query entries against calendar-multiget
    // responses: drops the host prefix, fragment and trailing slashes, keeps the query, and applies
    // RFC 3986 §6.2.2 normalization (decode unreserved escapes, uppercase the rest).
    std::string hrefKey(std::string_view urlOrHref) {
      std::string_view base = urlOrHref;
      if (const std::size_t scheme = base.find("://"); scheme != std::string_view::npos) {
        const std::size_t slash = base.find('/', scheme + 3);
        base = slash == std::string_view::npos ? std::string_view{} : base.substr(slash);
      }
      base = base.substr(0, base.find('#'));
      while (base.size() > 1 && base.back() == '/') {
        base.remove_suffix(1);
      }
      std::string key;
      key.reserve(base.size());
      for (std::size_t i = 0; i < base.size(); ++i) {
        if (base[i] == '%' && i + 2 < base.size()) {
          const int hi = hexValue(base[i + 1]);
          const int lo = hexValue(base[i + 2]);
          if (hi >= 0 && lo >= 0) {
            const char decoded = static_cast<char>((hi << 4) | lo);
            if (isUnreserved(decoded)) {
              key.push_back(decoded);
            } else {
              constexpr char kHex[] = "0123456789ABCDEF";
              key += {'%', kHex[hi], kHex[lo]};
            }
            i += 2;
            continue;
          }
        }
        key.push_back(base[i]);
      }
      return key;
    }

    bool hasNonWhitespace(std::string_view text) {
      return std::ranges::any_of(text, [](unsigned char ch) { return std::isspace(ch) == 0; });
    }

    std::string_view localName(const xmlNode* node) {
      if (node == nullptr || node->name == nullptr) {
        return {};
      }
      return reinterpret_cast<const char*>(node->name);
    }

    std::string nodeText(xmlNode* node) {
      xmlChar* content = xmlNodeGetContent(node);
      if (content == nullptr) {
        return {};
      }
      std::string out(reinterpret_cast<const char*>(content));
      xmlFree(content);
      return out;
    }

    int parseStatusCode(std::string_view statusLine) {
      const std::size_t firstSpace = statusLine.find(' ');
      if (firstSpace == std::string_view::npos) {
        return 0;
      }
      std::size_t pos = firstSpace + 1;
      while (pos < statusLine.size() && statusLine[pos] == ' ') {
        ++pos;
      }
      if (pos + 3 > statusLine.size()) {
        return 0;
      }
      int code = 0;
      for (std::size_t i = 0; i < 3; ++i) {
        const auto ch = static_cast<unsigned char>(statusLine[pos + i]);
        if (std::isdigit(ch) == 0) {
          return 0;
        }
        code = code * 10 + (ch - '0');
      }
      if (pos + 3 < statusLine.size() && std::isspace(static_cast<unsigned char>(statusLine[pos + 3])) == 0) {
        return 0;
      }
      return code;
    }

    bool isErrorStatusCode(int statusCode) { return statusCode >= 400 && statusCode < 600; }

    bool isDeletedStatusCode(int statusCode) { return statusCode == 404 || statusCode == 410; }

    SyncFailure syncFailureFromSubStatus(int statusCode) {
      if (statusCode == 401) {
        return SyncFailure::Authentication;
      }
      if (statusCode == 403) {
        return SyncFailure::AccessDenied;
      }
      if (statusCode >= 500 && statusCode < 600) {
        return SyncFailure::Server;
      }
      return SyncFailure::InvalidResponse;
    }

    // Keeps the first failure, letting a specific one replace a generic InvalidResponse.
    void mergeUnreadableFailure(SyncFailure& current, SyncFailure candidate) {
      if (current == SyncFailure::None
          || (current == SyncFailure::InvalidResponse && candidate != SyncFailure::InvalidResponse)) {
        current = candidate;
      }
    }

    void recordUnreadableFailure(SyncFailure& current, int statusCode) {
      mergeUnreadableFailure(current, syncFailureFromSubStatus(statusCode));
    }

    bool containsCalendarDataElement(const xmlNode* node) {
      if (node->type == XML_ELEMENT_NODE && localName(node) == "calendar-data") {
        return true;
      }
      for (const xmlNode* child = node->children; child != nullptr; child = child->next) {
        if (containsCalendarDataElement(child)) {
          return true;
        }
      }
      return false;
    }

    // First value of an iCalendar property (e.g. "UID", "SUMMARY") of the first VEVENT, for log messages.
    // Searching from BEGIN:VEVENT skips the DTSTART and RRULE lines of a preceding VTIMEZONE.
    std::string icsProperty(const std::string& ics, std::string_view name) {
      const std::size_t eventStart = ics.find("BEGIN:VEVENT");
      std::size_t pos = eventStart == std::string::npos ? 0 : eventStart;
      while ((pos = ics.find(name, pos)) != std::string::npos) {
        const bool lineStart = pos == 0 || ics[pos - 1] == '\n';
        const std::size_t after = pos + name.size();
        if (lineStart && after < ics.size() && (ics[after] == ':' || ics[after] == ';')) {
          const std::size_t colon = ics.find(':', after);
          const std::size_t eol = ics.find_first_of("\r\n", colon);
          if (colon == std::string::npos) {
            return {};
          }
          return ics.substr(colon + 1, eol == std::string::npos ? std::string::npos : eol - colon - 1);
        }
        pos = after;
      }
      return {};
    }

    // Collect the text of every element whose local name is "calendar-data".
    // libxml2 stores the local name in node->name; the namespace prefix lives in node->ns.
    void collectCalendarData(xmlNode* node, std::vector<std::string>& out) {
      if (node->type == XML_ELEMENT_NODE && localName(node) == "calendar-data") {
        std::string content = nodeText(node);
        if (hasNonWhitespace(content)) {
          out.push_back(std::move(content));
        }
      }
      for (xmlNode* child = node->children; child != nullptr; child = child->next) {
        collectCalendarData(child, out);
      }
    }

    struct ExtractedMultistatus {
      bool validXml = false;
      SyncFailure unreadableFailure = SyncFailure::None;
      std::vector<std::string> calendarDataBlocks;
      std::vector<std::string> missingHrefs;
      std::unordered_set<std::string> resolvedHrefKeys;
    };

    void collectResponses(
        xmlNode* node, std::string_view collectionPath, bool multiGetResponse, ExtractedMultistatus& out,
        std::unordered_set<std::string>& seenHrefKeys, bool& sawResponse
    ) {
      if (node->type == XML_ELEMENT_NODE && localName(node) == "response") {
        sawResponse = true;
        const std::size_t before = out.calendarDataBlocks.size();
        std::vector<std::string> responseHrefs;
        int responseStatus = 0;
        int calendarDataPropstatError = 0;
        int fallbackPropstatError = 0;
        bool sawPropstat = false;

        for (xmlNode* child = node->children; child != nullptr; child = child->next) {
          if (child->type != XML_ELEMENT_NODE) {
            continue;
          }
          const std::string_view name = localName(child);
          if (name == "href") {
            std::string href = trimWhitespace(nodeText(child));
            if (!href.empty()) {
              responseHrefs.push_back(std::move(href));
            }
          } else if (name == "status" && responseStatus == 0) {
            responseStatus = parseStatusCode(trimWhitespace(nodeText(child)));
          } else if (name == "propstat") {
            sawPropstat = true;
            int propstatStatus = 0;
            for (xmlNode* psChild = child->children; psChild != nullptr; psChild = psChild->next) {
              if (psChild->type == XML_ELEMENT_NODE && localName(psChild) == "status") {
                propstatStatus = parseStatusCode(trimWhitespace(nodeText(psChild)));
                break;
              }
            }
            if (isErrorStatusCode(propstatStatus)) {
              if (containsCalendarDataElement(child)) {
                if (calendarDataPropstatError == 0) {
                  calendarDataPropstatError = propstatStatus;
                }
              } else if (fallbackPropstatError == 0) {
                fallbackPropstatError = propstatStatus;
              }
            } else {
              collectCalendarData(child, out.calendarDataBlocks);
            }
          }
        }

        if (!sawPropstat && !isErrorStatusCode(responseStatus)) {
          collectCalendarData(node, out.calendarDataBlocks);
        }

        const bool gotCalendarData = out.calendarDataBlocks.size() > before;
        if (gotCalendarData) {
          if (multiGetResponse) {
            for (const std::string& href : responseHrefs) {
              out.resolvedHrefKeys.insert(hrefKey(href));
            }
          }
          return;
        }

        if (isDeletedStatusCode(responseStatus)) {
          // Response-level 404/410 confirms the resource itself no longer exists.
          if (multiGetResponse) {
            for (const std::string& href : responseHrefs) {
              out.resolvedHrefKeys.insert(hrefKey(href));
            }
          }
          return;
        }

        const bool allCollectionSelf =
            !responseHrefs.empty() && std::ranges::all_of(responseHrefs, [&](const std::string& href) {
              return !collectionPath.empty() && normalizedPath(href) == collectionPath;
            });
        if (allCollectionSelf) {
          // The collection's own entry (e.g. a 507 truncation notice) is not an event resource.
          return;
        }

        if (isErrorStatusCode(responseStatus)) {
          recordUnreadableFailure(out.unreadableFailure, responseStatus);
          return;
        }

        const int propstatError = calendarDataPropstatError != 0 ? calendarDataPropstatError : fallbackPropstatError;

        if (multiGetResponse) {
          // A requested resource left without calendar-data (and not confirmed deleted) makes the
          // snapshot incomplete; fail the calendar refresh so cached events are kept intact.
          recordUnreadableFailure(out.unreadableFailure, propstatError);
          return;
        }

        if (responseHrefs.empty() && isErrorStatusCode(propstatError)) {
          recordUnreadableFailure(out.unreadableFailure, propstatError);
          return;
        }

        for (std::string& href : responseHrefs) {
          const bool isCollectionSelf = !collectionPath.empty() && normalizedPath(href) == collectionPath;
          if (!isCollectionSelf && seenHrefKeys.insert(hrefKey(href)).second) {
            out.missingHrefs.push_back(std::move(href));
          }
        }
        return;
      }
      for (xmlNode* child = node->children; child != nullptr; child = child->next) {
        collectResponses(child, collectionPath, multiGetResponse, out, seenHrefKeys, sawResponse);
      }
    }

    ExtractedMultistatus
    extractMultistatus(std::string_view xmlBody, std::string_view collectionUrl, bool multiGetResponse) {
      ExtractedMultistatus out;
      xmlDocPtr doc = xmlReadMemory(
          xmlBody.data(), static_cast<int>(xmlBody.size()), "caldav.xml", nullptr,
          XML_PARSE_NONET | XML_PARSE_NOERROR | XML_PARSE_NOWARNING | XML_PARSE_RECOVER
      );
      if (doc == nullptr) {
        return out;
      }
      out.validXml = true;
      if (xmlNode* root = xmlDocGetRootElement(doc); root != nullptr) {
        std::unordered_set<std::string> seenHrefKeys;
        bool sawResponse = false;
        collectResponses(root, normalizedPath(collectionUrl), multiGetResponse, out, seenHrefKeys, sawResponse);
        if (!sawResponse) {
          collectCalendarData(root, out.calendarDataBlocks);
        }
      }
      xmlFreeDoc(doc);
      return out;
    }
  } // namespace

  struct CalDavClient::State : std::enable_shared_from_this<CalDavClient::State> {
    struct ParseRequest {
      std::vector<std::string> xmlBodies;
      std::vector<std::string> preloadedCalendarData;
      std::vector<std::string> requestedHrefs;
      CalDavAccount account;
      bool allowRedirectAuth = false;
      std::chrono::system_clock::time_point start;
      std::chrono::system_clock::time_point end;
      EventCallback callback;
    };

    struct MultiGetSession {
      CalDavAccount account;
      bool allowRedirectAuth = false;
      std::chrono::system_clock::time_point start;
      std::chrono::system_clock::time_point end;
      std::vector<std::string> preloadedCalendarData;
      std::vector<std::string> hrefs;
      std::size_t nextOffset = 0;
      std::vector<std::string> responseBodies;
      EventCallback callback;
    };

    explicit State(RequestFunction request)
        : m_request(std::move(request)), m_worker([this](const std::stop_token& stopToken) { workerLoop(stopToken); }) {
    }

    ~State() { stop(); }

    void issueRequest(HttpRequest request, ResponseCallback callback) {
      if (!accepting() || !m_request) {
        return;
      }
      m_request(std::move(request), std::move(callback));
    }

    bool enqueue(ParseRequest request) {
      {
        std::scoped_lock lock(m_mutex);
        if (m_stopping) {
          return false;
        }
        m_requests.push_back(std::move(request));
      }
      m_cv.notify_one();
      return true;
    }

    void deliver(EventCallback callback, SyncFailure failure, std::vector<CalendarEvent> events) {
      const std::weak_ptr<State> weak = weak_from_this();
      DeferredCall::callLater([weak, callback = std::move(callback), failure, events = std::move(events)] mutable {
        const auto state = weak.lock();
        if (!state || !state->accepting()) {
          return;
        }
        callback(failure, std::move(events));
      });
    }

    void scheduleMultiGet(std::shared_ptr<MultiGetSession> session) {
      const std::weak_ptr<State> weak = weak_from_this();
      DeferredCall::callLater([weak, session = std::move(session)] mutable {
        const auto state = weak.lock();
        if (!state || !state->accepting()) {
          return;
        }
        state->fetchNextMultiGetBatch(std::move(session));
      });
    }

    void stop() {
      m_worker.request_stop();
      {
        std::scoped_lock lock(m_mutex);
        m_stopping = true;
        m_requests.clear();
      }
      m_cv.notify_one();
      if (m_worker.joinable()) {
        m_worker.join();
      }
      m_request = nullptr;
    }

  private:
    bool accepting() const {
      std::scoped_lock lock(m_mutex);
      return !m_stopping;
    }

    void fetchNextMultiGetBatch(std::shared_ptr<MultiGetSession> session) {
      if (session->nextOffset >= session->hrefs.size()) {
        enqueue({
            .xmlBodies = std::move(session->responseBodies),
            .preloadedCalendarData = std::move(session->preloadedCalendarData),
            .requestedHrefs = std::move(session->hrefs),
            .account = std::move(session->account),
            .allowRedirectAuth = session->allowRedirectAuth,
            .start = session->start,
            .end = session->end,
            .callback = std::move(session->callback),
        });
        return;
      }

      const std::size_t batchCount = std::min(kMultiGetBatchSize, session->hrefs.size() - session->nextOffset);
      const std::span<const std::string> batch{session->hrefs.data() + session->nextOffset, batchCount};
      session->nextOffset += batchCount;

      HttpRequest req = makeReportRequest(session->account, buildMultiGetBody(batch), session->allowRedirectAuth);
      const std::weak_ptr<State> weak = weak_from_this();
      issueRequest(std::move(req), [weak, session = std::move(session)](HttpResponse resp) mutable {
        const auto state = weak.lock();
        if (!state || !state->accepting()) {
          return;
        }
        if (!resp.transportOk || (resp.status != 207 && resp.status != 200)) {
          kLog.warn(
              "caldav calendar-multiget REPORT for calendar '{}' failed http={}", session->account.calendarName,
              resp.status
          );
          state->deliver(std::move(session->callback), syncFailureFromResponse(resp), {});
          return;
        }
        session->responseBodies.push_back(std::move(resp.body));
        state->fetchNextMultiGetBatch(std::move(session));
      });
    }

    static std::pair<SyncFailure, std::vector<CalendarEvent>> parseCalendarDataBlocks(
        const std::vector<std::string>& calendarDataBlocks, const ParseRequest& request, std::stop_token stopToken
    ) {
      ICalParseControl control{.stopToken = std::move(stopToken)};

      std::vector<CalendarEvent> events;
      std::size_t skipped = 0;
      for (const std::string& ics : calendarDataBlocks) {
        ICalParseResult result = parseICalEvents(ics, request.start, request.end, control);
        if (result.status == ICalParseStatus::Cancelled) {
          return {SyncFailure::Cancelled, {}};
        }
        if (result.status == ICalParseStatus::InvalidCalendar) {
          // One unusable resource must not hide the whole collection: skip it and say why.
          ++skipped;
          const std::string uid = icsProperty(ics, "UID");
          kLog.warn("caldav calendar '{}': skipping invalid resource uid={}", request.account.calendarName, uid);
          kLog.debug(
              "caldav calendar '{}': skipped resource uid={} summary='{}' dtstart={} rrule={} status={} ({} bytes)",
              request.account.calendarName, uid, icsProperty(ics, "SUMMARY"), icsProperty(ics, "DTSTART"),
              icsProperty(ics, "RRULE"), icsProperty(ics, "STATUS"), ics.size()
          );
          continue;
        }
        if (result.status != ICalParseStatus::Complete) {
          if (result.status == ICalParseStatus::WorkBudgetExceeded) {
            kLog.warn(
                "caldav calendar '{}': recurrence work budget exceeded at event uid={}", request.account.calendarName,
                icsProperty(ics, "UID")
            );
          }
          return {SyncFailure::InvalidResponse, {}};
        }
        for (CalendarEvent& event : result.events) {
          event.calendarName = request.account.calendarName;
          if (event.colorHex.empty() && !request.account.color.empty()) {
            event.colorHex = request.account.color;
          }
          events.push_back(std::move(event));
        }
      }
      if (!calendarDataBlocks.empty() && skipped == calendarDataBlocks.size()) {
        // Nothing usable at all: report a failed refresh instead of an empty calendar, matching the
        // InvalidCalendar contract of parseICalEvents().
        kLog.warn(
            "caldav calendar '{}': all {} resource(s) were invalid; reporting the calendar as failed",
            request.account.calendarName, calendarDataBlocks.size()
        );
        return {SyncFailure::InvalidResponse, {}};
      }
      kLog.debug(
          "caldav calendar '{}': {} resource(s), {} event(s), {} skipped", request.account.calendarName,
          calendarDataBlocks.size(), events.size(), skipped
      );
      return {SyncFailure::None, std::move(events)};
    }

    void processRequest(ParseRequest request, const std::stop_token& stopToken) {
      std::vector<std::string> calendarDataBlocks = std::move(request.preloadedCalendarData);
      std::vector<std::string> missingHrefs;
      std::unordered_set<std::string> resolvedHrefKeys;
      SyncFailure unreadableFailure = SyncFailure::None;
      // Multiget responses never yield missing hrefs, so the fallback cannot loop.
      const bool multiGetResponse = !request.requestedHrefs.empty();

      for (const std::string& xmlBody : request.xmlBodies) {
        ExtractedMultistatus extracted = extractMultistatus(xmlBody, request.account.url, multiGetResponse);
        if (!extracted.validXml) {
          kLog.warn("caldav response XML parse error");
          deliver(std::move(request.callback), SyncFailure::InvalidResponse, {});
          return;
        }
        mergeUnreadableFailure(unreadableFailure, extracted.unreadableFailure);
        calendarDataBlocks.insert(
            calendarDataBlocks.end(), std::make_move_iterator(extracted.calendarDataBlocks.begin()),
            std::make_move_iterator(extracted.calendarDataBlocks.end())
        );
        missingHrefs.insert(
            missingHrefs.end(), std::make_move_iterator(extracted.missingHrefs.begin()),
            std::make_move_iterator(extracted.missingHrefs.end())
        );
        if (multiGetResponse) {
          resolvedHrefKeys.merge(extracted.resolvedHrefKeys);
        }
      }

      if (stopToken.stop_requested()) {
        return;
      }

      if (multiGetResponse) {
        std::size_t unresolvedCount = 0;
        for (const std::string& href : request.requestedHrefs) {
          if (!resolvedHrefKeys.contains(hrefKey(href))) {
            ++unresolvedCount;
          }
        }
        if (unreadableFailure != SyncFailure::None || unresolvedCount > 0) {
          const SyncFailure failure =
              unreadableFailure != SyncFailure::None ? unreadableFailure : SyncFailure::InvalidResponse;
          kLog.warn(
              "caldav calendar '{}': calendar-multiget left {} of {} requested resource(s) unreadable; "
              "failing refresh to preserve cached events",
              request.account.calendarName, unresolvedCount, request.requestedHrefs.size()
          );
          deliver(std::move(request.callback), failure, {});
          return;
        }
      } else if (unreadableFailure != SyncFailure::None) {
        kLog.warn(
            "caldav calendar '{}': calendar-query reported an unreadable resource; failing refresh",
            request.account.calendarName
        );
        deliver(std::move(request.callback), unreadableFailure, {});
        return;
      }

      if (!missingHrefs.empty()) {
        kLog.debug(
            "caldav calendar '{}': {} resource(s) omitted calendar-data; fetching via calendar-multiget",
            request.account.calendarName, missingHrefs.size()
        );
        auto session = std::make_shared<MultiGetSession>();
        session->account = std::move(request.account);
        session->allowRedirectAuth = request.allowRedirectAuth;
        session->start = request.start;
        session->end = request.end;
        session->preloadedCalendarData = std::move(calendarDataBlocks);
        session->hrefs = std::move(missingHrefs);
        session->callback = std::move(request.callback);
        scheduleMultiGet(std::move(session));
        return;
      }

      auto [failure, events] = parseCalendarDataBlocks(calendarDataBlocks, request, stopToken);
      if (stopToken.stop_requested()) {
        return;
      }
      deliver(std::move(request.callback), failure, std::move(events));
    }

    void workerLoop(const std::stop_token& stopToken) {
      while (true) {
        ParseRequest request;
        {
          std::unique_lock lock(m_mutex);
          m_cv.wait(lock, [this] { return m_stopping || !m_requests.empty(); });
          if (m_stopping) {
            return;
          }
          request = std::move(m_requests.front());
          m_requests.pop_front();
        }

        processRequest(std::move(request), stopToken);
      }
    }

    RequestFunction m_request;
    mutable std::mutex m_mutex;
    std::condition_variable m_cv;
    std::deque<ParseRequest> m_requests;
    bool m_stopping = false;
    std::jthread m_worker;
  };

  CalDavClient::CalDavClient(HttpClient& http)
      : CalDavClient([&http](HttpRequest request, ResponseCallback callback) {
          http.request(std::move(request), std::move(callback));
        }) {}

  CalDavClient::CalDavClient(RequestFunction request) : m_state(std::make_shared<State>(std::move(request))) {}

  CalDavClient::~CalDavClient() {
    if (m_state) {
      m_state->stop();
      m_state.reset();
    }
  }

  void CalDavClient::fetchEvents(
      const CalDavAccount& account, std::chrono::system_clock::time_point start,
      std::chrono::system_clock::time_point end, bool allowRedirectAuth, EventCallback cb
  ) {
    HttpRequest req = makeReportRequest(account, buildReportBody(start, end), allowRedirectAuth);
    const std::weak_ptr<State> weak = m_state;
    m_state->issueRequest(
        std::move(req),
        [weak, cb = std::move(cb), accountCopy = account, allowRedirectAuth, start, end](HttpResponse resp) mutable {
          const auto state = weak.lock();
          if (!state) {
            return;
          }
          if (!resp.transportOk || (resp.status != 207 && resp.status != 200)) {
            kLog.warn("caldav REPORT for calendar '{}' failed http={}", accountCopy.calendarName, resp.status);
            state->deliver(std::move(cb), syncFailureFromResponse(resp), {});
            return;
          }
          state->enqueue({
              .xmlBodies = {std::move(resp.body)},
              .preloadedCalendarData = {},
              .requestedHrefs = {},
              .account = std::move(accountCopy),
              .allowRedirectAuth = allowRedirectAuth,
              .start = start,
              .end = end,
              .callback = std::move(cb),
          });
        }
    );
  }

} // namespace calendar
