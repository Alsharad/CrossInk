#include "BookOrbitStats.h"

#include <ArduinoJson.h>
#include <KOReaderCredentialStore.h>
#include <Logging.h>
#include <MD5Builder.h>
#include <Memory.h>
#include <ObfuscationUtils.h>
#include <SecureHttpClient.h>
#include <strings.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>

#include "CrossPointSettings.h"
#include "activities/reader/ReadingStatsUtils.h"
#include "sync/SyncFiles.h"

namespace {
using Result = BookOrbitStats::Result;

constexpr char SESSION_PATH[] = "/.crosspoint/bookorbit_session.bin";
constexpr char BOOK_FILE[] = "/bookorbit.bin";
constexpr uint8_t FILE_VERSION = 1;
// The access token lasts 15 minutes; renew a minute early.
constexpr unsigned long ACCESS_TOKEN_MS = 14UL * 60 * 1000;
// Reading days are fetched for the streak window; totals and charts cover ten years (the server's maximum).
constexpr int ALL_TIME_DAYS = 3650;
constexpr int SESSION_PAGE_SIZE = 100;
// Charts use at most this many of a book's newest sessions; its totals always cover all of them.
constexpr int MAX_SESSION_PAGES = 5;
// The match check files unknown books under this device in BookOrbit, like the plugin's reading sessions.
constexpr char DEVICE_ID[] = "crosspoint-reader";

// Lives across syncs until the next restart, so a Sync Books pass logs in once.
std::string s_accessToken;
std::string s_accessAccount;
unsigned long s_accessSince = 0;

struct GlobalSnapshot {
  uint32_t sessions = 0;
  uint32_t seconds = 0;
  uint32_t completedBooks = 0;
  std::array<uint32_t, READING_TIME_BUCKET_COUNT> timeOfDay{};
  std::array<uint32_t, READING_DAY_OF_WEEK_COUNT> dayOfWeek{};
  uint32_t anchorDay = 0;  // the reader's date at the fetch
  std::array<uint8_t, READING_HISTORY_BYTES> history{};
  std::array<uint32_t, 7> lastDays{};  // seconds read on anchorDay-6 .. anchorDay
};

struct BookSnapshot {
  char document[33]{};
  uint32_t bookId = 0;
  uint32_t sessions = 0;
  uint32_t seconds = 0;
  std::array<uint32_t, READING_TIME_BUCKET_COUNT> timeOfDay{};
  std::array<uint32_t, READING_DAY_OF_WEEK_COUNT> dayOfWeek{};
  ReadingStatsDate started;
  ReadingStatsDate finished;
  bool completed = false;
  float progressPercent = -1.0f;
};

// Snapshots belong to one server and website account.
std::string accountKey() {
  MD5Builder md5;
  md5.begin();
  md5.add(KOREADER_STORE.getBookOrbitApiUrl().c_str());
  md5.add("\n");
  md5.add(KOREADER_STORE.getBookOrbitUsername().c_str());
  md5.calculate();
  return md5.toString().c_str();
}

std::string globalPath() { return "/.crosspoint/bookorbit_stats_" + accountKey() + ".bin"; }

// "YYYY-MM-DD", alone or at the start of an ISO timestamp.
bool parseDate(const char* text, ReadingStatsDate& date) {
  unsigned year = 0, month = 0, day = 0;
  if (!text || sscanf(text, "%4u-%2u-%2u", &year, &month, &day) != 3) return false;
  date = {static_cast<uint16_t>(year), static_cast<uint8_t>(month), static_cast<uint8_t>(day)};
  return date.isValid();
}

// A UTC "YYYY-MM-DDTHH:MM:SS…Z" timestamp in the reader's time zone.
bool parseLocalTime(const char* text, ReadingStatsDateTime& local) {
  ReadingStatsDate date;
  unsigned hour = 0, minute = 0, second = 0;
  if (!parseDate(text, date) || strlen(text) < 19 || sscanf(text + 11, "%2u:%2u:%2u", &hour, &minute, &second) != 3 ||
      hour > 23 || minute > 59 || second > 59)
    return false;
  const int offsetMinutes = (static_cast<int>(SETTINGS.clockUtcOffsetQ) - 48) * 15;
  int minutes = static_cast<int>(hour * 60 + minute) + offsetMinutes;
  int dayShift = 0;
  while (minutes < 0) minutes += 24 * 60, --dayShift;
  while (minutes >= 24 * 60) minutes -= 24 * 60, ++dayShift;
  addDaysToReadingStatsDate(date, dayShift);
  local.date = date;
  local.hour = static_cast<uint8_t>(minutes / 60);
  local.minute = static_cast<uint8_t>(minutes % 60);
  local.second = static_cast<uint8_t>(second);
  return local.isValid();
}

// Calls `fn` with each element of a top-level JSON array, as its own text.
template <typename Fn>
bool forEachArrayElement(char* json, Fn fn) {
  char* p = json;
  while (*p == ' ' || *p == '\n' || *p == '\r' || *p == '\t') ++p;
  if (*p != '[') return false;
  int depth = 0;
  bool inString = false;
  char* start = nullptr;
  for (++p; *p; ++p) {
    const char c = *p;
    if (inString) {
      if (c == '\\' && p[1])
        ++p;
      else if (c == '"')
        inString = false;
      continue;
    }
    if (c == '"') {
      inString = true;
    } else if (c == '{' || c == '[') {
      if (depth++ == 0) start = p;
    } else if (c == '}' || c == ']') {
      if (depth == 0) return c == ']';
      if (--depth == 0) {
        const char saved = p[1];
        p[1] = '\0';
        const bool ok = fn(start);
        p[1] = saved;
        if (!ok) return false;
      }
    }
  }
  return false;
}

class ApiClient {
 public:
  ApiClient() : buffer(psramHeapAvailable() ? makePsramByteBufferNoThrow(PSRAM_CAPACITY) : HeapByteBuffer{}) {
    capacity = buffer ? PSRAM_CAPACITY : HEAP_CAPACITY;
    if (!buffer) buffer = makeHeapByteBufferNoThrow(HEAP_CAPACITY);
  }
  ~ApiClient() { http.end(); }
  bool ready() const { return buffer != nullptr; }
  char* body() { return reinterpret_cast<char*>(buffer.get()); }

