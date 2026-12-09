#include "Config.h"
#include "Tags.h"

#include <filesystem>
#include <fstream>
#include <stdexcept>

#include <json/json.h>

namespace fs = std::filesystem;

namespace wii {

namespace {

std::string readString(const Json::Value& obj, const char* key, const std::string& fallback) {
    if (!obj.isMember(key)) return fallback;
    if (!obj[key].isString()) {
        throw std::runtime_error(std::string("Config field '") + key + "' must be a string");
    }
    return obj[key].asString();
}

int readInt(const Json::Value& obj, const char* key, int fallback) {
    if (!obj.isMember(key)) return fallback;
    if (!obj[key].isIntegral()) {
        throw std::runtime_error(std::string("Config field '") + key + "' must be an integer");
    }
    return obj[key].asInt();
}

double readDouble(const Json::Value& obj, const char* key, double fallback) {
    if (!obj.isMember(key)) return fallback;
    if (!obj[key].isNumeric()) {
        throw std::runtime_error(std::string("Config field '") + key + "' must be numeric");
    }
    return obj[key].asDouble();
}

bool readBool(const Json::Value& obj, const char* key, bool fallback) {
    if (!obj.isMember(key)) return fallback;
    if (!obj[key].isBool()) {
        throw std::runtime_error(std::string("Config field '") + key + "' must be a boolean");
    }
    return obj[key].asBool();
}

} // namespace

Config Config::loadFromFile(const std::string& path) {
    std::ifstream in(path);
    if (!in.is_open()) {
        throw std::runtime_error("Cannot open configuration file: " + path);
    }

    Json::Value root;
    Json::CharReaderBuilder builder;
    std::string errs;
    if (!Json::parseFromStream(builder, in, &root, &errs)) {
        throw std::runtime_error("Failed to parse JSON config '" + path + "': " + errs);
    }
    if (!root.isObject()) {
        throw std::runtime_error("Configuration root must be a JSON object: " + path);
    }

    Config cfg;
    cfg.images_dir = readString(root, "images_dir", cfg.images_dir);
    cfg.database_path = readString(root, "database_path", cfg.database_path);

    if (root.isMember("lsi")) {
        if (!root["lsi"].isObject()) throw std::runtime_error("Config 'lsi' must be an object");
        const auto& lsi = root["lsi"];
        cfg.lsi.method = readString(lsi, "method", cfg.lsi.method);
        cfg.lsi.matrix_path = readString(lsi, "matrix_path", cfg.lsi.matrix_path);
        cfg.lsi.representation_path = readString(lsi, "representation_path", cfg.lsi.representation_path);
        cfg.lsi.concepts = readInt(lsi, "concepts", cfg.lsi.concepts);
        cfg.lsi.sdd_accuracy = static_cast<float>(readDouble(lsi, "sdd_accuracy", cfg.lsi.sdd_accuracy));
        cfg.lsi.sdd_tolerance = static_cast<float>(readDouble(lsi, "sdd_tolerance", cfg.lsi.sdd_tolerance));
        cfg.lsi.sdd_max_inner_its = readInt(lsi, "sdd_max_inner_its", cfg.lsi.sdd_max_inner_its);
        cfg.lsi.sdd_yinit = readInt(lsi, "sdd_yinit", cfg.lsi.sdd_yinit);
    }

    if (root.isMember("visual")) {
        if (!root["visual"].isObject()) throw std::runtime_error("Config 'visual' must be an object");
        const auto& vis = root["visual"];
        cfg.visual.features_path = readString(vis, "features_path", cfg.visual.features_path);
        cfg.visual.wavelet_features_path = readString(vis, "wavelet_features_path", cfg.visual.wavelet_features_path);
        cfg.visual.correlogram_features_path = readString(vis, "correlogram_features_path", cfg.visual.correlogram_features_path);
        cfg.visual.bth_metric = readString(vis, "bth_metric", cfg.visual.bth_metric);
        cfg.visual.wavelet_color_space = readString(vis, "wavelet_color_space", cfg.visual.wavelet_color_space);
        cfg.visual.min_aspect_ratio = readDouble(vis, "min_aspect_ratio", cfg.visual.min_aspect_ratio);
        cfg.visual.max_aspect_ratio = readDouble(vis, "max_aspect_ratio", cfg.visual.max_aspect_ratio);
        cfg.visual.min_mass = readInt(vis, "min_mass", cfg.visual.min_mass);
        cfg.visual.filter_banners_and_icons = readBool(vis, "filter_banners_and_icons", cfg.visual.filter_banners_and_icons);
    }

    if (root.isMember("crawler")) {
        if (!root["crawler"].isObject()) throw std::runtime_error("Config 'crawler' must be an object");
        const auto& cr = root["crawler"];
        if (cr.isMember("seed_urls")) {
            if (!cr["seed_urls"].isArray()) throw std::runtime_error("Config 'seed_urls' must be an array");
            cfg.crawler.seed_urls.clear();
            for (const auto& item : cr["seed_urls"]) {
                if (!item.isString()) throw std::runtime_error("Config 'seed_urls' elements must be strings");
                if (!item.asString().empty()) {
                    cfg.crawler.seed_urls.push_back(item.asString());
                }
            }
        }
        cfg.crawler.max_pages = readInt(cr, "max_pages", cfg.crawler.max_pages);
        cfg.crawler.max_images = readInt(cr, "max_images", cfg.crawler.max_images);
        cfg.crawler.timeout_seconds = readInt(cr, "timeout_seconds", cfg.crawler.timeout_seconds);
        cfg.crawler.concurrency = readInt(cr, "concurrency", cfg.crawler.concurrency);
        cfg.crawler.request_delay_ms = readInt(cr, "request_delay_ms", cfg.crawler.request_delay_ms);
        if (cr.isMember("max_download_bytes")) {
            if (!cr["max_download_bytes"].isUInt64() && !cr["max_download_bytes"].isInt64()) {
                throw std::runtime_error("Config field 'max_download_bytes' must be a positive integer");
            }
            auto v = cr["max_download_bytes"].asInt64();
            if (v <= 0) throw std::runtime_error("Config field 'max_download_bytes' must be > 0");
            cfg.crawler.max_download_bytes = static_cast<size_t>(v);
        }
        cfg.crawler.user_agent = readString(cr, "user_agent", cfg.crawler.user_agent);
        cfg.crawler.accept_language = readString(cr, "accept_language", cfg.crawler.accept_language);
        cfg.crawler.same_domain_only = readBool(cr, "same_domain_only", cfg.crawler.same_domain_only);
        cfg.crawler.follow_redirects = readBool(cr, "follow_redirects", cfg.crawler.follow_redirects);
        cfg.crawler.respect_robots_txt = readBool(cr, "respect_robots_txt", cfg.crawler.respect_robots_txt);
        cfg.crawler.use_sitemaps = readBool(cr, "use_sitemaps", cfg.crawler.use_sitemaps);
        cfg.crawler.max_sitemap_urls = readInt(cr, "max_sitemap_urls", cfg.crawler.max_sitemap_urls);
        cfg.crawler.word_weight_threshold = readInt(cr, "word_weight_threshold", cfg.crawler.word_weight_threshold);
        cfg.crawler.use_english_stopwords = readBool(cr, "use_english_stopwords", cfg.crawler.use_english_stopwords);
        cfg.crawler.use_polish_stopwords = readBool(cr, "use_polish_stopwords", cfg.crawler.use_polish_stopwords);
        cfg.crawler.build_index_after_crawl = readBool(cr, "build_index_after_crawl", cfg.crawler.build_index_after_crawl);
    }

    if (root.isMember("query")) {
        if (!root["query"].isObject()) throw std::runtime_error("Config 'query' must be an object");
        const auto& q = root["query"];
        cfg.query.top_k = readInt(q, "top_k", cfg.query.top_k);
        cfg.query.text_weight = readDouble(q, "text_weight", cfg.query.text_weight);
        cfg.query.visual_weight = readDouble(q, "visual_weight", cfg.query.visual_weight);
        cfg.query.bth_weight = readDouble(q, "bth_weight", cfg.query.bth_weight);
        cfg.query.wav_weight = readDouble(q, "wav_weight", cfg.query.wav_weight);
        cfg.query.cor_weight = readDouble(q, "cor_weight", cfg.query.cor_weight);
        cfg.query.text_method = readString(q, "text_method", cfg.query.text_method);
        cfg.query.fusion_mode = readString(q, "fusion_mode", cfg.query.fusion_mode);
        cfg.query.text_threshold = readDouble(q, "text_threshold", cfg.query.text_threshold);
        cfg.query.bth_threshold = readDouble(q, "bth_threshold", cfg.query.bth_threshold);
        cfg.query.wav_threshold = readDouble(q, "wav_threshold", cfg.query.wav_threshold);
        cfg.query.cor_threshold = readDouble(q, "cor_threshold", cfg.query.cor_threshold);
    }

    // Semantic bounds validation
    std::string lsiMethod = TagsAndStopwords::toLowerAscii(cfg.lsi.method);
    if (lsiMethod != "sdd" && lsiMethod != "svd") {
        throw std::runtime_error("Invalid lsi.method '" + cfg.lsi.method + "' (expected 'sdd' or 'svd')");
    }
    if (cfg.lsi.concepts <= 0) {
        throw std::runtime_error("Config lsi.concepts must be > 0");
    }
    std::string bthMetric = TagsAndStopwords::toLowerAscii(cfg.visual.bth_metric);
    if (bthMetric != "jaccard" && bthMetric != "standard" && bthMetric != "modified") {
        throw std::runtime_error("Invalid visual.bth_metric '" + cfg.visual.bth_metric +
                                 "' (expected 'jaccard', 'standard', or 'modified')");
    }
    cfg.visual.bth_metric = bthMetric;
    std::string wavCs = TagsAndStopwords::toLowerAscii(cfg.visual.wavelet_color_space);
    if (wavCs != "yiq" && wavCs != "rgb") {
        throw std::runtime_error("Invalid visual.wavelet_color_space '" + cfg.visual.wavelet_color_space +
                                 "' (expected 'yiq' or 'rgb')");
    }
    cfg.visual.wavelet_color_space = wavCs;
    if (cfg.visual.min_aspect_ratio <= 0.0 || cfg.visual.max_aspect_ratio < cfg.visual.min_aspect_ratio) {
        throw std::runtime_error("Invalid visual aspect ratio bounds in config");
    }
    if (cfg.visual.min_mass < 0) {
        throw std::runtime_error("Config visual.min_mass must be >= 0");
    }
    if (cfg.crawler.timeout_seconds <= 0) {
        throw std::runtime_error("Config crawler.timeout_seconds must be > 0");
    }
    if (cfg.crawler.concurrency <= 0) {
        throw std::runtime_error("Config crawler.concurrency must be > 0");
    }
    if (cfg.crawler.request_delay_ms < 0) {
        throw std::runtime_error("Config crawler.request_delay_ms must be >= 0");
    }
    if (cfg.query.text_weight < 0.0 || cfg.query.visual_weight < 0.0 ||
        cfg.query.bth_weight < 0.0 || cfg.query.wav_weight < 0.0 || cfg.query.cor_weight < 0.0) {
        throw std::runtime_error("Config query weights must be >= 0");
    }
    if (cfg.query.text_threshold < 0.0 || cfg.query.bth_threshold < 0.0 ||
        cfg.query.wav_threshold < 0.0 || cfg.query.cor_threshold < 0.0) {
        throw std::runtime_error("Config query thresholds must be >= 0");
    }
    std::string qMethod = TagsAndStopwords::toLowerAscii(cfg.query.text_method);
    if (qMethod != "lsi" && qMethod != "vsm") {
        throw std::runtime_error("Invalid query.text_method '" + cfg.query.text_method + "' (expected 'lsi' or 'vsm')");
    }
    cfg.query.text_method = qMethod;
    std::string fusionMode = TagsAndStopwords::toLowerAscii(cfg.query.fusion_mode);
    if (fusionMode != "additive" && fusionMode != "multiplicative" && fusionMode != "two-stage") {
        throw std::runtime_error("Invalid query.fusion_mode '" + cfg.query.fusion_mode +
                                 "' (expected 'additive', 'multiplicative', or 'two-stage')");
    }
    cfg.query.fusion_mode = fusionMode;

    return cfg;
}

void Config::saveToFile(const std::string& path) const {
    Json::Value root;
    root["images_dir"] = images_dir;
    root["database_path"] = database_path;

    Json::Value lsiNode;
    lsiNode["method"] = lsi.method;
    lsiNode["matrix_path"] = lsi.matrix_path;
    lsiNode["representation_path"] = lsi.representation_path;
    lsiNode["concepts"] = lsi.concepts;
    lsiNode["sdd_accuracy"] = lsi.sdd_accuracy;
    lsiNode["sdd_tolerance"] = lsi.sdd_tolerance;
    lsiNode["sdd_max_inner_its"] = lsi.sdd_max_inner_its;
    lsiNode["sdd_yinit"] = lsi.sdd_yinit;
    root["lsi"] = lsiNode;

    Json::Value visNode;
    visNode["features_path"] = visual.features_path;
    visNode["wavelet_features_path"] = visual.wavelet_features_path;
    visNode["correlogram_features_path"] = visual.correlogram_features_path;
    visNode["bth_metric"] = visual.bth_metric;
    visNode["wavelet_color_space"] = visual.wavelet_color_space;
    visNode["min_aspect_ratio"] = visual.min_aspect_ratio;
    visNode["max_aspect_ratio"] = visual.max_aspect_ratio;
    visNode["min_mass"] = visual.min_mass;
    visNode["filter_banners_and_icons"] = visual.filter_banners_and_icons;
    root["visual"] = visNode;

    Json::Value crNode;
    Json::Value seeds(Json::arrayValue);
    for (const auto& u : crawler.seed_urls) {
        seeds.append(u);
    }
    crNode["seed_urls"] = seeds;
    crNode["max_pages"] = crawler.max_pages;
    crNode["max_images"] = crawler.max_images;
    crNode["timeout_seconds"] = crawler.timeout_seconds;
    crNode["concurrency"] = crawler.concurrency;
    crNode["request_delay_ms"] = crawler.request_delay_ms;
    crNode["max_download_bytes"] = static_cast<Json::UInt64>(crawler.max_download_bytes);
    crNode["user_agent"] = crawler.user_agent;
    crNode["accept_language"] = crawler.accept_language;
    crNode["same_domain_only"] = crawler.same_domain_only;
    crNode["follow_redirects"] = crawler.follow_redirects;
    crNode["respect_robots_txt"] = crawler.respect_robots_txt;
    crNode["use_sitemaps"] = crawler.use_sitemaps;
    crNode["max_sitemap_urls"] = crawler.max_sitemap_urls;
    crNode["word_weight_threshold"] = crawler.word_weight_threshold;
    crNode["use_english_stopwords"] = crawler.use_english_stopwords;
    crNode["use_polish_stopwords"] = crawler.use_polish_stopwords;
    crNode["build_index_after_crawl"] = crawler.build_index_after_crawl;
    root["crawler"] = crNode;

    Json::Value qNode;
    qNode["top_k"] = query.top_k;
    qNode["text_weight"] = query.text_weight;
    qNode["visual_weight"] = query.visual_weight;
    qNode["bth_weight"] = query.bth_weight;
    qNode["wav_weight"] = query.wav_weight;
    qNode["cor_weight"] = query.cor_weight;
    qNode["text_method"] = query.text_method;
    qNode["fusion_mode"] = query.fusion_mode;
    qNode["text_threshold"] = query.text_threshold;
    qNode["bth_threshold"] = query.bth_threshold;
    qNode["wav_threshold"] = query.wav_threshold;
    qNode["cor_threshold"] = query.cor_threshold;
    root["query"] = qNode;

    fs::path p(path);
    if (p.has_parent_path()) {
        fs::create_directories(p.parent_path());
    }
    std::ofstream out(path);
    if (!out.is_open()) {
        throw std::runtime_error("Cannot write configuration file: " + path);
    }
    Json::StreamWriterBuilder writer;
    writer["indentation"] = "  ";
    out << Json::writeString(writer, root) << "\n";
}

void Config::ensureParentDirectories() const {
    auto ensureDir = [](const std::string& dirPath) {
        if (!dirPath.empty()) {
            fs::create_directories(fs::path(dirPath));
        }
    };
    auto ensureParent = [](const std::string& filePath) {
        fs::path p(filePath);
        if (p.has_parent_path() && !p.parent_path().empty()) {
            fs::create_directories(p.parent_path());
        }
    };

    ensureDir(images_dir);
    ensureParent(database_path);
    ensureParent(lsi.matrix_path);
    ensureParent(lsi.representation_path);
    ensureParent(visual.features_path);
    ensureParent(visual.wavelet_features_path);
    ensureParent(visual.correlogram_features_path);
}

} // namespace wii
