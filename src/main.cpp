#include "Config.h"
#include "Crawler.h"
#include "Database.h"
#include "LsiEngine.h"
#include "LsiInspector.h"
#include "QueryEngine.h"
#include "VisualFeatures.h"
#include "WebServer.h"

#include <atomic>
#include <csignal>
#include <iomanip>
#include <iostream>
#include <string>
#include <vector>

#include <json/json.h>

namespace {

static_assert(std::atomic<bool>::is_always_lock_free, "gStopRequested must be lock-free for signal safety");
std::atomic<bool> gStopRequested{false};

void handleSignal(int) {
    gStopRequested.store(true);
}

void printUsage(const char* progName) {
    std::cout
        << "Web Image Indexer\n\n"
        << "Usage:\n"
        << "  " << progName << " [--config <path>] <mode> [options]\n\n"
        << "Modes:\n"
        << "  crawl       Crawl web pages, download images, extract text, and build indices\n"
        << "  index       Build/rebuild visual (BTH/WAV/COR) and LSI (SDD/SVD) indices\n"
        << "  query       Query indexed images by text (LSI/VSM), example image (BTH/WAV/COR), or both\n"
        << "  inspect     Visualize LSI concept space (gnuplot PNGs + interactive HTML explorer)\n"
        << "  init-config Write a default JSON configuration file to --config path\n\n"
        << "Global options:\n"
        << "  -c, --config <path>     Path to JSON configuration file (default: config.json)\n"
        << "  -h, --help              Show this help message\n\n"
        << "Crawl options:\n"
        << "  --seed <url>            Add a seed URL (may be repeated)\n"
        << "  --max-pages <N>         Override max pages to crawl (0 = unlimited)\n"
        << "  --max-images <N>        Override max images to download (0 = unlimited)\n"
        << "  --concurrency <N>       Parallel HTTP transfers via curl_multi\n"
        << "  --same-domain           Restrict crawl to seed URL domain(s)\n"
        << "  --retry-failed          Reset previously failed (status=2) URLs before crawling\n"
        << "  --recrawl               Reset all documents to pending (uses ETag/Last-Modified 304)\n"
        << "  --no-robots             Ignore robots.txt rules\n"
        << "  --no-sitemaps           Disable automatic sitemap.xml discovery\n"
        << "  --no-index              Skip building BTH and LSI indices after crawling\n\n"
        << "Query options:\n"
        << "  --text <query>          Textual query keywords\n"
        << "  --image <path>          Path to query image for visual (BTH/WAV/COR) matching\n"
        << "  --method <lsi|vsm>      Text retrieval method (default from config)\n"
        << "  --fusion <mode>         Multi-modal fusion: additive, multiplicative, two-stage\n"
        << "  --bth-metric <m>        BTH similarity: jaccard, standard, modified\n"
        << "  --top-k <N>             Maximum number of results (default from config)\n"
        << "  --text-weight <W>       Weight for text score in additive fusion\n"
        << "  --visual-weight <W>     Weight for visual score in additive fusion\n"
        << "  --bth-weight <W>        Weight for BTH color-grid descriptor\n"
        << "  --wav-weight <W>        Weight for Haar Wavelet (WAV) descriptor\n"
        << "  --cor-weight <W>        Weight for Color Autocorrelogram (COR) descriptor\n"
        << "  --text-threshold <T>    Minimum text score cutoff (below -> 0)\n"
        << "  --bth-threshold <T>     Minimum BTH score cutoff (below -> 0)\n"
        << "  --wav-threshold <T>     Minimum WAV score cutoff (below -> 0)\n"
        << "  --cor-threshold <T>     Minimum COR score cutoff (below -> 0)\n"
        << "  --filter-icons          Exclude tiny icons and extreme-aspect banners\n"
        << "  --include-all-images    Include all images even if filter_banners_and_icons is true\n"
        << "  --json                  Output query results in JSON format\n"
        << "  --serve                 Start local HTTP/AJAX web server for browser queries\n"
        << "  --host <addr>           Bind address for --serve (default: 127.0.0.1)\n"
        << "  --port <N>              TCP port for --serve (default: 8080; implies --serve)\n"
        << "  --web-dir <dir>         Directory containing static index.html (default: web)\n\n"
        << "Inspect options:\n"
        << "  --out-dir <dir>         Output directory for diagrams and HTML (default: data/inspect)\n"
        << "  --top-concepts <N>      Number of concepts in text/HTML summary (default: 15)\n"
        << "  --top-terms <N>         Number of top terms to plot in 2D maps (default: 40)\n"
        << "  --max-doc-labels <N>    Max document labels printed on PNG maps (default: 40)\n"
        << "  --max-tsne-docs <N>     Max documents included in exact t-SNE (default: 300)\n"
        << "  --perplexity <P>        t-SNE perplexity (default: 15.0)\n"
        << "  --tsne-iters <N>        t-SNE optimization iterations (default: 500)\n"
        << "  --no-render             Skip invoking gnuplot (still writes .dat/.gp files)\n"
        << "  --no-html               Skip generating interactive lsi_explorer.html\n";
}

void printResultsText(const std::vector<wii::QueryResultItem>& results,
                      bool hasText,
                      bool hasVisual) {
    if (results.empty()) {
        std::cout << "No matching images found.\n";
        return;
    }

    std::cout << std::fixed << std::setprecision(4);
    for (const auto& r : results) {
        std::cout << "#" << r.rank
                  << " | score=" << r.score;
        if (hasText || hasVisual) {
            bool firstPart = true;
            auto sep = [&]() {
                if (firstPart) {
                    std::cout << " (";
                    firstPart = false;
                } else {
                    std::cout << ", ";
                }
            };
            if (hasText && hasVisual) {
                sep();
                std::cout << "text=" << r.textScore;
                sep();
                std::cout << "visual=" << r.visualScore;
            }
            if (hasVisual) {
                if (r.hasBthScore) {
                    sep();
                    std::cout << "bth=" << r.bthScore << "/h=" << r.hammingDistance;
                }
                if (r.hasWavScore) {
                    sep();
                    std::cout << "wav=" << r.wavScore;
                }
                if (r.hasCorScore) {
                    sep();
                    std::cout << "cor=" << r.corScore;
                }
            }
            if (!firstPart) std::cout << ")";
        }
        std::cout << " | img_id=" << r.imgId
                  << " | size=" << r.width << "x" << r.height
                  << " | path=" << r.imagePath
                  << " | url=" << r.imageUrl;
        if (!r.pageUrl.empty()) {
            std::cout << " | page=" << r.pageUrl;
        }
        std::cout << "\n";
    }
}

void printResultsJson(const std::vector<wii::QueryResultItem>& results) {
    Json::Value root(Json::arrayValue);
    for (const auto& r : results) {
        Json::Value item;
        item["rank"] = r.rank;
        item["img_id"] = r.imgId;
        item["score"] = r.score;
        if (r.hasTextScore) item["text_score"] = r.textScore;
        if (r.hasVisualScore) {
            item["visual_score"] = r.visualScore;
            if (r.hasBthScore) {
                item["bth_score"] = r.bthScore;
                item["hamming_distance"] = r.hammingDistance;
            }
            if (r.hasWavScore) item["wav_score"] = r.wavScore;
            if (r.hasCorScore) item["cor_score"] = r.corScore;
        }
        item["width"] = r.width;
        item["height"] = r.height;
        item["image_path"] = r.imagePath;
        item["image_url"] = r.imageUrl;
        item["page_url"] = r.pageUrl;
        root.append(item);
    }
    Json::StreamWriterBuilder writer;
    writer["indentation"] = "  ";
    std::cout << Json::writeString(writer, root) << "\n";
}

} // namespace