  // Website API request with the access token (renewed or logged in as needed).
  Result api(const char* method, const std::string& path, const std::string& payload = {}) {
    const Result access = ensureAccess();
    if (access != Result::Ok) return access;
    Result result = send(method, KOREADER_STORE.getBookOrbitApiUrl() + path, payload, Auth::Bearer);
    if (result == Result::Auth) {
      // Revoked or expired early: one fresh login, then give up.
      s_accessToken.clear();
      if (ensureAccess() == Result::Ok)
        result = send(method, KOREADER_STORE.getBookOrbitApiUrl() + path, payload, Auth::Bearer);
    }
    return result;
  }

  // KOReader-login request against the sync URL (the match check lives there).
  Result koreader(const char* method, const std::string& path, const std::string& payload) {
    return send(method, KOREADER_STORE.getBaseUrl() + path, payload, Auth::KOReader);
  }

 private:
  enum class Auth : uint8_t { None, Bearer, KOReader };
  static constexpr size_t PSRAM_CAPACITY = 128 * 1024;
  static constexpr size_t HEAP_CAPACITY = 16 * 1024;

  Result send(const char* method, const std::string& url, const std::string& payload, const Auth auth) {
    if (ESP.getFreeHeap() < 35000 || ESP.getMaxAllocHeap() < 20000) http.end();
    if (ESP.getFreeHeap() < 35000 || ESP.getMaxAllocHeap() < 20000) {
      LOG_ERR("BookOrbit", "Insufficient memory for request");
      return Result::LowMemory;
    }
    http.setInsecure();
    http.setTimeout(15000);
    if (!http.begin(url)) {
      http.end();
      return Result::Network;
    }
    http.addHeader("Accept", "application/json");
    if (!payload.empty()) http.addHeader("Content-Type", "application/json");
    applyCustomHttpHeaders(http, KOREADER_STORE.getCustomHeaders());
    if (auth == Auth::Bearer) http.addHeader("Authorization", "Bearer " + s_accessToken);
    if (auth == Auth::KOReader) {
      http.addHeader("x-auth-user", KOREADER_STORE.getUsername());
      http.addHeader("x-auth-key", KOREADER_STORE.getMd5Password());
    }
    size_t size = 0;
    bool complete = true;
#ifdef SIMULATOR
    const int status = http.sendRequest(method, payload);
    const auto text = http.getString();
    size = text.length();
    complete = size < capacity;
    if (complete) memcpy(buffer.get(), text.c_str(), size);
#else
    const int status = http.sendRequest(method, reinterpret_cast<const uint8_t*>(payload.data()), payload.size(),
                                        [&](const uint8_t* data, size_t length) {
                                          if (length >= capacity - size) return false;
                                          memcpy(buffer.get() + size, data, length);
                                          size += length;
                                          return true;
                                        });
    complete = http.responseComplete();
#endif
    const size_t pathStart = url.find('/', url.find("://") + 3);
    LOG_INF("BookOrbit", "%s %s: HTTP %d, %u bytes", method,
            pathStart == std::string::npos ? "/" : url.c_str() + pathStart, status, static_cast<unsigned>(size));
    if (status <= 0) {
      http.end();
      return Result::Network;
    }
    if (status == 401 || status == 403) return Result::Auth;
    if (status == 404) return Result::Unsupported;
    if (status < 200 || status > 299) return Result::Server;
    if (!complete) {
      LOG_ERR("BookOrbit", "Response larger than %u bytes", static_cast<unsigned>(capacity));
      http.end();
      return Result::InvalidResponse;
    }
    buffer[size] = 0;
    return Result::Ok;
  }

