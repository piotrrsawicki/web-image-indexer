#include "WebServer.h"
#include "Tags.h"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <sstream>
#include <vector>

#include <json/json.h>

namespace fs = std::filesystem;

namespace wii {

namespace {

constexpr size_t kMaxHeaderBytes = 64 * 1024;
constexpr size_t kMaxBodyBytes = 20 * 1024 * 1024; // 20 MB max upload

struct RawHttpRequest {
    std::string method;
    std::string rawTarget;
    std::string path;
    std::map<std::string, std::string> queryParams;
    std::map<std::string, std::string> headers; // lowercase keys
    std::string body;
};

struct RawHttpResponse {
    int status = 200;
    std::string statusText = "OK";
    std::string contentType = "text/plain; charset=utf-8";
    std::string body;
    std::string cacheControl;
};

struct TempFileGuard {
    fs::path path;
    ~TempFileGuard() {
        if (!path.empty()) {
            std::error_code ec;
            fs::remove(path, ec);
        }
    }
};

std::string urlDecode(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '+') {
            out.push_back(' ');
        } else if (s[i] == '%' && i + 2 < s.size() &&
                   std::isxdigit(static_cast<unsigned char>(s[i + 1])) &&
                   std::isxdigit(static_cast<unsigned char>(s[i + 2]))) {
            int hi = std::isdigit(static_cast<unsigned char>(s[i + 1]))
                         ? (s[i + 1] - '0')
                         : (std::tolower(static_cast<unsigned char>(s[i + 1])) - 'a' + 10);
            int lo = std::isdigit(static_cast<unsigned char>(s[i + 2]))
                         ? (s[i + 2] - '0')
                         : (std::tolower(static_cast<unsigned char>(s[i + 2])) - 'a' + 10);
            out.push_back(static_cast<char>((hi << 4) | lo));
            i += 2;
        } else {
            out.push_back(s[i]);
        }
    }
    return out;
}

std::map<std::string, std::string> parseQueryString(const std::string& qs) {
    std::map<std::string, std::string> params;
    size_t pos = 0;
    while (pos < qs.size()) {
        size_t amp = qs.find('&', pos);
        std::string pair = (amp == std::string::npos) ? qs.substr(pos) : qs.substr(pos, amp - pos);
        if (!pair.empty()) {
            size_t eq = pair.find('=');
            if (eq == std::string::npos) {
                params[urlDecode(pair)] = "";
            } else {
                params[urlDecode(pair.substr(0, eq))] = urlDecode(pair.substr(eq + 1));
            }
        }
        if (amp == std::string::npos) break;
        pos = amp + 1;
    }
    return params;
}

bool isSafeBasename(const std::string& name) {
    if (name.empty() || name == "." || name == "..") return false;
    for (unsigned char c : name) {
        if (c == '/' || c == '\\' || c == '\0') return false;
        if (!(std::isalnum(c) || c == '.' || c == '_' || c == '-')) return false;
    }
    return true;
}

std::string mimeTypeForPath(const fs::path& p) {
    std::string ext = TagsAndStopwords::toLowerAscii(p.extension().string());
    if (ext == ".html" || ext == ".htm") return "text/html; charset=utf-8";
    if (ext == ".css") return "text/css; charset=utf-8";
    if (ext == ".js") return "application/javascript; charset=utf-8";
    if (ext == ".json") return "application/json; charset=utf-8";
    if (ext == ".jpg" || ext == ".jpeg" || ext == ".jfif") return "image/jpeg";
    if (ext == ".png") return "image/png";
    if (ext == ".gif") return "image/gif";
    if (ext == ".webp") return "image/webp";
    if (ext == ".bmp") return "image/bmp";
    if (ext == ".tif" || ext == ".tiff") return "image/tiff";
    if (ext == ".svg") return "image/svg+xml";
    if (ext == ".txt") return "text/plain; charset=utf-8";
    return "application/octet-stream";
}

bool readWholeFile(const fs::path& p, std::string& out) {
    std::ifstream in(p, std::ios::binary);
    if (!in.is_open()) return false;
    std::ostringstream oss;
    oss << in.rdbuf();
    out = oss.str();
    return true;
}

