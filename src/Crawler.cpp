#include "Crawler.h"
#include "HtmlParser.h"
#include "Tags.h"

#include <curl/curl.h>

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <thread>

namespace fs = std::filesystem;

namespace wii {

namespace {

struct TransferState {
    HttpRequest request;
    HttpResponse response;
    size_t maxBytes = 15 * 1024 * 1024;
    bool exceededLimit = false;
    CURL* easy = nullptr;
    curl_slist* headers = nullptr;
};

size_t curlWriteCallback(char* ptr, size_t size, size_t nmemb, void* userdata) {
    size_t total = size * nmemb;
    auto* st = static_cast<TransferState*>(userdata);
    if (st->response.body.size() + total > st->maxBytes) {
        st->exceededLimit = true;
        return 0; // Aborts transfer with CURLE_WRITE_ERROR
    }
    st->response.body.append(ptr, total);
    return total;
}

std::string extractCharsetFromContentType(const std::string& contentType) {
    std::string lower = TagsAndStopwords::toLowerAscii(contentType);
    size_t pos = lower.find("charset=");
    if (pos == std::string::npos) return "";
    std::string rest = contentType.substr(pos + 8);
    size_t end = rest.find_first_of("; \t\r\n");
    if (end != std::string::npos) rest = rest.substr(0, end);
    rest = TagsAndStopwords::trimWhitespace(rest);
    if (rest.size() >= 2 && ((rest.front() == '"' && rest.back() == '"') ||
                             (rest.front() == '\'' && rest.back() == '\''))) {
        rest = rest.substr(1, rest.size() - 2);
    }
    return rest;
}

size_t curlHeaderCallback(char* buffer, size_t size, size_t nitems, void* userdata) {
    size_t total = size * nitems;
    auto* st = static_cast<TransferState*>(userdata);
    std::string line(buffer, total);
    // Reset per-response cache headers on each HTTP status line (e.g. across redirects)
    if (line.size() >= 5 && (line.rfind("HTTP/", 0) == 0 || line.rfind("http/", 0) == 0)) {
        st->response.etag.clear();
        st->response.lastModified.clear();
        return total;
    }
    size_t colon = line.find(':');
    if (colon != std::string::npos) {
        std::string key = TagsAndStopwords::toLowerAscii(TagsAndStopwords::trimWhitespace(line.substr(0, colon)));
        std::string val = TagsAndStopwords::trimWhitespace(line.substr(colon + 1));
        if (key == "etag") {
            st->response.etag = val;
        } else if (key == "last-modified") {
            st->response.lastModified = val;
        }
    }
    return total;
}

CURL* configureEasyHandle(TransferState& st, const Config& cfg) {
    CURL* curl = curl_easy_init();
    if (!curl) {
        throw std::runtime_error("Failed to initialize libcurl easy handle");
    }
    st.easy = curl;
    st.maxBytes = cfg.crawler.max_download_bytes;

    curl_easy_setopt(curl, CURLOPT_URL, st.request.url.c_str());
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, curlWriteCallback);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &st);
    curl_easy_setopt(curl, CURLOPT_HEADERFUNCTION, curlHeaderCallback);
    curl_easy_setopt(curl, CURLOPT_HEADERDATA, &st);
    curl_easy_setopt(curl, CURLOPT_USERAGENT, cfg.crawler.user_agent.c_str());
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, static_cast<long>(cfg.crawler.timeout_seconds));
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT,
                     static_cast<long>(std::min(10, std::max(1, cfg.crawler.timeout_seconds))));
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, cfg.crawler.follow_redirects ? 1L : 0L);
    curl_easy_setopt(curl, CURLOPT_MAXREDIRS, 5L);
    curl_easy_setopt(curl, CURLOPT_ACCEPT_ENCODING, "");
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl, CURLOPT_PRIVATE, &st);

    if (st.request.isImage) {
        st.headers = curl_slist_append(st.headers, "Accept: image/avif,image/webp,image/apng,image/*,*/*;q=0.8");
    } else {
        st.headers = curl_slist_append(st.headers, "Accept: text/html,application/xhtml+xml,application/xml;q=0.9,*/*;q=0.8");
    }
    if (!cfg.crawler.accept_language.empty()) {
        std::string al = "Accept-Language: " + cfg.crawler.accept_language;
        st.headers = curl_slist_append(st.headers, al.c_str());
    }
    if (!st.request.ifNoneMatch.empty()) {
        std::string hdr = "If-None-Match: " + st.request.ifNoneMatch;
        st.headers = curl_slist_append(st.headers, hdr.c_str());
    }
    if (!st.request.ifModifiedSince.empty()) {
        std::string hdr = "If-Modified-Since: " + st.request.ifModifiedSince;
        st.headers = curl_slist_append(st.headers, hdr.c_str());
    }
    if (st.headers) {
        curl_easy_setopt(curl, CURLOPT_HTTPHEADER, st.headers);
    }
    return curl;
}

