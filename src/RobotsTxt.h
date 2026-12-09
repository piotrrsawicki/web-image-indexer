#pragma once

#include <string>
#include <vector>

namespace wii {

struct RobotsRule {
    std::string pattern;
    bool allow = true;
};

struct RobotsPolicy {
    std::vector<RobotsRule> rules;
    int crawlDelayMs = 0;
    std::vector<std::string> sitemaps;

    // Checks whether a URL path (including optional ?query) is allowed by this robots.txt policy.
    bool isPathAllowed(const std::string& pathAndQuery) const;

    // Parses robots.txt content for the given userAgent string (extracts product token automatically).
    static RobotsPolicy parse(const std::string& robotsTxtContent, const std::string& userAgent);
};

struct ParsedSitemap {
    std::vector<std::string> pageUrls;
    std::vector<std::string> imageUrls;
    std::vector<std::string> childSitemaps;

    // Parses an XML sitemap (<urlset> or <sitemapindex>) using libxml2.
    static ParsedSitemap parse(const std::string& xmlContent);
};

} // namespace wii
