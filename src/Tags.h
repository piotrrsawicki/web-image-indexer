#pragma once

#include <cstdint>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace wii {

// HTML tag weights, supported image extensions, ignored binary extensions, and stopword tables
class TagsAndStopwords {
public:
    // Weight assigned to text inside a given HTML tag (lowercase tag name).
    // Returns 0 for ignored tags (script, style, form, applet, select, etc.).
    static int getTagWeight(const std::string& lowerTagName);

    // Returns true if the URL extension corresponds to a supported image format.
    static bool isImageExtension(const std::string& extLower);

    // Extracts a known image extension from a URL (ignoring query string / fragment), or "" if none.
    static std::string extractImageExtensionFromUrl(const std::string& url);

    // Maps an HTTP Content-Type (e.g. "image/jpeg") to a canonical file extension (e.g. ".jpg").
    static std::string extensionFromContentType(const std::string& contentType);

    // Returns true if the URL points to a non-HTML binary/media file that shouldn't be crawled as HTML.
    static bool isIgnoredNonHtmlUrl(const std::string& url);

    // Stopword / abbreviation lookup (expects lowercase UTF-8 word).
    static bool isEnglishStopword(const std::string& lowerWord);
    static bool isPolishStopword(const std::string& lowerWord);

    // Utility: ASCII lowercase and whitespace trimming.
    static std::string toLowerAscii(const std::string& s);
    static std::string trimWhitespace(const std::string& s);

    // UTF-8 utilities (supports ASCII + Latin-1 Supplement + Latin Extended-A/B including Polish diacritics).
    static bool isPureAscii(const std::string& s);
    static size_t utf8CharCount(const std::string& s);
    static std::string toLowerUtf8(const std::string& s);
    static std::vector<std::string> extractUtf8Words(const std::string& text);
};

} // namespace wii
