#include "calendar/caldav_client.h"
#include "core/deferred_call.h"
#include "tests/test_check.h"

#include <chrono>
#include <functional>
#include <optional>
#include <string>
#include <thread>

namespace {

  using namespace std::chrono;

  system_clock::time_point utc(int y, int mo, int d) {
    return sys_days{year{y} / month{static_cast<unsigned>(mo)} / day{static_cast<unsigned>(d)}};
  }

  bool drainUntil(const std::function<bool()>& predicate) {
    const auto deadline = steady_clock::now() + seconds{15};
    while (steady_clock::now() < deadline) {
      for (auto& callback : DeferredCall::takePending()) {
        callback();
      }
      if (predicate()) {
        return true;
      }
      std::this_thread::sleep_for(milliseconds{5});
    }
    return false;
  }

} // namespace

int main() {
  const std::thread::id mainThread = std::this_thread::get_id();
  const std::string responsePrefix = "<?xml version=\"1.0\" encoding=\"utf-8\"?>"
                                     "<D:multistatus xmlns:D=\"DAV:\" xmlns:C=\"urn:ietf:params:xml:ns:caldav\">"
                                     "<D:response><D:propstat><D:prop><C:calendar-data><![CDATA["
                                     "BEGIN:VCALENDAR\r\n";
  const std::string responseSuffix = "END:VCALENDAR\r\n"
                                     "]]></C:calendar-data></D:prop></D:propstat></D:response></D:multistatus>";
  const std::string normalBody = responsePrefix
      + "BEGIN:VEVENT\r\nUID:normal\r\nDTSTART:20240101T000000Z\r\n"
        "DTEND:20240101T000001Z\r\nRRULE:FREQ=DAILY;COUNT=3\r\nEND:VEVENT\r\n"
      + responseSuffix;
  const std::string expensiveBody = responsePrefix
      + "BEGIN:VEVENT\r\nUID:counted\r\nDTSTART:20200101T000000Z\r\n"
        "DTEND:20200101T000001Z\r\nRRULE:FREQ=SECONDLY;COUNT=10000000\r\nEND:VEVENT\r\n"
      + responseSuffix;

  // A resource with an unparseable line and no occurrence inside the window is reported as
  // InvalidCalendar. It must be skipped without dropping the other resources of the collection.
  const std::string mixedBody = "<?xml version=\"1.0\" encoding=\"utf-8\"?>"
                                "<D:multistatus xmlns:D=\"DAV:\" xmlns:C=\"urn:ietf:params:xml:ns:caldav\">"
                                "<D:response><D:propstat><D:prop><C:calendar-data><![CDATA["
                                "BEGIN:VCALENDAR\r\nBEGIN:VEVENT\r\nUID:outside\r\nDTSTART:20240301T170000Z\r\n"
                                "DTEND:20240301T180000Z\r\nRRULE:FREQ=WEEKLY;UNTIL=20240301T225959Z\r\n"
                                "this line is not iCalendar\r\nEND:VEVENT\r\nEND:VCALENDAR\r\n"
                                "]]></C:calendar-data></D:prop></D:propstat></D:response>"
                                "<D:response><D:propstat><D:prop><C:calendar-data><![CDATA["
                                "BEGIN:VCALENDAR\r\nBEGIN:VEVENT\r\nUID:inside\r\nDTSTART:20240110T000000Z\r\n"
                                "DTEND:20240110T010000Z\r\nEND:VEVENT\r\nEND:VCALENDAR\r\n"
                                "]]></C:calendar-data></D:prop></D:propstat></D:response></D:multistatus>";

  // A collection made only of invalid resources must still be reported as a failed refresh.
  const std::string allInvalidBody = "<?xml version=\"1.0\" encoding=\"utf-8\"?>"
                                     "<D:multistatus xmlns:D=\"DAV:\" xmlns:C=\"urn:ietf:params:xml:ns:caldav\">"
                                     "<D:response><D:propstat><D:prop><C:calendar-data><![CDATA["
                                     "BEGIN:VCALENDAR\r\nBEGIN:VEVENT\r\nUID:outside\r\nDTSTART:20240301T170000Z\r\n"
                                     "DTEND:20240301T180000Z\r\nRRULE:FREQ=WEEKLY;UNTIL=20240301T225959Z\r\n"
                                     "this line is not iCalendar\r\nEND:VEVENT\r\nEND:VCALENDAR\r\n"
                                     "]]></C:calendar-data></D:prop></D:propstat></D:response></D:multistatus>";

  calendar::CalDavAccount account;
  account.url = "https://example.test/calendar";
  account.calendarName = "Test";
  account.color = "#123456";

  bool requestIssued = false;
  bool completed = false;
  bool completionOk = false;
  bool completionOnMainThread = false;
  std::size_t eventCount = 0;
  calendar::CalDavClient client{[&](const HttpRequest&, const calendar::CalDavClient::ResponseCallback& callback) {
    requestIssued = true;
    callback(HttpResponse{.transportOk = true, .status = 207, .body = normalBody});
  }};

  client.fetchEvents(
      account, utc(2024, 1, 1), utc(2024, 2, 1), false,
      [&](calendar::SyncFailure failure, const std::vector<CalendarEvent>& events) {
        completionOk = failure == calendar::SyncFailure::None;
        completionOnMainThread = std::this_thread::get_id() == mainThread;
        eventCount = events.size();
        completed = true;
      }
  );

  TEST_CHECK(requestIssued);
  TEST_CHECK(!completed);
  TEST_CHECK(drainUntil([&] { return completed; }));
  TEST_CHECK(completionOk);
  TEST_CHECK(completionOnMainThread);
  TEST_CHECK(eventCount == 3);

  bool mixedCompleted = false;
  bool mixedOk = false;
  std::size_t mixedCount = 0;
  calendar::CalDavClient mixedClient{[&](const HttpRequest&, const calendar::CalDavClient::ResponseCallback& callback) {
    callback(HttpResponse{.transportOk = true, .status = 207, .body = mixedBody});
  }};
  mixedClient.fetchEvents(
      account, utc(2024, 1, 1), utc(2024, 2, 1), false, [&](calendar::SyncFailure failure, const auto& events) {
        mixedOk = failure == calendar::SyncFailure::None;
        mixedCount = events.size();
        mixedCompleted = true;
      }
  );
  TEST_CHECK(drainUntil([&] { return mixedCompleted; }));
  TEST_CHECK(mixedOk);
  TEST_CHECK(mixedCount == 1);

  bool allInvalidCompleted = false;
  bool allInvalidOk = true;
  calendar::CalDavClient allInvalidClient{[&](const HttpRequest&,
                                              const calendar::CalDavClient::ResponseCallback& callback) {
    callback(HttpResponse{.transportOk = true, .status = 207, .body = allInvalidBody});
  }};
  allInvalidClient.fetchEvents(
      account, utc(2024, 1, 1), utc(2024, 2, 1), false, [&](calendar::SyncFailure failure, const auto&) {
        allInvalidOk = failure == calendar::SyncFailure::None;
        allInvalidCompleted = true;
      }
  );
  TEST_CHECK(drainUntil([&] { return allInvalidCompleted; }));
  TEST_CHECK(!allInvalidOk);

  bool expensiveCompleted = false;
  bool expensiveOk = true;
  calendar::CalDavClient limitedClient{[&](const HttpRequest&,
                                           const calendar::CalDavClient::ResponseCallback& callback) {
    callback(HttpResponse{.transportOk = true, .status = 207, .body = expensiveBody});
  }};
  const auto beforeLimitedFetch = steady_clock::now();
  limitedClient.fetchEvents(
      account, utc(2024, 1, 1), utc(2026, 1, 1), false, [&](calendar::SyncFailure failure, const auto&) {
        expensiveOk = failure == calendar::SyncFailure::None;
        expensiveCompleted = true;
      }
  );
  TEST_CHECK(drainUntil([&] { return expensiveCompleted; }));
  TEST_CHECK(steady_clock::now() - beforeLimitedFetch < seconds{2});
  TEST_CHECK(!expensiveOk);

  // A failed request reports why.
  const auto failureOf = [&](HttpResponse response) {
    std::optional<calendar::SyncFailure> reported;
    calendar::CalDavClient failingClient{
        [&](const HttpRequest&, const calendar::CalDavClient::ResponseCallback& callback) { callback(response); }
    };
    failingClient.fetchEvents(
        account, utc(2024, 1, 1), utc(2024, 2, 1), false, [&](calendar::SyncFailure f, const auto&) { reported = f; }
    );
    drainUntil([&] { return reported.has_value(); });
    return reported;
  };
  TEST_CHECK(failureOf(HttpResponse{.transportOk = true, .status = 401}) == calendar::SyncFailure::Authentication);
  TEST_CHECK(failureOf(HttpResponse{.transportOk = true, .status = 404}) == calendar::SyncFailure::NotFound);
  TEST_CHECK(failureOf(HttpResponse{.transportOk = true, .status = 503}) == calendar::SyncFailure::Server);
  TEST_CHECK(failureOf(HttpResponse{.transportOk = false, .timedOut = true}) == calendar::SyncFailure::Timeout);
  TEST_CHECK(failureOf(HttpResponse{.transportOk = false}) == calendar::SyncFailure::Network);
  TEST_CHECK(
      failureOf(HttpResponse{.transportOk = true, .status = 207, .body = ""}) == calendar::SyncFailure::InvalidResponse
  );

  const auto beforeDestroy = steady_clock::now();
  {
    calendar::CalDavClient stoppingClient{[&](const HttpRequest&,
                                              const calendar::CalDavClient::ResponseCallback& callback) {
      callback(HttpResponse{.transportOk = true, .status = 207, .body = expensiveBody});
    }};
    stoppingClient.fetchEvents(
        account, utc(2024, 1, 1), utc(2026, 1, 1), false, [](calendar::SyncFailure, const auto&) {}
    );
    std::this_thread::sleep_for(milliseconds{20});
  }
  TEST_CHECK(steady_clock::now() - beforeDestroy < milliseconds{500});

  // Servers such as Feishu/Lark return matching hrefs in calendar-query with empty/404
  // calendar-data, expecting a follow-up calendar-multiget REPORT for those hrefs.
  {
    const std::string queryOmittedBody =
        "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
        "<D:multistatus xmlns:D=\"DAV:\" xmlns:C=\"urn:ietf:params:xml:ns:caldav\">"
        "<D:response><D:href>/calendar/</D:href><D:propstat><D:prop><C:calendar-data/></D:prop>"
        "<D:status>HTTP/1.1 404 Not Found</D:status></D:propstat></D:response>"
        "<D:response><D:href>/calendar/ev1.ics</D:href><D:propstat><D:prop><C:calendar-data/></D:prop>"
        "<D:status>HTTP/1.1 404 Not Found</D:status></D:propstat></D:response>"
        "<D:response><D:href>/calendar/ev1.ics</D:href><D:propstat><D:prop><C:calendar-data/></D:prop>"
        "<D:status>HTTP/1.1 404 Not Found</D:status></D:propstat></D:response>"
        "<D:response><D:href>/calendar/a&amp;b.ics</D:href><D:propstat><D:prop><C:calendar-data/></D:prop>"
        "<D:status>HTTP/1.1 404 Not Found</D:status></D:propstat></D:response>"
        "<D:response><D:href>/calendar/gone.ics</D:href><D:status>HTTP/1.1 404 Not Found</D:status></D:response>"
        "</D:multistatus>";
    const std::string multiGetBody =
        "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
        "<D:multistatus xmlns:D=\"DAV:\" xmlns:C=\"urn:ietf:params:xml:ns:caldav\">"
        "<D:response><D:href>/calendar/ev1.ics</D:href><D:propstat><D:prop><C:calendar-data><![CDATA["
        "BEGIN:VCALENDAR\r\nBEGIN:VEVENT\r\nUID:ev1\r\nSUMMARY:First\r\n"
        "DTSTART:20240105T090000Z\r\nDTEND:20240105T100000Z\r\nEND:VEVENT\r\nEND:VCALENDAR\r\n"
        "]]></C:calendar-data></D:prop><D:status>HTTP/1.1 200 OK</D:status></D:propstat></D:response>"
        "<D:response><D:href>/calendar/a&amp;b.ics</D:href><D:propstat><D:prop><C:calendar-data><![CDATA["
        "BEGIN:VCALENDAR\r\nBEGIN:VEVENT\r\nUID:ev2\r\nSUMMARY:Second\r\n"
        "DTSTART:20240106T090000Z\r\nDTEND:20240106T100000Z\r\nEND:VEVENT\r\nEND:VCALENDAR\r\n"
        "]]></C:calendar-data></D:prop><D:status>HTTP/1.1 200 OK</D:status></D:propstat></D:response>"
        "</D:multistatus>";

    std::vector<HttpRequest> sent;
    bool mgCompleted = false;
    bool mgOk = false;
    bool mgOnMainThread = false;
    std::vector<CalendarEvent> mgEvents;

    calendar::CalDavClient mgClient{[&](const HttpRequest& req,
                                        const calendar::CalDavClient::ResponseCallback& callback) {
      sent.push_back(req);
      if (sent.size() == 1) {
        callback(HttpResponse{.transportOk = true, .status = 207, .body = queryOmittedBody});
      } else {
        callback(HttpResponse{.transportOk = true, .status = 207, .body = multiGetBody});
      }
    }};

    mgClient.fetchEvents(
        account, utc(2024, 1, 1), utc(2024, 2, 1), true,
        [&](calendar::SyncFailure failure, std::vector<CalendarEvent> events) {
          mgOk = failure == calendar::SyncFailure::None;
          mgOnMainThread = std::this_thread::get_id() == mainThread;
          mgEvents = std::move(events);
          mgCompleted = true;
        }
    );

    TEST_CHECK(drainUntil([&] { return mgCompleted; }));
    TEST_CHECK(mgOk);
    TEST_CHECK(mgOnMainThread);
    TEST_CHECK(sent.size() == 2);
    TEST_CHECK(sent[0].body.contains("calendar-query"));
    TEST_CHECK(sent[1].method == "REPORT");
    TEST_CHECK(sent[1].url == account.url);
    TEST_CHECK(sent[1].allowRedirectAuth);
    TEST_CHECK(sent[1].body.contains("calendar-multiget"));
    TEST_CHECK(sent[1].body.contains("<D:href>/calendar/ev1.ics</D:href>"));
    TEST_CHECK(sent[1].body.contains("<D:href>/calendar/a&amp;b.ics</D:href>"));
    TEST_CHECK(!sent[1].body.contains("<D:href>/calendar/</D:href>"));
    TEST_CHECK(!sent[1].body.contains("gone.ics"));
    // Duplicate href must only be requested once.
    const std::size_t firstPos = sent[1].body.find("/calendar/ev1.ics");
    TEST_CHECK(sent[1].body.find("/calendar/ev1.ics", firstPos + 1) == std::string::npos);
    TEST_CHECK(mgEvents.size() == 2);
  }

  // Partial inline responses keep inline calendar-data and only multiget the omitted hrefs.
  {
    const std::string partialQueryBody =
        "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
        "<D:multistatus xmlns:D=\"DAV:\" xmlns:C=\"urn:ietf:params:xml:ns:caldav\">"
        "<D:response><D:href>/calendar/inline.ics</D:href><D:propstat><D:prop><C:calendar-data><![CDATA["
        "BEGIN:VCALENDAR\r\nBEGIN:VEVENT\r\nUID:inline\r\n"
        "DTSTART:20240105T090000Z\r\nDTEND:20240105T100000Z\r\nEND:VEVENT\r\nEND:VCALENDAR\r\n"
        "]]></C:calendar-data></D:prop></D:propstat></D:response>"
        "<D:response><D:href>/calendar/deferred.ics</D:href><D:propstat><D:prop><C:calendar-data/></D:prop>"
        "<D:status>HTTP/1.1 404 Not Found</D:status></D:propstat></D:response>"
        "</D:multistatus>";
    const std::string deferredMultiGetBody =
        "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
        "<D:multistatus xmlns:D=\"DAV:\" xmlns:C=\"urn:ietf:params:xml:ns:caldav\">"
        "<D:response><D:href>/calendar/deferred.ics</D:href><D:propstat><D:prop><C:calendar-data><![CDATA["
        "BEGIN:VCALENDAR\r\nBEGIN:VEVENT\r\nUID:deferred\r\n"
        "DTSTART:20240106T090000Z\r\nDTEND:20240106T100000Z\r\nEND:VEVENT\r\nEND:VCALENDAR\r\n"
        "]]></C:calendar-data></D:prop></D:propstat></D:response>"
        "</D:multistatus>";

    std::vector<HttpRequest> sent;
    bool partialDone = false;
    std::size_t partialCount = 0;
    calendar::CalDavClient partialClient{[&](const HttpRequest& req,
                                             const calendar::CalDavClient::ResponseCallback& callback) {
      sent.push_back(req);
      callback(
          HttpResponse{
              .transportOk = true, .status = 207, .body = sent.size() == 1 ? partialQueryBody : deferredMultiGetBody
          }
      );
    }};
    partialClient.fetchEvents(
        account, utc(2024, 1, 1), utc(2024, 2, 1), false, [&](calendar::SyncFailure failure, const auto& events) {
          TEST_CHECK(failure == calendar::SyncFailure::None);
          partialCount = events.size();
          partialDone = true;
        }
    );
    TEST_CHECK(drainUntil([&] { return partialDone; }));
    TEST_CHECK(sent.size() == 2);
    TEST_CHECK(!sent[1].body.contains("inline.ics"));
    TEST_CHECK(sent[1].body.contains("deferred.ics"));
    TEST_CHECK(partialCount == 2);
  }

  // Large href lists are chunked across multiple calendar-multiget requests.
  {
    std::string manyQueryBody = "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
                                "<D:multistatus xmlns:D=\"DAV:\" xmlns:C=\"urn:ietf:params:xml:ns:caldav\">";
    for (int i = 0; i < 55; ++i) {
      manyQueryBody += "<D:response><D:href>/calendar/e";
      manyQueryBody += std::to_string(i);
      manyQueryBody += ".ics</D:href><D:propstat><D:prop><C:calendar-data/></D:prop>"
                       "<D:status>HTTP/1.1 404 Not Found</D:status></D:propstat></D:response>";
    }
    manyQueryBody += "</D:multistatus>";

    std::size_t requestCount = 0;
    bool batchDone = false;
    std::size_t batchEventCount = 0;
    calendar::CalDavClient batchClient{[&](const HttpRequest& req,
                                           const calendar::CalDavClient::ResponseCallback& callback) {
      ++requestCount;
      if (requestCount == 1) {
        callback(HttpResponse{.transportOk = true, .status = 207, .body = manyQueryBody});
        return;
      }
      std::string resp = "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
                         "<D:multistatus xmlns:D=\"DAV:\" xmlns:C=\"urn:ietf:params:xml:ns:caldav\">";
      std::size_t pos = 0;
      while ((pos = req.body.find("<D:href>", pos)) != std::string::npos) {
        const std::size_t endPos = req.body.find("</D:href>", pos);
        const std::string href = req.body.substr(pos + 8, endPos - (pos + 8));
        resp += "<D:response><D:href>";
        resp += href;
        resp += "</D:href><D:propstat><D:prop><C:calendar-data><![CDATA["
                "BEGIN:VCALENDAR\r\nBEGIN:VEVENT\r\nUID:";
        resp += href;
        resp += "\r\nDTSTART:20240110T090000Z\r\nDTEND:20240110T100000Z\r\nEND:VEVENT\r\nEND:VCALENDAR\r\n"
                "]]></C:calendar-data></D:prop></D:propstat></D:response>";
        pos = endPos;
      }
      resp += "</D:multistatus>";
      callback(HttpResponse{.transportOk = true, .status = 207, .body = std::move(resp)});
    }};
    batchClient.fetchEvents(
        account, utc(2024, 1, 1), utc(2024, 2, 1), false, [&](calendar::SyncFailure failure, const auto& events) {
          TEST_CHECK(failure == calendar::SyncFailure::None);
          batchEventCount = events.size();
          batchDone = true;
        }
    );
    TEST_CHECK(drainUntil([&] { return batchDone; }));
    TEST_CHECK(requestCount == 3); // 1 calendar-query + 2 calendar-multiget batches (50 + 5)
    TEST_CHECK(batchEventCount == 55);
  }

  // A failed calendar-multiget reports the failure; an empty calendar-multiget does not loop.
  {
    const std::string omittedOne =
        "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
        "<D:multistatus xmlns:D=\"DAV:\" xmlns:C=\"urn:ietf:params:xml:ns:caldav\">"
        "<D:response><D:href>/calendar/ev1.ics</D:href><D:propstat><D:prop><C:calendar-data/></D:prop>"
        "<D:status>HTTP/1.1 404 Not Found</D:status></D:propstat></D:response>"
        "</D:multistatus>";

    std::size_t failReqs = 0;
    std::optional<calendar::SyncFailure> mgFailure;
    calendar::CalDavClient mgFailClient{[&](const HttpRequest&,
                                            const calendar::CalDavClient::ResponseCallback& callback) {
      ++failReqs;
      if (failReqs == 1) {
        callback(HttpResponse{.transportOk = true, .status = 207, .body = omittedOne});
      } else {
        callback(HttpResponse{.transportOk = true, .status = 503});
      }
    }};
    mgFailClient.fetchEvents(
        account, utc(2024, 1, 1), utc(2024, 2, 1), false, [&](calendar::SyncFailure f, const auto&) { mgFailure = f; }
    );
    TEST_CHECK(drainUntil([&] { return mgFailure.has_value(); }));
    TEST_CHECK(failReqs == 2);
    TEST_CHECK(*mgFailure == calendar::SyncFailure::Server);

    std::size_t emptyReqs = 0;
    bool emptyDone = false;
    std::size_t emptyCount = 99;
    calendar::CalDavClient mgEmptyClient{[&](const HttpRequest&,
                                             const calendar::CalDavClient::ResponseCallback& callback) {
      ++emptyReqs;
      callback(HttpResponse{.transportOk = true, .status = 207, .body = omittedOne});
    }};
    mgEmptyClient.fetchEvents(
        account, utc(2024, 1, 1), utc(2024, 2, 1), false, [&](calendar::SyncFailure f, const auto& events) {
          TEST_CHECK(f == calendar::SyncFailure::None);
          emptyCount = events.size();
          emptyDone = true;
        }
    );
    TEST_CHECK(drainUntil([&] { return emptyDone; }));
    TEST_CHECK(emptyReqs == 2);
    TEST_CHECK(emptyCount == 0);
  }

  return 0;
}
