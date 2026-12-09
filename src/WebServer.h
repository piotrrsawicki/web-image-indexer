#pragma once

#include "Config.h"
#include "Database.h"
#include "LsiEngine.h"
#include "QueryEngine.h"
#include "VisualFeatures.h"

#include <atomic>
#include <string>

namespace wii {

struct WebServerOptions {
    std::string host = "127.0.0.1";
    int port = 8080;
    std::string webDir = "web";
    std::string inspectDir = "data/inspect";
};

// Lightweight, zero-dependency POSIX HTTP/1.1 web server for interactive browser-based querying.
// Serves static HTML/JS/CSS from webDir, indexed images from config.images_dir,
// and JSON AJAX endpoints (/api/info, /api/query).
class WebServer {
public:
    WebServer(const Config& config,
              Database& db,
              LsiEngine& lsiEngine,
              VisualFeatureEngine& visualEngine);

    // Starts the blocking HTTP server loop until stopFlag becomes true.
    // Returns true on clean shutdown, false if socket bind/listen failed.
    bool run(const WebServerOptions& options, std::atomic<bool>& stopFlag);

    // Bound port (useful when port=0 is requested in tests).
    int boundPort() const { return boundPort_.load(); }

private:
    Config config_;
    Database& db_;
    LsiEngine& lsiEngine_;
    VisualFeatureEngine& visualEngine_;
    QueryEngine queryEngine_;
    std::atomic<int> boundPort_{0};
    std::atomic<uint64_t> uploadCounter_{0};

    std::string resolveWebDir(const std::string& requestedDir) const;
    void handleClient(int clientFd, const std::string& resolvedWebDir, const std::string& inspectDir);
};

} // namespace wii
