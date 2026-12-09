#pragma once

#include "LsiEngine.h"
#include "Types.h"

#include <map>
#include <set>
#include <string>

namespace wii {

struct ParsedDocument {
    std::map<std::string, term_weight_t> words;      // stemmed/normalized UTF-8 term -> accumulated weight
    std::set<std::string> documentUrls;              // discovered HTML links
    std::set<std::string> imageUrls;                 // discovered image URLs
    std::map<std::string, std::string> imageAltText; // image URL -> alt/title/caption text
};

// Modern static HTML parser built on libxml2 + jsoncpp.
// Extracts weighted UTF-8 text, hyperlinks, <img> (src, lazy data-*, srcset),
// <picture><source srcset>, <figcaption>, OpenGraph/Twitter meta tags, and JSON-LD.
class HtmlParser {
public:
    explicit HtmlParser(LsiEngine& lsiEngine);

    ParsedDocument parse(const std::string& htmlContent,
                         const std::string& pageUrl,
                         const std::string& declaredCharset = "");

    // Extract lowercase host (with optional :port) from an http(s) URL.
    static std::string extractHost(const std::string& url);

    // Strip leading "www." for same-domain matching (e.g. "www.example.com" -> "example.com").
    static std::string normalizeHostForDomainMatch(const std::string& host);

    // Extract scheme + authority origin (e.g. "https://example.com:8443").
    static std::string extractOrigin(const std::string& url);

    // Extract path + optional ?query from a URL (for robots.txt rule matching).
    static std::string extractPathAndQuery(const std::string& url);

    // Resolve relative URI against baseUrl, strip #fragment, validate http(s).
    static std::string resolveUrl(const std::string& baseUrl, const std::string& rawUri);

    // Parse an HTML5 srcset attribute and return the highest-resolution candidate URL (unresolved).
    static std::string selectBestFromSrcset(const std::string& srcset);

private:
    LsiEngine& lsiEngine_;

    void tokenizeText(const std::string& text,
                      term_weight_t weight,
                      std::map<std::string, term_weight_t>& words);
    void parseJsonLd(const std::string& jsonText, const std::string& baseUrl, ParsedDocument& out);
};

} // namespace wii