  // Saved refresh token for this account, renewed on every use.
  static bool loadRefreshToken(const std::string& account, std::string& token) {
    SyncFiles::Reader reader(SESSION_PATH);
    uint8_t version = 0;
    std::string savedAccount, encoded;
    const bool loaded = reader.open() != SyncFiles::Reader::Source::None && reader.pod(version) &&
                        version == FILE_VERSION && reader.string16(savedAccount, 64) && reader.string16(encoded, 512) &&
                        reader.atEnd();
    reader.close();
    if (!loaded || savedAccount != account) return false;
    token = obfuscation::deobfuscateFromBase64(encoded.c_str());
    return !token.empty();
  }

  static void saveRefreshToken(const std::string& account, const std::string& token) {
    SyncFiles::Writer writer(SESSION_PATH);
    if (!writer.open() || !writer.pod(FILE_VERSION) || !writer.string16(account) ||
        !writer.string16(obfuscation::obfuscateToBase64(token).c_str()) || !writer.commit())
      LOG_ERR("BookOrbit", "Cannot save session");
  }

  // Takes the tokens from a login or refresh reply.
  Result takeTokens(const std::string& account) {
    JsonDocument reply;
    if (deserializeJson(reply, body()) || !reply["accessToken"].is<const char*>() ||
        !reply["refreshToken"].is<const char*>())
      return Result::InvalidResponse;
    s_accessToken = reply["accessToken"].as<const char*>();
    s_accessAccount = account;
    s_accessSince = millis();
    saveRefreshToken(account, reply["refreshToken"].as<const char*>());
    return Result::Ok;
  }

