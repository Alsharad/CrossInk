#pragma once

#include <string>

#include "StatsUploadClient.h"
#include "activities/reader/BookReadingStats.h"
#include "activities/reader/DailyReadingStats.h"
#include "activities/reader/GlobalReadingStats.h"

// Reading stats from a BookOrbit server, for the stats screen's All Devices pages.
// Read-only: this reader's own sessions reach BookOrbit through the BookOrbit
// plugin, so the server totals already include them. Fetched during explicit
// syncs and cached on the SD card; the stats screen only reads the caches.
// Needs the BookOrbit website login: its KOReader login cannot read stats.
namespace BookOrbitStats {
using Result = StatsUploadClient::Result;

// Totals, charts and reading days across every book on the account.
Result syncGlobal();
// One book's totals; `document` is its KOReader document id, `title` names it if BookOrbit lacks it.
Result syncBook(const std::string& cachePath, const std::string& document, const std::string& title);

// Cached snapshots for the current account. Pages per minute stay 0: BookOrbit has no page counts.
bool loadGlobal(GlobalReadingStats& stats, DailyReadingStats::Summary& daily);
bool loadBook(const std::string& cachePath, BookReadingStats& stats, float& progressPercent);
// What the sleep screens and Home show: BookOrbit's numbers when cached, else this reader's own.
BookReadingStats bookForDisplay(const std::string& cachePath, const BookReadingStats& local);
GlobalReadingStats globalForDisplay(const GlobalReadingStats& local);
}  // namespace BookOrbitStats
