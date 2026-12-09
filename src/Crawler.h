#pragma once

#include "Config.h"
#include "Database.h"
#include "LsiEngine.h"
#include "RobotsTxt.h"
#include "Types.h"
#include "VisualFeatures.h"

#include <atomic>
#include <chrono>
#include <map>
#include <set>
#include <string>
#include <vector>

namespace wii {

// RAII wrapper for curl_global_init / curl_global_cleanup (instantiate once in main).
class CurlGlobalGuard {
public:
    CurlGlobalGuard();
    ~CurlGlobalGuard();
    CurlGlobalGuard(const CurlGlobalGuard&) = delete;
    CurlGlobalGuard& operator=(const CurlGlobalGuard&) = delete;
};

struct HttpRequest {
    std::string url;
    bool isImage = false;
    std::string ifNoneMatch;
    std::string ifModifiedSince;
};

struct HttpResponse {
    bool ok = false;
    bool notModified = false; // HTTP 304
    long statusCode = 0;
    std::string contentType;
    std::string effectiveUrl;
    std::string etag;
    std::string lastModified;
    std::string body;
    std::string error;
};

struct CrawlStats {
    int pagesCrawled = 0;
    int pagesFailed = 0;
    int pagesSkippedRobots = 0;
    int imagesDownloaded = 0;
    int imagesFailed = 0;
    int sitemapUrlsAdded = 0;
};

class Crawler {
public:
    Crawler(const Config& config,
            Database& db,
            LsiEngine& lsiEngine,
            VisualFeatureEngine& visualEngine);
    ~Crawler();

    Crawler(const Crawler&) = delete;
    Crawler& operator=(const Crawler&) = delete;

    // Adds seed URLs into the database queue.
    void addSeedUrls(const std::vector<std::string>& urls);

    // Runs the crawler loop until limits are reached, queue is empty, or stopFlag is set.
    CrawlStats run(std::atomic<bool>& stopFlag);

    // Generates a 6-letter base-26 filename (ported from original robot::GenerateName).
    static std::string generateImageBaseName(image_id_t imgId);

private:
    Config config_;
    Database& db_;
    LsiEngine& lsiEngine_;
    VisualFeatureEngine& visualEngine_;

    std::set<std::string> allowedDomains_; // normalized hostnames (without leading www.)
    std::map<std::string, RobotsPolicy> robotsCache_; // origin -> RobotsPolicy
    std::set<std::string> loadedSitemaps_;
    std::map<std::string, std::chrono::steady_clock::time_point> lastRequestPerHost_;

    HttpResponse fetchSingle(const HttpRequest& req);
    std::vector<HttpResponse> fetchBatch(const std::vector<HttpRequest>& requests,
                                         std::atomic<bool>& stopFlag);

    bool isHostAllowed(const std::string& url) const;
    const RobotsPolicy& getRobotsPolicy(const std::string& url, CrawlStats& stats);
    void ingestSitemaps(const std::vector<std::string>& sitemapUrls, CrawlStats& stats, int depth = 0);
    void applyHostDelay(const std::string& host, int robotsDelayMs, std::atomic<bool>& stopFlag);
    void downloadPendingImages(CrawlStats& stats, std::atomic<bool>& stopFlag);
};

} // namespace wii