bool decodeBase64(const std::string& input, std::string& out) {
    static const int8_t kTable[256] = {
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,62,-1,-1,-1,63,
        52,53,54,55,56,57,58,59,60,61,-1,-1,-1,-2,-1,-1,
        -1, 0, 1, 2, 3, 4, 5, 6, 7, 8, 9,10,11,12,13,14,
        15,16,17,18,19,20,21,22,23,24,25,-1,-1,-1,-1,-1,
        -1,26,27,28,29,30,31,32,33,34,35,36,37,38,39,40,
        41,42,43,44,45,46,47,48,49,50,51,-1,-1,-1,-1,-1,
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1
    };

    out.clear();
    out.reserve((input.size() * 3) / 4);
    uint32_t val = 0;
    int valb = -8;
    for (unsigned char c : input) {
        if (std::isspace(c)) continue;
        int8_t d = kTable[c];
        if (d == -2) break; // '=' padding
        if (d < 0) return false;
        val = (val << 6) | static_cast<uint32_t>(d);
        valb += 6;
        if (valb >= 0) {
            out.push_back(static_cast<char>((val >> valb) & 0xFFu));
            valb -= 8;
        }
    }
    return !out.empty();
}

bool sendAll(int fd, const char* data, size_t len) {
    size_t sent = 0;
    while (sent < len) {
        ssize_t n = send(fd, data + sent, len - sent, MSG_NOSIGNAL);
        if (n <= 0) return false;
        sent += static_cast<size_t>(n);
    }
    return true;
}

void sendHttpResponse(int fd, const RawHttpResponse& resp) {
    std::ostringstream hdr;
    hdr << "HTTP/1.1 " << resp.status << " " << resp.statusText << "\r\n"
        << "Content-Type: " << resp.contentType << "\r\n"
        << "Content-Length: " << resp.body.size() << "\r\n"
        << "X-Content-Type-Options: nosniff\r\n"
        << "Connection: close\r\n";
    if (!resp.cacheControl.empty()) {
        hdr << "Cache-Control: " << resp.cacheControl << "\r\n";
    }
    hdr << "\r\n";
    std::string headerStr = hdr.str();
    if (sendAll(fd, headerStr.data(), headerStr.size()) && !resp.body.empty()) {
        sendAll(fd, resp.body.data(), resp.body.size());
    }
}

RawHttpResponse makeJsonResponse(int status, const std::string& statusText, const Json::Value& val) {
    RawHttpResponse resp;
    resp.status = status;
    resp.statusText = statusText;
    resp.contentType = "application/json; charset=utf-8";
    resp.cacheControl = "no-store";
    Json::StreamWriterBuilder writer;
    writer["indentation"] = "";
    resp.body = Json::writeString(writer, val);
    return resp;
}

RawHttpResponse makeErrorJson(int status, const std::string& statusText, const std::string& message) {
    Json::Value err;
    err["error"] = message;
    return makeJsonResponse(status, statusText, err);
}

