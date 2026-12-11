/* This is the Porter stemming algorithm, coded up in ANSI C by the
   author. It may be be regarded as cononical, in that it follows the
   algorithm presented in

   Porter, 1980, An algorithm for suffix stripping, Program, Vol. 14,
   no. 3, pp 130-137,

   only differing from it at the points maked --DEPARTURE-- below.

   See also http://www.tartarus.org/~martin/PorterStemmer

   The algorithm as described in the paper could be exactly replicated
   by adjusting the points of DEPARTURE, but this is barely necessary,
   because (a) the points of DEPARTURE are definitely improvements, and
   (b) no encoding of the Porter stemmer I have seen is anything like
   as exact as this version, even with the points of DEPARTURE!

   You can compile it on Unix with 'gcc -O3 -o stem stem.c' after which
   'stem' takes a list of inputs and sends the stemmed equivalent to
   stdout.

   The algorithm as encoded here is particularly fast.

   Release 1

   Adaptation note: Wrapped in a stateless, thread-safe C++17 class
   (wii::PorterStemmer) for web-image-indexer. See third_party/NOTICE
   for origin and licensing details.
*/

#pragma once

#include <string>

namespace wii {

// Thread-safe canonical Porter Stemmer (Martin Porter, 1980)
class PorterStemmer {
public:
    PorterStemmer() = default;

    // Stems a lowercase ASCII word and returns the stemmed string (stateless & thread-safe).
    static std::string stemWord(const std::string& word);

    // Low-level in-place interface matching original implementation (stateless & thread-safe).
    static int stem(char* p, int i, int j);
};

} // namespace wii