void finalizeTransfer(TransferState& st, CURLcode code) {
    if (st.exceededLimit) {
        st.response.ok = false;
        st.response.error = "Exceeded max_download_bytes limit";
    } else if (code != CURLE_OK) {
        st.response.ok = false;
        st.response.error = curl_easy_strerror(code);
    } else {
        curl_easy_getinfo(st.easy, CURLINFO_RESPONSE_CODE, &st.response.statusCode);
        char* ct = nullptr;
        if (curl_easy_getinfo(st.easy, CURLINFO_CONTENT_TYPE, &ct) == CURLE_OK && ct) {
            st.response.contentType = ct;
        }
        char* eff = nullptr;
        if (curl_easy_getinfo(st.easy, CURLINFO_EFFECTIVE_URL, &eff) == CURLE_OK && eff) {
            st.response.effectiveUrl = eff;
        } else {
            st.response.effectiveUrl = st.request.url;
        }

        if (st.response.statusCode == 304) {
            st.response.ok = true;
            st.response.notModified = true;
        } else if (st.response.statusCode >= 200 && st.response.statusCode < 300) {
            st.response.ok = true;
        } else {
            st.response.ok = false;
            st.response.error = "HTTP " + std::to_string(st.response.statusCode);
        }
    }

    if (st.headers) {
        curl_slist_free_all(st.headers);
        st.headers = nullptr;
    }
    if (st.easy) {
        curl_easy_cleanup(st.easy);
        st.easy = nullptr;
    }
}

} // namespace

CurlGlobalGuard::CurlGlobalGuard() {
    curl_global_init(CURL_GLOBAL_DEFAULT);
}

CurlGlobalGuard::~CurlGlobalGuard() {
    curl_global_cleanup();
}

Crawler::Crawler(const Config& config,
                 Database& db,
                 LsiEngine& lsiEngine,
                 VisualFeatureEngine& visualEngine)
    : config_(config),
      db_(db),
      lsiEngine_(lsiEngine),
      visualEngine_(visualEngine) {}

Crawler::~Crawler() = default;

std::string Crawler::generateImageBaseName(image_id_t imgId) {
    std::string output(6, 'a');
    image_id_t val = (imgId < 0) ? 0 : imgId;
    for (int k = 5; k >= 0; --k) {
        output[static_cast<size_t>(k)] = static_cast<char>('a' + (val % 26));
        val /= 26;
    }
    return output;
}

void Crawler::addSeedUrls(const std::vector<std::string>& urls) {
    db_.beginTransaction();
    try {
        for (const auto& rawUrl : urls) {
            if (rawUrl.empty()) continue;
            std::string normalized = rawUrl;
            size_t schemeEnd = normalized.find("://");
            if (schemeEnd != std::string::npos &&
                normalized.find('/', schemeEnd + 3) == std::string::npos) {
                normalized.push_back('/');
            }
            db_.addDocumentIfNotExists(normalized);
            std::string host = HtmlParser::extractHost(normalized);
            if (!host.empty()) {
                allowedDomains_.insert(HtmlParser::normalizeHostForDomainMatch(host));
            }
        }
        db_.commit();
    } catch (...) {
        db_.rollback();
        throw;
    }
}

bool Crawler::isHostAllowed(const std::string& url) const {
    if (!config_.crawler.same_domain_only || allowedDomains_.empty()) {
        return true;
    }
    std::string normHost = HtmlParser::normalizeHostForDomainMatch(HtmlParser::extractHost(url));
    return allowedDomains_.count(normHost) > 0;
}

HttpResponse Crawler::fetchSingle(const HttpRequest& req) {
    TransferState st;
    st.request = req;
    configureEasyHandle(st, config_);
    CURLcode code = curl_easy_perform(st.easy);
    finalizeTransfer(st, code);
    return std::move(st.response);
}