int main(int argc, char* argv[]) {
    std::signal(SIGINT, handleSignal);
    std::signal(SIGTERM, handleSignal);
    std::signal(SIGPIPE, SIG_IGN);

    wii::VisualFeatureEngine::initializeGraphicsLibrary(argc > 0 ? argv[0] : nullptr);
    wii::CurlGlobalGuard curlGuard;

    std::string configPath = "config.json";
    std::string mode;

    // Crawl options
    std::vector<std::string> cliSeeds;
    int cliMaxPages = -1;
    int cliMaxImages = -1;
    int cliConcurrency = -1;
    bool cliSameDomain = false;
    bool cliRetryFailed = false;
    bool cliRecrawl = false;
    bool cliNoRobots = false;
    bool cliNoSitemaps = false;
    bool cliNoIndex = false;

    // Query options
    wii::QueryRequest queryReq;
    bool outputJson = false;
    bool queryServe = false;
    wii::WebServerOptions webOpts;

    // Inspect options
    wii::InspectOptions inspectOpts;

    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        auto requireValue = [&](const std::string& opt) -> std::string {
            if (i + 1 >= argc) {
                throw std::runtime_error("Missing value for option: " + opt);
            }
            return argv[++i];
        };

        try {
            if (arg == "-h" || arg == "--help") {
                printUsage(argv[0]);
                return 0;
            } else if (arg == "-c" || arg == "--config") {
                configPath = requireValue(arg);
            } else if (arg == "--seed") {
                cliSeeds.push_back(requireValue(arg));
            } else if (arg == "--max-pages") {
                cliMaxPages = std::stoi(requireValue(arg));
            } else if (arg == "--max-images") {
                cliMaxImages = std::stoi(requireValue(arg));
            } else if (arg == "--concurrency") {
                cliConcurrency = std::stoi(requireValue(arg));
            } else if (arg == "--same-domain") {
                cliSameDomain = true;
            } else if (arg == "--retry-failed") {
                cliRetryFailed = true;
            } else if (arg == "--recrawl") {
                cliRecrawl = true;
            } else if (arg == "--no-robots") {
                cliNoRobots = true;
            } else if (arg == "--no-sitemaps") {
                cliNoSitemaps = true;
            } else if (arg == "--no-index") {
                cliNoIndex = true;
            } else if (arg == "--text") {
                queryReq.text = requireValue(arg);
            } else if (arg == "--image") {
                queryReq.imagePath = requireValue(arg);
            } else if (arg == "--method") {
                queryReq.textMethod = requireValue(arg);
            } else if (arg == "--fusion") {
                queryReq.fusionMode = requireValue(arg);
            } else if (arg == "--bth-metric") {
                queryReq.bthMetric = requireValue(arg);
            } else if (arg == "--top-k") {
                queryReq.topK = std::stoi(requireValue(arg));
            } else if (arg == "--text-weight") {
                queryReq.textWeight = std::stod(requireValue(arg));
            } else if (arg == "--visual-weight") {
                queryReq.visualWeight = std::stod(requireValue(arg));
            } else if (arg == "--bth-weight") {
                queryReq.bthWeight = std::stod(requireValue(arg));
            } else if (arg == "--wav-weight") {
                queryReq.wavWeight = std::stod(requireValue(arg));
            } else if (arg == "--cor-weight") {
                queryReq.corWeight = std::stod(requireValue(arg));
            } else if (arg == "--text-threshold") {
                queryReq.textThreshold = std::stod(requireValue(arg));
            } else if (arg == "--bth-threshold") {
                queryReq.bthThreshold = std::stod(requireValue(arg));
            } else if (arg == "--wav-threshold") {
                queryReq.wavThreshold = std::stod(requireValue(arg));
            } else if (arg == "--cor-threshold") {
                queryReq.corThreshold = std::stod(requireValue(arg));
            } else if (arg == "--filter-icons") {
                queryReq.filterIconsOverride = true;
            } else if (arg == "--include-all-images") {
                queryReq.filterIconsOverride = false;
            } else if (arg == "--json") {
                outputJson = true;
            } else if (arg == "--serve") {
                queryServe = true;
            } else if (arg == "--host") {
                webOpts.host = requireValue(arg);
                queryServe = true;
            } else if (arg == "--port") {
                webOpts.port = std::stoi(requireValue(arg));
                queryServe = true;
            } else if (arg == "--web-dir") {
                webOpts.webDir = requireValue(arg);
                queryServe = true;
            } else if (arg == "--out-dir") {
                inspectOpts.outDir = requireValue(arg);
            } else if (arg == "--top-concepts") {
                inspectOpts.topConcepts = std::stoi(requireValue(arg));
            } else if (arg == "--top-terms") {
                inspectOpts.topTerms = std::stoi(requireValue(arg));
            } else if (arg == "--max-doc-labels") {
                inspectOpts.maxDocLabels = std::stoi(requireValue(arg));
            } else if (arg == "--max-tsne-docs") {
                inspectOpts.maxTsneDocs = std::stoi(requireValue(arg));
            } else if (arg == "--perplexity") {
                inspectOpts.tsnePerplexity = std::stod(requireValue(arg));
            } else if (arg == "--tsne-iters") {
                inspectOpts.tsneIterations = std::stoi(requireValue(arg));
            } else if (arg == "--no-render") {
                inspectOpts.renderGnuplot = false;
            } else if (arg == "--no-html") {
                inspectOpts.generateHtml = false;
            } else if (!arg.empty() && arg[0] != '-' && mode.empty()) {
                mode = arg;
            } else {
                std::cerr << "Unknown argument: " << arg << "\n";
                printUsage(argv[0]);
                return 1;
            }
        } catch (const std::exception& ex) {
            std::cerr << "Argument error: " << ex.what() << "\n";
            return 1;
        }
    }

    if (mode.empty()) {
        printUsage(argv[0]);
        return 1;
    }

    try {
        if (mode == "init-config") {
            wii::Config defaultCfg;
            defaultCfg.crawler.seed_urls = {"https://example.com/"};
            defaultCfg.saveToFile(configPath);
            std::cout << "Default configuration written to: " << configPath << "\n";
            return 0;
        }

        wii::Config cfg = wii::Config::loadFromFile(configPath);
        cfg.ensureParentDirectories();

        wii::Database db;
        db.open(cfg.database_path);
        db.initializeSchema();

        wii::LsiEngine lsiEngine(cfg);
        wii::VisualFeatureEngine visualEngine(cfg);

        if (mode == "crawl") {
            if (cliMaxPages >= 0) cfg.crawler.max_pages = cliMaxPages;
            if (cliMaxImages >= 0) cfg.crawler.max_images = cliMaxImages;
            if (cliConcurrency > 0) cfg.crawler.concurrency = cliConcurrency;
            if (cliSameDomain) cfg.crawler.same_domain_only = true;
            if (cliNoRobots) cfg.crawler.respect_robots_txt = false;
            if (cliNoSitemaps) cfg.crawler.use_sitemaps = false;

            if (cliRecrawl) {
                int rDocs = db.resetDocumentsForRecrawl();
                std::cout << "[Main] Reset " << rDocs << " document(s) for conditional recrawl\n";
            } else if (cliRetryFailed) {
                auto [rDocs, rImgs] = db.resetFailedResources();
                std::cout << "[Main] Reset failed resources for retry: docs=" << rDocs
                          << ", images=" << rImgs << "\n";
            }

            wii::Crawler crawler(cfg, db, lsiEngine, visualEngine);
            std::vector<std::string> allSeeds = cfg.crawler.seed_urls;
            allSeeds.insert(allSeeds.end(), cliSeeds.begin(), cliSeeds.end());
            if (!allSeeds.empty()) {
                crawler.addSeedUrls(allSeeds);
            }

            std::cout << "[Main] Starting crawl (db: " << cfg.database_path
                      << ", images: " << cfg.images_dir
                      << ", concurrency: " << cfg.crawler.concurrency << ")\n";
            wii::CrawlStats stats = crawler.run(gStopRequested);
            std::cout << "[Main] Crawl finished: pages_ok=" << stats.pagesCrawled
                      << ", pages_err=" << stats.pagesFailed
                      << ", robots_skipped=" << stats.pagesSkippedRobots
                      << ", sitemap_urls=" << stats.sitemapUrlsAdded
                      << ", images_ok=" << stats.imagesDownloaded
                      << ", images_err=" << stats.imagesFailed << "\n";

            if (cfg.crawler.build_index_after_crawl && !cliNoIndex && !gStopRequested.load()) {
                std::cout << "[Main] Building visual (BTH/WAV/COR) and LSI (" << cfg.lsi.method << ") indices...\n";
                visualEngine.buildFeatureDatabase(db);
                lsiEngine.buildLsiRepresentation(db);
            }
            return 0;
        }

        if (mode == "index") {
            std::cout << "[Main] Rebuilding visual (BTH/WAV/COR) and LSI (" << cfg.lsi.method << ") indices...\n";
            visualEngine.buildFeatureDatabase(db);
            if (!lsiEngine.buildLsiRepresentation(db)) {
                return 1;
            }
            return 0;
        }

        if (mode == "query") {
            if (queryServe) {
                webOpts.inspectDir = inspectOpts.outDir;
                wii::WebServer server(cfg, db, lsiEngine, visualEngine);
                return server.run(webOpts, gStopRequested) ? 0 : 1;
            }
            if (queryReq.text.empty() && queryReq.imagePath.empty()) {
                std::cerr << "Error: query mode requires --text <query>, --image <path>, or --serve.\n";
                return 1;
            }

            wii::QueryEngine queryEngine(cfg, db, lsiEngine, visualEngine);
            auto results = queryEngine.execute(queryReq);
            if (outputJson) {
                printResultsJson(results);
            } else {
                printResultsText(results, !queryReq.text.empty(), !queryReq.imagePath.empty());
            }
            return 0;
        }

        if (mode == "inspect") {
            wii::LsiInspector inspector(cfg, db, lsiEngine);
            wii::InspectResult res = inspector.run(inspectOpts);
            if (!res.ok) {
                return 1;
            }
            std::cout << "[Main] Generated " << res.generatedFiles.size()
                      << " file(s) in " << inspectOpts.outDir << "\n";
            for (const auto& png : res.renderedPngs) {
                std::cout << "  [PNG]  " << png << "\n";
            }
            if (inspectOpts.generateHtml) {
                std::cout << "  [HTML] " << inspectOpts.outDir << "/lsi_explorer.html\n";
            }
            return 0;
        }

        std::cerr << "Unknown mode: '" << mode << "'. Expected: crawl, index, query, inspect, or init-config.\n";
        return 1;
    } catch (const std::exception& ex) {
        std::cerr << "Fatal error: " << ex.what() << "\n";
        return 1;
    }
}