  Result ensureAccess() {
    const std::string account = accountKey();
    if (!s_accessToken.empty() && s_accessAccount == account && millis() - s_accessSince < ACCESS_TOKEN_MS)
      return Result::Ok;
    s_accessToken.clear();
    const std::string api = KOREADER_STORE.getBookOrbitApiUrl();
    std::string refresh;
    if (loadRefreshToken(account, refresh)) {
      JsonDocument request;
      request["refreshToken"] = refresh;
      std::string payload;
      serializeJson(request, payload);
      const Result result = send("POST", api + "/auth/refresh", payload, Auth::None);
      if (result == Result::Ok) return takeTokens(account);
      // Anything but a refused token is a connection problem: don't spend a login on it.
      if (result != Result::Auth && result != Result::Server) return result;
      LOG_INF("BookOrbit", "Session ended; logging in again");
    }
    // "native" returns a refresh token in the reply instead of a browser cookie.
    JsonDocument request;
    request["username"] = KOREADER_STORE.getBookOrbitUsername();
    request["password"] = KOREADER_STORE.getBookOrbitPassword();
    request["clientKind"] = "native";
    request["deviceLabel"] = "CrossInk GS";
    std::string payload;
    serializeJson(request, payload);
    const Result result = send("POST", api + "/auth/login", payload, Auth::None);
    if (result != Result::Ok) {
      LOG_ERR("BookOrbit", "Login failed: %d", static_cast<int>(result));
      return result;
    }
    return takeTokens(account);
  }

