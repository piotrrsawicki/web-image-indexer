#pragma once

#include <string>
#include <vector>

namespace wii {

struct LsiConfig {
    std::string method = "sdd"; // "sdd" or "svd"
    std::string matrix_path = "data/termdoc.mtx";
    std::string representation_path = "data/termdoc.sdd";
    int concepts = 100;
    float sdd_accuracy = 0.0f;
    float sdd_tolerance = 0.01f;
    int sdd_max_inner_its = 100;
    int sdd_yinit = 1;
};

struct VisualConfig {
    std::string features_path = "data/features.bth";
    std::string wavelet_features_path = "data/features.wht";
    std::string correlogram_features_path = "data/features.cor";
    std::string bth_metric = "jaccard";     // "jaccard", "standard", or "modified"
    std::string wavelet_color_space = "yiq"; // "yiq" or "rgb"
    double min_aspect_ratio = 0.3;
    double max_aspect_ratio = 3.0;
    int min_mass = 10000;
    bool filter_banners_and_icons = false;
};

struct CrawlerConfig {
    std::vector<std::string> seed_urls;
    int max_pages = 50;
    int max_images = 200;
    int timeout_seconds = 20;
    int concurrency = 4;
    int request_delay_ms = 200;
    size_t max_download_bytes = 15 * 1024 * 1024;
    std::string user_agent = "WebImageIndexer/1.0 (+Linux; libcurl)";
    std::string accept_language = "en-US,en;q=0.9,pl;q=0.8";
    bool same_domain_only = false;
    bool follow_redirects = true;
    bool respect_robots_txt = true;
    bool use_sitemaps = true;
    int max_sitemap_urls = 500;
    int word_weight_threshold = 0;
    bool use_english_stopwords = true;
    bool use_polish_stopwords = false;
    bool build_index_after_crawl = true;
};

struct QueryConfig {
    int top_k = 20;
    double text_weight = 0.5;
    double visual_weight = 0.5;
    double bth_weight = 0.5;
    double wav_weight = 0.3;
    double cor_weight = 0.2;
    std::string text_method = "lsi";        // "lsi" or "vsm"
    std::string fusion_mode = "additive";   // "additive", "multiplicative", or "two-stage"
    double text_threshold = 0.0;
    double bth_threshold = 0.0;
    double wav_threshold = 0.0;
    double cor_threshold = 0.0;
};

struct Config {
    std::string images_dir = "data/images";
    std::string database_path = "data/robot.db";
    LsiConfig lsi;
    VisualConfig visual;
    CrawlerConfig crawler;
    QueryConfig query;

    static Config loadFromFile(const std::string& path);
    void saveToFile(const std::string& path) const;
    void ensureParentDirectories() const;
};

} // namespace wii