bool readHttpRequest(int fd, RawHttpRequest& req, int& outErrStatus) {
    outErrStatus = 400;
    std::string raw;
    raw.reserve(4096);
    char buf[8192];

    size_t headerEnd = std::string::npos;
    while (headerEnd == std::string::npos) {
        ssize_t n = recv(fd, buf, sizeof(buf), 0);
        if (n <= 0) return false;
        raw.append(buf, static_cast<size_t>(n));
        headerEnd = raw.find("\r\n\r\n");
        if (raw.size() > kMaxHeaderBytes && headerEnd == std::string::npos) {
            outErrStatus = 431;
            return false;
        }
    }

    std::string headerBlock = raw.substr(0, headerEnd);
    std::istringstream iss(headerBlock);
    std::string requestLine;
    if (!std::getline(iss, requestLine)) return false;
    if (!requestLine.empty() && requestLine.back() == '\r') requestLine.pop_back();

    std::istringstream rl(requestLine);
    std::string httpVer;
    if (!(rl >> req.method >> req.rawTarget >> httpVer)) return false;

    size_t qPos = req.rawTarget.find('?');
    if (qPos == std::string::npos) {
        req.path = req.rawTarget;
    } else {
        req.path = req.rawTarget.substr(0, qPos);
        req.queryParams = parseQueryString(req.rawTarget.substr(qPos + 1));
    }

    std::string line;
    while (std::getline(iss, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        size_t colon = line.find(':');
        if (colon == std::string::npos) continue;
        std::string key = TagsAndStopwords::toLowerAscii(TagsAndStopwords::trimWhitespace(line.substr(0, colon)));
        std::string val = TagsAndStopwords::trimWhitespace(line.substr(colon + 1));
        req.headers[key] = val;
    }

    // Handle Expect: 100-continue
    auto expIt = req.headers.find("expect");
    if (expIt != req.headers.end() &&
        TagsAndStopwords::toLowerAscii(expIt->second).find("100-continue") != std::string::npos) {
        const char* cont = "HTTP/1.1 100 Continue\r\n\r\n";
        sendAll(fd, cont, std::strlen(cont));
    }

    size_t contentLength = 0;
    auto clIt = req.headers.find("content-length");
    if (clIt != req.headers.end()) {
        try {
            long long cl = std::stoll(clIt->second);
            if (cl < 0 || static_cast<size_t>(cl) > kMaxBodyBytes) {
                outErrStatus = 413;
                return false;
            }
            contentLength = static_cast<size_t>(cl);
        } catch (...) {
            outErrStatus = 400;
            return false;
        }
    }

    req.body = raw.substr(headerEnd + 4);
    while (req.body.size() < contentLength) {
        size_t remaining = contentLength - req.body.size();
        ssize_t n = recv(fd, buf, std::min(sizeof(buf), remaining), 0);
        if (n <= 0) return false;
        req.body.append(buf, static_cast<size_t>(n));
    }
    if (req.body.size() > contentLength && contentLength > 0) {
        req.body.resize(contentLength);
    }
    return true;
}

void serveStaticFile(int clientFd,
                     const fs::path& filePath,
                     const std::string& cacheControl,
                     const std::string& notFoundMessage) {
    std::string content;
    if (!readWholeFile(filePath, content)) {
        sendHttpResponse(clientFd, makeErrorJson(404, "Not Found", notFoundMessage));
        return;
    }
    RawHttpResponse resp;
    resp.contentType = mimeTypeForPath(filePath);
    resp.cacheControl = cacheControl;
    resp.body = std::move(content);
    sendHttpResponse(clientFd, resp);
}

void parseGetQueryParams(const std::map<std::string, std::string>& params,
                         QueryRequest& qReq,
                         std::optional<image_id_t>& outSimilarToId) {
    auto readStr = [&](const char* key, std::string& dst) {
        auto it = params.find(key);
        if (it != params.end()) dst = it->second;
    };
    auto readDouble = [&](const char* key, double& dst) {
        auto it = params.find(key);
        if (it != params.end() && !it->second.empty()) dst = std::stod(it->second);
    };

    readStr("text", qReq.text);
    readStr("method", qReq.textMethod);
    readStr("fusion_mode", qReq.fusionMode);
    readStr("bth_metric", qReq.bthMetric);

    if (auto it = params.find("top_k"); it != params.end() && !it->second.empty()) {
        qReq.topK = std::stoi(it->second);
    }

    readDouble("text_weight", qReq.textWeight);
    readDouble("visual_weight", qReq.visualWeight);
    readDouble("bth_weight", qReq.bthWeight);
    readDouble("wav_weight", qReq.wavWeight);
    readDouble("cor_weight", qReq.corWeight);
    readDouble("text_threshold", qReq.textThreshold);
    readDouble("bth_threshold", qReq.bthThreshold);
    readDouble("wav_threshold", qReq.wavThreshold);
    readDouble("cor_threshold", qReq.corThreshold);

    if (auto it = params.find("filter_icons"); it != params.end() && !it->second.empty()) {
        std::string v = TagsAndStopwords::toLowerAscii(it->second);
        qReq.filterIconsOverride = (v == "1" || v == "true");
    }
    if (auto it = params.find("similar_to"); it != params.end() && !it->second.empty()) {
        outSimilarToId = static_cast<image_id_t>(std::stoi(it->second));
    }
}

void parsePostQueryFields(const Json::Value& bodyJson,
                          QueryRequest& qReq,
                          std::optional<image_id_t>& outSimilarToId) {
    auto readStr = [&](const char* key, std::string& dst) {
        if (bodyJson.isMember(key) && bodyJson[key].isString()) dst = bodyJson[key].asString();
    };
    auto readDouble = [&](const char* key, double& dst) {
        if (bodyJson.isMember(key) && bodyJson[key].isNumeric()) dst = bodyJson[key].asDouble();
    };

    readStr("text", qReq.text);
    readStr("method", qReq.textMethod);
    readStr("fusion_mode", qReq.fusionMode);
    readStr("bth_metric", qReq.bthMetric);

    if (bodyJson.isMember("top_k") && bodyJson["top_k"].isIntegral()) {
        qReq.topK = bodyJson["top_k"].asInt();
    }

    readDouble("text_weight", qReq.textWeight);
    readDouble("visual_weight", qReq.visualWeight);
    readDouble("bth_weight", qReq.bthWeight);
    readDouble("wav_weight", qReq.wavWeight);
    readDouble("cor_weight", qReq.corWeight);
    readDouble("text_threshold", qReq.textThreshold);
    readDouble("bth_threshold", qReq.bthThreshold);
    readDouble("wav_threshold", qReq.wavThreshold);
    readDouble("cor_threshold", qReq.corThreshold);

    if (bodyJson.isMember("filter_icons") && bodyJson["filter_icons"].isBool()) {
        qReq.filterIconsOverride = bodyJson["filter_icons"].asBool();
    }
    if (bodyJson.isMember("similar_to_img_id") && bodyJson["similar_to_img_id"].isIntegral()) {
        outSimilarToId = static_cast<image_id_t>(bodyJson["similar_to_img_id"].asInt());
    }
}

Json::Value serializeQueryResponseJson(const std::vector<QueryResultItem>& results,
                                       const QueryRequest& qReq,
                                       double elapsedMs) {
    Json::Value respJson;
    respJson["elapsed_ms"] = elapsedMs;
    respJson["count"] = static_cast<int>(results.size());
    respJson["has_text"] = !qReq.text.empty();
    respJson["has_visual"] = !qReq.imagePath.empty();

    Json::Value arr(Json::arrayValue);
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
        item["image_web_url"] = "/images/" + fs::path(r.imagePath).filename().string();
        item["image_url"] = r.imageUrl;
        item["page_url"] = r.pageUrl;
        arr.append(item);
    }
    respJson["results"] = arr;
    return respJson;
}

} // namespace