  freeink::SecureHttpClient http;
  HeapByteBuffer buffer;
  size_t capacity = 0;
};

bool loadBookSnapshot(const std::string& cachePath, BookSnapshot& snapshot) {
  SyncFiles::Reader reader((cachePath + BOOK_FILE).c_str());
  uint8_t version = 0;
  std::string account;
  const bool loaded = reader.open() != SyncFiles::Reader::Source::None && reader.pod(version) &&
                      version == FILE_VERSION && reader.string16(account, 64) && reader.pod(snapshot) && reader.atEnd();
  reader.close();
  return loaded && account == accountKey();
}

bool saveBookSnapshot(const std::string& cachePath, const BookSnapshot& snapshot) {
  SyncFiles::Writer writer((cachePath + BOOK_FILE).c_str());
  return writer.open() && writer.pod(FILE_VERSION) && writer.string16(accountKey()) && writer.pod(snapshot) &&
         writer.commit();
}

// BookOrbit's id for a KOReader document id, or 0 when the library doesn't have the book.
// BookOrbit lists a book it doesn't have under Unmatched Books, with this title.
Result matchBook(ApiClient& client, const std::string& document, const std::string& title, uint32_t& bookId) {
  JsonDocument request;
  request["deviceId"] = DEVICE_ID;
  request["deviceModel"] = "CrossInk GS";
  request["pluginVersion"] = "crossink-gs";
  request["hashes"].add(document);
  auto book = request["books"].add<JsonObject>();
  book["hash"] = document;
  book["title"] = title;
  book["source"] = "current_file";
  std::string payload;
  serializeJson(request, payload);
  const Result result = client.koreader("POST", "/plugin/match-check", payload);
  if (result != Result::Ok) return result;
  JsonDocument reply;
  if (deserializeJson(reply, client.body()) || !reply["matches"].is<JsonArray>()) return Result::InvalidResponse;
  bookId = 0;
  for (JsonObject match : reply["matches"].as<JsonArray>()) {
    if (strcasecmp(match["hash"] | "", document.c_str()) == 0) bookId = match["bookId"] | 0u;
  }
  return Result::Ok;
}

Result fetchBookSessions(ApiClient& client, BookSnapshot& snapshot) {
  JsonDocument filter;
  filter["total"] = true;
  filter["items"][0]["startedAt"] = true;
  filter["items"][0]["durationSeconds"] = true;
  filter["stats"]["totalSessions"] = true;
  filter["stats"]["totalSeconds"] = true;
  filter["stats"]["firstSessionAt"] = true;
  filter["stats"]["latestEndProgress"] = true;
  snapshot.timeOfDay = {};
  snapshot.dayOfWeek = {};
  for (int page = 1; page <= MAX_SESSION_PAGES; ++page) {
    char path[80];
    snprintf(path, sizeof(path), "/books/%lu/sessions?page=%d&pageSize=%d", static_cast<unsigned long>(snapshot.bookId),
             page, SESSION_PAGE_SIZE);
    const Result result = client.api("GET", path);
    if (result != Result::Ok) return result;
    JsonDocument reply;
    if (deserializeJson(reply, client.body(), DeserializationOption::Filter(filter)) ||
        !reply["stats"]["totalSessions"].is<uint32_t>())
      return Result::InvalidResponse;
    if (page == 1) {
      const auto stats = reply["stats"];
      snapshot.sessions = stats["totalSessions"] | 0u;
      snapshot.seconds = stats["totalSeconds"] | 0u;
      snapshot.started = {};
      parseDate(stats["firstSessionAt"] | "", snapshot.started);
      snapshot.progressPercent = stats["latestEndProgress"].is<float>() ? stats["latestEndProgress"].as<float>() : -1;
    }
    for (JsonObject item : reply["items"].as<JsonArray>()) {
      ReadingStatsDateTime start;
      if (parseLocalTime(item["startedAt"] | "", start))
        recordReadingSpanIntoBuckets(snapshot.timeOfDay, snapshot.dayOfWeek, start, item["durationSeconds"] | 0u);
    }
    if (page * SESSION_PAGE_SIZE >= static_cast<int>(reply["total"] | 0u)) break;
  }
  return Result::Ok;
}

// Start and finish dates come from the newest reading attempt; a book read without one keeps its first session.
Result fetchBookAttempt(ApiClient& client, BookSnapshot& snapshot) {
  char path[64];
  snprintf(path, sizeof(path), "/books/%lu/reading-attempts", static_cast<unsigned long>(snapshot.bookId));
  const Result result = client.api("GET", path);
  if (result != Result::Ok) return result;
  JsonDocument reply;
  if (deserializeJson(reply, client.body()) || !reply["items"].is<JsonArray>()) return Result::InvalidResponse;
  JsonObject newest;
  for (JsonObject attempt : reply["items"].as<JsonArray>()) {
    if (newest.isNull() || strcmp(attempt["startedOn"] | "", newest["startedOn"] | "") > 0) newest = attempt;
  }
  snapshot.finished = {};
  snapshot.completed = false;
  if (newest.isNull()) return Result::Ok;
  parseDate(newest["startedOn"] | "", snapshot.started);
  if (strcmp(newest["outcome"] | "", "completed") == 0 && parseDate(newest["endedOn"] | "", snapshot.finished))
    snapshot.completed = true;
  return Result::Ok;
}

Result fetchReadingDays(ApiClient& client, GlobalSnapshot& snapshot) {
  char path[48];
  snprintf(path, sizeof(path), "/user-statistics/daily-reading?days=%u", static_cast<unsigned>(READING_HISTORY_DAYS));
  const Result result = client.api("GET", path);
  if (result != Result::Ok) return result;
  const bool parsed = forEachArrayElement(client.body(), [&snapshot](const char* element) {
    JsonDocument day;
    if (deserializeJson(day, element)) return false;
    ReadingStatsDate date;
    const uint32_t seconds = day["readingSeconds"] | 0u;
    if (!parseDate(day["day"] | "", date) || seconds == 0) return true;
    const uint32_t index = readingStatsDayIndex(date);
    if (index > snapshot.anchorDay) return true;  // the server's day is already tomorrow here
    markReadingHistoryDay(snapshot.anchorDay, snapshot.history, index);
    if (snapshot.anchorDay - index < snapshot.lastDays.size())
      snapshot.lastDays[snapshot.lastDays.size() - 1 - (snapshot.anchorDay - index)] = seconds;
    return true;
  });
  return parsed ? Result::Ok : Result::InvalidResponse;
}

Result fetchCharts(ApiClient& client, GlobalSnapshot& snapshot) {
  char path[48];
  snprintf(path, sizeof(path), "/user-statistics/peak-hours?days=%d", ALL_TIME_DAYS);
  Result result = client.api("GET", path);
  if (result != Result::Ok) return result;
  // Every session is counted once, at the hour it started, so the hours also give the totals.
  bool parsed = forEachArrayElement(client.body(), [&snapshot](const char* element) {
    JsonDocument hour;
    if (deserializeJson(hour, element) || !hour["hour"].is<uint8_t>() || hour["hour"].as<uint8_t>() > 23) return false;
    const uint32_t seconds = hour["readingSeconds"] | 0u;
    snapshot.timeOfDay[static_cast<size_t>(readingTimeBucketForHour(hour["hour"].as<uint8_t>()))] += seconds;
    snapshot.seconds += seconds;
    snapshot.sessions += hour["eventsCount"] | 0u;
    return true;
  });
  if (!parsed) return Result::InvalidResponse;
  snprintf(path, sizeof(path), "/user-statistics/favorite-days?days=%d", ALL_TIME_DAYS);
  result = client.api("GET", path);
  if (result != Result::Ok) return result;
  parsed = forEachArrayElement(client.body(), [&snapshot](const char* element) {
    JsonDocument day;
    if (deserializeJson(day, element) || !day["dayOfWeek"].is<uint8_t>() || day["dayOfWeek"].as<uint8_t>() > 6)
      return false;
    // BookOrbit counts from Sunday, the stats screen from Monday.
    snapshot.dayOfWeek[(day["dayOfWeek"].as<uint8_t>() + 6) % 7] += day["readingSeconds"] | 0u;
    return true;
  });
  return parsed ? Result::Ok : Result::InvalidResponse;
}
}  // namespace