std::vector<HttpResponse> Crawler::fetchBatch(const std::vector<HttpRequest>& requests,
                                              std::atomic<bool>& stopFlag) {
    std::vector<HttpResponse> results(requests.size());
    if (requests.empty()) return results;
    if (requests.size() == 1) {
        results[0] = fetchSingle(requests[0]);
        return results;
    }

    CURLM* multi = curl_multi_init();
    if (!multi) {
        throw std::runtime_error("Failed to initialize libcurl multi handle");
    }

    std::vector<std::unique_ptr<TransferState>> states(requests.size());
    for (size_t i = 0; i < requests.size(); ++i) {
        states[i] = std::make_unique<TransferState>();
        states[i]->request = requests[i];
        configureEasyHandle(*states[i], config_);
        curl_multi_add_handle(multi, states[i]->easy);
    }

    int stillRunning = 1;
    while (stillRunning > 0 && !stopFlag.load()) {
        CURLMcode mc = curl_multi_perform(multi, &stillRunning);
        if (mc != CURLM_OK) {
            break;
        }
        if (stillRunning > 0) {
            curl_multi_poll(multi, nullptr, 0, 100, nullptr);
        }
    }

    // Drain completion messages
    std::vector<bool> completed(requests.size(), false);
    int msgsLeft = 0;
    while (CURLMsg* msg = curl_multi_info_read(multi, &msgsLeft)) {
        if (msg->msg == CURLMSG_DONE) {
            TransferState* st = nullptr;
            curl_easy_getinfo(msg->easy_handle, CURLINFO_PRIVATE, &st);
            curl_multi_remove_handle(multi, msg->easy_handle);
            if (st) {
                CURLcode resCode = msg->data.result;
                finalizeTransfer(*st, resCode);
                for (size_t i = 0; i < states.size(); ++i) {
                    if (states[i].get() == st) {
                        results[i] = std::move(st->response);
                        completed[i] = true;
                        break;
                    }
                }
            }
        }
    }

    // Clean up any unfinished handles (e.g. if stopFlag triggered)
    for (size_t i = 0; i < states.size(); ++i) {
        if (!completed[i] && states[i]->easy) {
            curl_multi_remove_handle(multi, states[i]->easy);
            finalizeTransfer(*states[i], CURLE_ABORTED_BY_CALLBACK);
            results[i] = std::move(states[i]->response);
        }
    }

    curl_multi_cleanup(multi);
    return results;
}

const RobotsPolicy& Crawler::getRobotsPolicy(const std::string& url, CrawlStats& stats) {
    static const RobotsPolicy kEmptyPolicy;
    if (!config_.crawler.respect_robots_txt) {
        return kEmptyPolicy;
    }

    std::string origin = HtmlParser::extractOrigin(url);
    if (origin.empty()) {
        return kEmptyPolicy;
    }

    auto it = robotsCache_.find(origin);
    if (it != robotsCache_.end()) {
        return it->second;
    }

    HttpRequest req;
    req.url = origin + "/robots.txt";
    req.isImage = false;
    HttpResponse resp = fetchSingle(req);

    RobotsPolicy policy;
    if (resp.ok && !resp.body.empty()) {
        policy = RobotsPolicy::parse(resp.body, config_.crawler.user_agent);
        std::cout << "[Robots] Loaded " << req.url
                  << " (rules: " << policy.rules.size()
                  << ", crawl-delay: " << policy.crawlDelayMs << "ms"
                  << ", sitemaps: " << policy.sitemaps.size() << ")\n";
    }

    auto [insertedIt, _] = robotsCache_.emplace(origin, std::move(policy));

    if (config_.crawler.use_sitemaps && !insertedIt->second.sitemaps.empty()) {
        ingestSitemaps(insertedIt->second.sitemaps, stats, 0);
    }

    return insertedIt->second;
}