WebServer::WebServer(const Config& config,
                     Database& db,
                     LsiEngine& lsiEngine,
                     VisualFeatureEngine& visualEngine)
    : config_(config),
      db_(db),
      lsiEngine_(lsiEngine),
      visualEngine_(visualEngine),
      queryEngine_(config, db, lsiEngine, visualEngine) {}

std::string WebServer::resolveWebDir(const std::string& requestedDir) const {
    if (fs::exists(fs::path(requestedDir) / "index.html")) {
        return requestedDir;
    }
    if (fs::exists(fs::path("..") / requestedDir / "index.html")) {
        return (fs::path("..") / requestedDir).string();
    }
    return requestedDir;
}

bool WebServer::run(const WebServerOptions& options, std::atomic<bool>& stopFlag) {
    // Pre-load LSI representation once at startup so AJAX queries respond in milliseconds
    lsiEngine_.loadLsiRepresentation();

    std::string webDir = resolveWebDir(options.webDir);
    if (!fs::exists(fs::path(webDir) / "index.html")) {
        std::cerr << "[Web] Warning: static UI not found at "
                  << (fs::path(webDir) / "index.html").string()
                  << " (API endpoints will still work; pass --web-dir <path>).\n";
    }

    int listenFd = socket(AF_INET, SOCK_STREAM, 0);
    if (listenFd < 0) {
        std::cerr << "[Web] Failed to create TCP socket.\n";
        return false;
    }

    int opt = 1;
    setsockopt(listenFd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(static_cast<uint16_t>(options.port));
    if (options.host.empty() || options.host == "0.0.0.0") {
        addr.sin_addr.s_addr = INADDR_ANY;
    } else if (inet_pton(AF_INET, options.host.c_str(), &addr.sin_addr) != 1) {
        std::cerr << "[Web] Invalid bind address: " << options.host << "\n";
        close(listenFd);
        return false;
    }

    if (bind(listenFd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) < 0) {
        std::cerr << "[Web] Failed to bind " << options.host << ":" << options.port
                  << " (" << std::strerror(errno) << ")\n";
        close(listenFd);
        return false;
    }

    if (listen(listenFd, 32) < 0) {
        std::cerr << "[Web] Failed to listen on socket.\n";
        close(listenFd);
        return false;
    }

    sockaddr_in actualAddr{};
    socklen_t actualLen = sizeof(actualAddr);
    if (getsockname(listenFd, reinterpret_cast<sockaddr*>(&actualAddr), &actualLen) == 0) {
        boundPort_.store(ntohs(actualAddr.sin_port));
    } else {
        boundPort_.store(options.port);
    }

    std::cout << "[Web] Query server listening on http://" << options.host << ":"
              << boundPort_.load() << "/\n"
              << "[Web] Static UI dir: " << webDir << " | Images dir: " << config_.images_dir << "\n"
              << "[Web] Press Ctrl+C to stop.\n" << std::flush;

    while (!stopFlag.load()) {
        pollfd pfd{};
        pfd.fd = listenFd;
        pfd.events = POLLIN;
        int rc = poll(&pfd, 1, 200);
        if (rc < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (rc == 0) continue;

        if (pfd.revents & POLLIN) {
            sockaddr_in clientAddr{};
            socklen_t clientLen = sizeof(clientAddr);
            int clientFd = accept(listenFd, reinterpret_cast<sockaddr*>(&clientAddr), &clientLen);
            if (clientFd < 0) continue;

            timeval tv{};
            tv.tv_sec = 10;
            tv.tv_usec = 0;
            setsockopt(clientFd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
            setsockopt(clientFd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

            handleClient(clientFd, webDir, options.inspectDir);
            close(clientFd);
        }
    }

    close(listenFd);
    std::cout << "\n[Web] Server stopped.\n";
    return true;
}

void WebServer::handleClient(int clientFd,
                             const std::string& resolvedWebDir,
                             const std::string& inspectDir) {
    RawHttpRequest req;
    int errStatus = 400;
    if (!readHttpRequest(clientFd, req, errStatus)) {
        sendHttpResponse(clientFd, makeErrorJson(errStatus, "Bad Request", "Malformed or oversized HTTP request"));
        return;
    }

    // 1. Static frontend index page: GET / or GET /index.html
    if (req.method == "GET" && (req.path == "/" || req.path == "/index.html")) {
        serveStaticFile(clientFd, fs::path(resolvedWebDir) / "index.html",
                        "no-cache", "Frontend index.html not found");
        return;
    }

    // 2. Serve indexed images safely: GET /images/<basename>
    if (req.method == "GET" && req.path.rfind("/images/", 0) == 0) {
        std::string fname = urlDecode(req.path.substr(8));
        if (!isSafeBasename(fname)) {
            sendHttpResponse(clientFd, makeErrorJson(400, "Bad Request", "Invalid image filename"));
            return;
        }
        serveStaticFile(clientFd, fs::path(config_.images_dir) / fname,
                        "public, max-age=3600", "Image not found");
        return;
    }

    // 3. Serve inspect visualizations if generated: GET /inspect/<basename>
    if (req.method == "GET" && req.path.rfind("/inspect/", 0) == 0) {
        std::string fname = urlDecode(req.path.substr(9));
        if (!isSafeBasename(fname)) {
            sendHttpResponse(clientFd, makeErrorJson(400, "Bad Request", "Invalid inspect filename"));
            return;
        }
        serveStaticFile(clientFd, fs::path(inspectDir) / fname,
                        "no-cache", "Inspect artifact not found");
        return;
    }

    // 4. Corpus info endpoint: GET /api/info
    if (req.method == "GET" && req.path == "/api/info") {
        Json::Value info;
        info["docs_count"] = db_.getIndexedDocumentCount();
        info["total_docs"] = db_.getDocumentCount();
        info["words_count"] = db_.getWordCount();
        info["images_count"] = static_cast<int>(db_.getDownloadedImages().size());
        info["lsi_format"] = lsiEngine_.loadedFormat().empty() ? config_.lsi.method : lsiEngine_.loadedFormat();
        info["lsi_concepts"] = lsiEngine_.numConcepts();
        info["default_method"] = config_.query.text_method;
        info["default_fusion_mode"] = config_.query.fusion_mode;
        info["default_bth_metric"] = config_.visual.bth_metric;
        info["default_top_k"] = config_.query.top_k;
        info["default_text_weight"] = config_.query.text_weight;
        info["default_visual_weight"] = config_.query.visual_weight;
        info["default_bth_weight"] = config_.query.bth_weight;
        info["default_wav_weight"] = config_.query.wav_weight;
        info["default_cor_weight"] = config_.query.cor_weight;
        info["default_text_threshold"] = config_.query.text_threshold;
        info["default_bth_threshold"] = config_.query.bth_threshold;
        info["default_wav_threshold"] = config_.query.wav_threshold;
        info["default_cor_threshold"] = config_.query.cor_threshold;
        info["filter_banners_and_icons"] = config_.visual.filter_banners_and_icons;
        info["has_bth_index"] = fs::exists(config_.visual.features_path);
        info["has_wav_index"] = fs::exists(config_.visual.wavelet_features_path);
        info["has_cor_index"] = fs::exists(config_.visual.correlogram_features_path);
        info["has_inspect_html"] = fs::exists(fs::path(inspectDir) / "lsi_explorer.html");
        sendHttpResponse(clientFd, makeJsonResponse(200, "OK", info));
        return;
    }

    // 5. Query API: GET /api/query or POST /api/query (JSON body with optional base64 query image)
    if (req.path == "/api/query" && (req.method == "GET" || req.method == "POST")) {
        QueryRequest qReq;
        TempFileGuard uploadedTmp;
        std::optional<image_id_t> similarToId;

        try {
            if (req.method == "GET") {
                parseGetQueryParams(req.queryParams, qReq, similarToId);
            } else {
                Json::Value bodyJson;
                Json::CharReaderBuilder builder;
                std::string errs;
                std::istringstream iss(req.body);
                if (!Json::parseFromStream(builder, iss, &bodyJson, &errs) || !bodyJson.isObject()) {
                    sendHttpResponse(clientFd, makeErrorJson(400, "Bad Request", "Invalid JSON request body"));
                    return;
                }
                parsePostQueryFields(bodyJson, qReq, similarToId);

                if (bodyJson.isMember("image_base64") && bodyJson["image_base64"].isString() &&
                    !bodyJson["image_base64"].asString().empty()) {
                    std::string b64 = bodyJson["image_base64"].asString();
                    std::string ext = ".img";

                    // Strip optional data URI prefix (e.g. "data:image/png;base64,...")
                    size_t comma = b64.find(',');
                    if (comma != std::string::npos && b64.rfind("data:", 0) == 0) {
                        std::string header = b64.substr(5, comma - 5);
                        size_t semi = header.find(';');
                        std::string ct = (semi == std::string::npos) ? header : header.substr(0, semi);
                        std::string mapped = TagsAndStopwords::extensionFromContentType(ct);
                        if (!mapped.empty()) ext = mapped;
                        b64 = b64.substr(comma + 1);
                    } else if (bodyJson.isMember("image_filename") && bodyJson["image_filename"].isString()) {
                        std::string candidateExt = TagsAndStopwords::toLowerAscii(
                            fs::path(bodyJson["image_filename"].asString()).extension().string());
                        if (TagsAndStopwords::isImageExtension(candidateExt)) ext = candidateExt;
                    }

                    std::string decodedBytes;
                    if (!decodeBase64(b64, decodedBytes)) {
                        sendHttpResponse(clientFd, makeErrorJson(400, "Bad Request", "Invalid base64 image payload"));
                        return;
                    }

                    uint64_t seq = ++uploadCounter_;
                    fs::path tmpPath = fs::temp_directory_path() /
                                       ("wii_query_" + std::to_string(getpid()) + "_" + std::to_string(seq) + ext);
                    std::ofstream out(tmpPath, std::ios::binary | std::ios::trunc);
                    if (!out.is_open()) {
                        sendHttpResponse(clientFd, makeErrorJson(500, "Internal Server Error", "Cannot create temporary upload file"));
                        return;
                    }
                    out.write(decodedBytes.data(), static_cast<std::streamsize>(decodedBytes.size()));
                    out.close();

                    uploadedTmp.path = tmpPath;
                    qReq.imagePath = tmpPath.string();
                    similarToId.reset(); // Uploaded image takes precedence over similar_to_img_id
                }
            }

            if (similarToId.has_value()) {
                auto imgRec = db_.getImageById(*similarToId);
                if (!imgRec.has_value() || imgRec->name.empty()) {
                    sendHttpResponse(clientFd, makeErrorJson(404, "Not Found", "Reference image ID not found"));
                    return;
                }
                qReq.imagePath = (fs::path(config_.images_dir) / imgRec->name).string();
            }

            if (qReq.text.empty() && qReq.imagePath.empty()) {
                sendHttpResponse(clientFd, makeErrorJson(400, "Bad Request", "Provide at least text or an image to search"));
                return;
            }

            auto t0 = std::chrono::steady_clock::now();
            auto results = queryEngine_.execute(qReq);
            auto t1 = std::chrono::steady_clock::now();
            double elapsedMs = std::chrono::duration<double, std::milli>(t1 - t0).count();

            Json::Value respJson = serializeQueryResponseJson(results, qReq, elapsedMs);
            sendHttpResponse(clientFd, makeJsonResponse(200, "OK", respJson));
        } catch (const std::exception& ex) {
            sendHttpResponse(clientFd, makeErrorJson(400, "Bad Request", ex.what()));
        }
        return;
    }

    sendHttpResponse(clientFd, makeErrorJson(404, "Not Found", "Endpoint not found: " + req.path));
}

} // namespace wii