namespace BookOrbitStats {

Result syncGlobal() {
  if (!KOREADER_STORE.usesBookOrbitStats()) return Result::Skipped;
  ReadingStatsDateTime now;
  if (!getCurrentLocalDailyReadingDateTime(now)) {
    LOG_ERR("BookOrbit", "No local date for reading days");
    return Result::InvalidResponse;
  }
  ApiClient client;
  if (!client.ready()) return Result::LowMemory;
  GlobalSnapshot snapshot;
  snapshot.anchorDay = readingStatsDayIndex(now.date);
  Result result = fetchReadingDays(client, snapshot);
  if (result == Result::Ok) result = fetchCharts(client, snapshot);
  if (result == Result::Ok) result = client.api("GET", "/user-statistics/summary");
  if (result != Result::Ok) return result;
  JsonDocument summary;
  if (deserializeJson(summary, client.body()) || !summary["completedBooks"].is<uint32_t>())
    return Result::InvalidResponse;
  snapshot.completedBooks = summary["completedBooks"].as<uint32_t>();
  SyncFiles::Writer writer(globalPath().c_str());
  if (!writer.open() || !writer.pod(FILE_VERSION) || !writer.pod(snapshot) || !writer.commit())
    return Result::InvalidResponse;
  LOG_INF("BookOrbit", "Overall: %lu sessions, %lu s", static_cast<unsigned long>(snapshot.sessions),
          static_cast<unsigned long>(snapshot.seconds));
  return Result::Ok;
}

Result syncBook(const std::string& cachePath, const std::string& document, const std::string& title) {
  if (!KOREADER_STORE.usesBookOrbitStats()) return Result::Skipped;
  if (cachePath.empty() || document.size() != 32) return Result::InvalidResponse;
  ApiClient client;
  if (!client.ready()) return Result::LowMemory;
  BookSnapshot snapshot;
  const bool known = loadBookSnapshot(cachePath, snapshot) && document == snapshot.document && snapshot.bookId != 0;
  Result result = known ? fetchBookSessions(client, snapshot) : Result::Unsupported;
  // Unsupported is a 404: never looked up, or the book was removed or re-imported since.
  if (result == Result::Unsupported) {
    snapshot = {};
    memcpy(snapshot.document, document.c_str(), 32);
    result = matchBook(client, document, title, snapshot.bookId);
    if (result != Result::Ok) return result;
    if (snapshot.bookId == 0) {
      LOG_INF("BookOrbit", "Book not in the library: %s", document.c_str());
      SyncFiles::removeAll((cachePath + BOOK_FILE).c_str());
      return Result::Skipped;
    }
    result = fetchBookSessions(client, snapshot);
  }
  if (result == Result::Ok) result = fetchBookAttempt(client, snapshot);
  if (result != Result::Ok) return result;
  if (!saveBookSnapshot(cachePath, snapshot)) return Result::InvalidResponse;
  LOG_INF("BookOrbit", "Book %lu: %lu sessions, %lu s", static_cast<unsigned long>(snapshot.bookId),
          static_cast<unsigned long>(snapshot.sessions), static_cast<unsigned long>(snapshot.seconds));
  return Result::Ok;
}

bool loadGlobal(GlobalReadingStats& stats, DailyReadingStats::Summary& daily) {
  if (!KOREADER_STORE.usesBookOrbitStats()) return false;
  SyncFiles::Reader reader(globalPath().c_str());
  uint8_t version = 0;
  GlobalSnapshot snapshot;
  const bool loaded = reader.open() != SyncFiles::Reader::Source::None && reader.pod(version) &&
                      version == FILE_VERSION && reader.pod(snapshot) && reader.atEnd();
  reader.close();
  if (!loaded) return false;
  stats = {};
  stats.totalSessions = snapshot.sessions;
  stats.totalReadingSeconds = snapshot.seconds;
  stats.completedBooks = snapshot.completedBooks;
  stats.timeOfDaySeconds = snapshot.timeOfDay;
  stats.dayOfWeekSeconds = snapshot.dayOfWeek;
  stats.readingHistoryAnchorDay = snapshot.anchorDay;
  stats.readingHistoryBits = snapshot.history;
  stats.longestReadingStreak = computeReadingHistoryLongestStreak(snapshot.anchorDay, snapshot.history);
  // Today and the week are as of the last sync; they are only shown on that day.
  daily = {};
  ReadingStatsDateTime now;
  if (getCurrentLocalDailyReadingDateTime(now) && readingStatsDayIndex(now.date) == snapshot.anchorDay) {
    uint32_t week = 0;
    for (const uint32_t seconds : snapshot.lastDays) week += seconds;
    daily.hasToday = daily.hasSevenDayAverage = true;
    daily.todaySeconds = snapshot.lastDays.back();
    daily.sevenDayAverageSeconds = week / snapshot.lastDays.size();
  }
  return true;
}

bool loadBook(const std::string& cachePath, BookReadingStats& stats, float& progressPercent) {
  if (!KOREADER_STORE.usesBookOrbitStats() || cachePath.empty()) return false;
  BookSnapshot snapshot;
  if (!loadBookSnapshot(cachePath, snapshot)) return false;
  stats = {};
  stats.sessionCount = static_cast<uint16_t>(std::min<uint32_t>(snapshot.sessions, UINT16_MAX));
  stats.totalReadingSeconds = snapshot.seconds;
  stats.isCompleted = snapshot.completed;
  stats.startDate = snapshot.started;
  stats.finishedDate = snapshot.finished;
  stats.timeOfDaySeconds = snapshot.timeOfDay;
  stats.dayOfWeekSeconds = snapshot.dayOfWeek;
  progressPercent = snapshot.progressPercent;
  return true;
}

BookReadingStats bookForDisplay(const std::string& cachePath, const BookReadingStats& local) {
  BookReadingStats stats;
  float progressPercent = -1.0f;
  return loadBook(cachePath, stats, progressPercent) ? stats : local;
}

GlobalReadingStats globalForDisplay(const GlobalReadingStats& local) {
  GlobalReadingStats stats;
  DailyReadingStats::Summary daily;
  return loadGlobal(stats, daily) ? stats : local;
}
}  // namespace BookOrbitStats
