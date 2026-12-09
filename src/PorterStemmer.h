#pragma once

#include <string>

namespace wii {

// Thread-safe canonical Porter Stemmer (Martin Porter, 1980),
class PorterStemmer {
public:
    PorterStemmer() = default;

    // Stems a lowercase ASCII word and returns the stemmed string (stateless & thread-safe).
    static std::string stemWord(const std::string& word);

    // Low-level in-place interface matching original implementation (stateless & thread-safe).
    static int stem(char* p, int i, int j);
};

} // namespace wii