void Crawler::ingestSitemaps(const std::vector<std::string>& sitemapUrls, CrawlStats& stats, int depth) {
    if (depth > 1 || stats.sitemapUrlsAdded >= config_.crawler.max_sitemap_urls) {
        return;
    }

    for (const auto& smUrl : sitemapUrls) {
        if (stats.sitemapUrlsAdded >= config_.crawler.max_sitemap_urls) break;
        if (loadedSitemaps_.count(smUrl) > 0) continue;
        loadedSitemaps_.insert(smUrl);

        HttpRequest req;
        req.url = smUrl;
        HttpResponse resp = fetchSingle(req);
        if (!resp.ok || resp.body.empty()) continue;

        ParsedSitemap parsed = ParsedSitemap::parse(resp.body);
        if (!parsed.childSitemaps.empty()) {
            ingestSitemaps(parsed.childSitemaps, stats, depth + 1);
        }

        if (!parsed.pageUrls.empty() || !parsed.imageUrls.empty()) {
            int addedHere = 0;
            db_.beginTransaction();
            try {
                for (const auto& pageUrl : parsed.pageUrls) {
                    if (stats.sitemapUrlsAdded >= config_.crawler.max_sitemap_urls) break;
                    std::string resolved = HtmlParser::resolveUrl(smUrl, pageUrl);
                    if (resolved.empty() || !isHostAllowed(resolved)) continue;
                    if (TagsAndStopwords::isIgnoredNonHtmlUrl(resolved)) continue;
                    db_.addDocumentIfNotExists(resolved);
                    ++stats.sitemapUrlsAdded;
                    ++addedHere;
                }
                for (const auto& imgUrl : parsed.imageUrls) {
                    std::string resolved = HtmlParser::resolveUrl(smUrl, imgUrl);
                    if (!resolved.empty()) {
                        db_.addImageIfNotExists(resolved);
                    }
                }
                db_.commit();
            } catch (...) {
                db_.rollback();
                throw;
            }
            if (addedHere > 0) {
                std::cout << "[Sitemap] Queued " << addedHere << " URLs from " << smUrl << "\n";
            }
        }
    }
}

void Crawler::applyHostDelay(const std::string& host, int robotsDelayMs, std::atomic<bool>& stopFlag) {
    int delayMs = std::max(config_.crawler.request_delay_ms, robotsDelayMs);
    if (delayMs <= 0 || host.empty()) return;

    auto now = std::chrono::steady_clock::now();
    auto it = lastRequestPerHost_.find(host);
    if (it != lastRequestPerHost_.end()) {
        auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(now - it->second).count();
        int remaining = delayMs - static_cast<int>(elapsed);
        while (remaining > 0 && !stopFlag.load()) {
            int chunk = std::min(remaining, 100);
            std::this_thread::sleep_for(std::chrono::milliseconds(chunk));
            remaining -= chunk;
        }
    }
    lastRequestPerHost_[host] = std::chrono::steady_clock::now();
}

void Crawler::downloadPendingImages(CrawlStats& stats, std::atomic<bool>& stopFlag) {
    const int batchSize = std::max(1, config_.crawler.concurrency);

    while (!stopFlag.load()) {
        int remainingLimit = batchSize;
        if (config_.crawler.max_images > 0) {
            int left = config_.crawler.max_images - stats.imagesDownloaded;
            if (left <= 0) break;
            remainingLimit = std::min(batchSize, left);
        }

        auto pending = db_.getPendingImagesBatch(remainingLimit);
        if (pending.empty()) {
            break;
        }

        std::vector<ImageRecord> toFetch;
        std::vector<HttpRequest> requests;
        std::set<std::string> hostsInWave;

        for (const auto& img : pending) {
            const RobotsPolicy& policy = getRobotsPolicy(img.url, stats);
            if (!policy.isPathAllowed(HtmlParser::extractPathAndQuery(img.url))) {
                std::cout << "  [Robots] Disallowed image: " << img.url << "\n";
                db_.updateImageStatus(img.img_id, ResourceStatus::Error, "");
                ++stats.imagesFailed;
                continue;
            }

            std::string host = HtmlParser::extractHost(img.url);
            int effectiveDelay = std::max(config_.crawler.request_delay_ms, policy.crawlDelayMs);
            if (effectiveDelay > 0 && hostsInWave.count(host) > 0) {
                // Keep at most one concurrent request per host when politeness delay is active
                continue;
            }
            applyHostDelay(host, policy.crawlDelayMs, stopFlag);
            if (stopFlag.load()) break;
            hostsInWave.insert(host);

            HttpRequest req;
            req.url = img.url;
            req.isImage = true;
            toFetch.push_back(img);
            requests.push_back(std::move(req));
        }

        if (requests.empty()) continue;

        auto responses = fetchBatch(requests, stopFlag);

        for (size_t i = 0; i < toFetch.size(); ++i) {
            const auto& img = toFetch[i];
            const auto& resp = responses[i];

            if (!resp.ok) {
                std::cerr << "  [IMG ERR] " << img.url << " (" << resp.error << ")\n";
                db_.updateImageStatus(img.img_id, ResourceStatus::Error, "");
                ++stats.imagesFailed;
                continue;
            }

            std::string ctLower = TagsAndStopwords::toLowerAscii(resp.contentType);
            std::string ext = TagsAndStopwords::extensionFromContentType(ctLower);
            if (ext.empty()) {
                ext = TagsAndStopwords::extractImageExtensionFromUrl(img.url);
            }

            bool isImageContent = (ctLower.find("image/") != std::string::npos) ||
                                  (!ext.empty() && ctLower.find("text/html") == std::string::npos);

            if (!isImageContent || ext.empty() || resp.body.empty()) {
                std::cerr << "  [IMG SKIP] " << img.url << " (content-type: " << resp.contentType << ")\n";
                db_.updateImageStatus(img.img_id, ResourceStatus::Error, "");
                ++stats.imagesFailed;
                continue;
            }

            std::string filename = generateImageBaseName(img.img_id) + ext;
            fs::path destPath = fs::path(config_.images_dir) / filename;

            std::ofstream out(destPath, std::ios::binary | std::ios::trunc);
            if (!out.is_open()) {
                std::cerr << "  [IMG ERR] Cannot save file: " << destPath.string() << "\n";
                db_.updateImageStatus(img.img_id, ResourceStatus::Error, "");
                ++stats.imagesFailed;
                continue;
            }
            out.write(resp.body.data(), static_cast<std::streamsize>(resp.body.size()));
            out.close();

            ImageMetadata meta;
            if (!visualEngine_.probeImageDimensions(destPath.string(), meta)) {
                std::cerr << "  [IMG ERR] Unsupported or corrupt image: " << img.url << "\n";
                std::error_code ec;
                fs::remove(destPath, ec);
                db_.updateImageStatus(img.img_id, ResourceStatus::Error, "");
                ++stats.imagesFailed;
                continue;
            }

            db_.updateImageStatus(img.img_id, ResourceStatus::Ok, filename, meta.width, meta.height);
            ++stats.imagesDownloaded;
            std::cout << "  [IMG OK]  " << filename << " (" << meta.width << "x" << meta.height
                      << ") <- " << img.url << "\n";
        }
    }
}

CrawlStats Crawler::run(std::atomic<bool>& stopFlag) {
    CrawlStats stats;
    HtmlParser parser(lsiEngine_);
    const int batchSize = std::max(1, config_.crawler.concurrency);

    while (!stopFlag.load()) {
        int remainingPages = batchSize;
        if (config_.crawler.max_pages > 0) {
            int left = config_.crawler.max_pages - stats.pagesCrawled;
            if (left <= 0) {
                std::cout << "[Crawler] Reached max_pages limit (" << config_.crawler.max_pages << ").\n";
                break;
            }
            remainingPages = std::min(batchSize, left);
        }

        auto pendingDocs = db_.getPendingDocumentsBatch(remainingPages);
        if (pendingDocs.empty()) {
            std::cout << "[Crawler] No more pending documents in queue.\n";
            break;
        }

        std::vector<DocumentRecord> toFetch;
        std::vector<HttpRequest> requests;
        std::set<std::string> hostsInWave;

        for (const auto& doc : pendingDocs) {
            const RobotsPolicy& policy = getRobotsPolicy(doc.url, stats);
            if (!policy.isPathAllowed(HtmlParser::extractPathAndQuery(doc.url))) {
                std::cout << "[Robots] Disallowed doc #" << doc.doc_id << ": " << doc.url << "\n";
                db_.updateDocumentStatus(doc.doc_id, ResourceStatus::Error);
                ++stats.pagesSkippedRobots;
                continue;
            }

            std::string host = HtmlParser::extractHost(doc.url);
            int effectiveDelay = std::max(config_.crawler.request_delay_ms, policy.crawlDelayMs);
            if (effectiveDelay > 0 && hostsInWave.count(host) > 0) {
                // Avoid bursting multiple concurrent connections to the same host when politeness delay > 0
                continue;
            }
            applyHostDelay(host, policy.crawlDelayMs, stopFlag);
            if (stopFlag.load()) break;
            hostsInWave.insert(host);

            HttpRequest req;
            req.url = doc.url;
            req.isImage = false;
            req.ifNoneMatch = doc.etag;
            req.ifModifiedSince = doc.last_modified;
            toFetch.push_back(doc);
            requests.push_back(std::move(req));
        }

        if (requests.empty()) continue;

        for (const auto& doc : toFetch) {
            std::cout << "[Crawler] Fetching doc #" << doc.doc_id << ": " << doc.url << "\n";
        }

        auto responses = fetchBatch(requests, stopFlag);

        for (size_t i = 0; i < toFetch.size(); ++i) {
            const auto& doc = toFetch[i];
            const auto& resp = responses[i];

            if (!resp.ok) {
                std::cerr << "[Crawler] Failed doc #" << doc.doc_id << ": " << resp.error << "\n";
                db_.updateDocumentStatus(doc.doc_id, ResourceStatus::Error);
                ++stats.pagesFailed;
                continue;
            }

            if (resp.notModified) {
                std::cout << "[Crawler] Doc #" << doc.doc_id << " unchanged (HTTP 304).\n";
                db_.updateDocumentStatus(doc.doc_id, ResourceStatus::Ok);
                ++stats.pagesCrawled;
                continue;
            }

            std::string ctLower = TagsAndStopwords::toLowerAscii(resp.contentType);
            bool isHtml = (ctLower.find("text/html") != std::string::npos) ||
                          (ctLower.find("application/xhtml") != std::string::npos) ||
                          ctLower.empty();

            if (!isHtml) {
                std::cerr << "[Crawler] Skipping non-HTML doc #" << doc.doc_id
                          << " (content-type: " << resp.contentType << ")\n";
                db_.updateDocumentStatus(doc.doc_id, ResourceStatus::Error);
                ++stats.pagesFailed;
                continue;
            }

            // Record redirected host into allowedDomains_ if seed redirected across subdomains
            if (!resp.effectiveUrl.empty()) {
                std::string effHost = HtmlParser::extractHost(resp.effectiveUrl);
                std::string origHost = HtmlParser::extractHost(doc.url);
                if (!effHost.empty() && effHost != origHost &&
                    allowedDomains_.count(HtmlParser::normalizeHostForDomainMatch(origHost)) > 0) {
                    allowedDomains_.insert(HtmlParser::normalizeHostForDomainMatch(effHost));
                }
            }

            std::string charset = extractCharsetFromContentType(resp.contentType);
            ParsedDocument parsed = parser.parse(resp.body, resp.effectiveUrl, charset);

            db_.beginTransaction();
            try {
                for (const auto& link : parsed.documentUrls) {
                    if (isHostAllowed(link)) {
                        db_.addDocumentIfNotExists(link);
                    }
                }
                for (const auto& imgUrl : parsed.imageUrls) {
                    image_id_t imgId = db_.addImageIfNotExists(imgUrl);
                    if (imgId != kInvalidImageId) {
                        db_.linkDocumentImage(doc.doc_id, imgId);
                        auto altIt = parsed.imageAltText.find(imgUrl);
                        if (altIt != parsed.imageAltText.end() && !altIt->second.empty()) {
                            db_.updateImageAltText(imgId, altIt->second);
                        }
                    }
                }
                if (!resp.etag.empty() || !resp.lastModified.empty()) {
                    db_.updateDocumentCacheHeaders(doc.doc_id, resp.etag, resp.lastModified);
                }
                db_.commit();
            } catch (...) {
                db_.rollback();
                throw;
            }

            lsiEngine_.saveDocumentVector(db_, doc.doc_id, parsed.words);
            db_.updateDocumentStatus(doc.doc_id, ResourceStatus::Ok);
            ++stats.pagesCrawled;

            std::cout << "[Crawler] Indexed doc #" << doc.doc_id
                      << " (terms: " << parsed.words.size()
                      << ", links: " << parsed.documentUrls.size()
                      << ", images: " << parsed.imageUrls.size() << ")\n";
        }

        // Download newly discovered images concurrently
        downloadPendingImages(stats, stopFlag);
    }

    return stats;
}

} // namespace wii
