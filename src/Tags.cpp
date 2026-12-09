#include "Tags.h"

#include <algorithm>
#include <cctype>

namespace wii {

namespace {

// Decodes one UTF-8 codepoint starting at s[pos], advancing pos.
// Returns 0xFFFD on malformed byte sequences.
uint32_t decodeUtf8(const std::string& s, size_t& pos) {
    unsigned char c0 = static_cast<unsigned char>(s[pos]);
    if (c0 < 0x80) {
        ++pos;
        return c0;
    }
    if ((c0 & 0xE0) == 0xC0 && pos + 1 < s.size()) {
        unsigned char c1 = static_cast<unsigned char>(s[pos + 1]);
        if ((c1 & 0xC0) == 0x80) {
            uint32_t cp = ((c0 & 0x1Fu) << 6) | (c1 & 0x3Fu);
            pos += 2;
            return (cp >= 0x80) ? cp : 0xFFFDu;
        }
    } else if ((c0 & 0xF0) == 0xE0 && pos + 2 < s.size()) {
        unsigned char c1 = static_cast<unsigned char>(s[pos + 1]);
        unsigned char c2 = static_cast<unsigned char>(s[pos + 2]);
        if ((c1 & 0xC0) == 0x80 && (c2 & 0xC0) == 0x80) {
            uint32_t cp = ((c0 & 0x0Fu) << 12) | ((c1 & 0x3Fu) << 6) | (c2 & 0x3Fu);
            pos += 3;
            return (cp >= 0x800) ? cp : 0xFFFDu;
        }
    } else if ((c0 & 0xF8) == 0xF0 && pos + 3 < s.size()) {
        unsigned char c1 = static_cast<unsigned char>(s[pos + 1]);
        unsigned char c2 = static_cast<unsigned char>(s[pos + 2]);
        unsigned char c3 = static_cast<unsigned char>(s[pos + 3]);
        if ((c1 & 0xC0) == 0x80 && (c2 & 0xC0) == 0x80 && (c3 & 0xC0) == 0x80) {
            uint32_t cp = ((c0 & 0x07u) << 18) | ((c1 & 0x3Fu) << 12) |
                          ((c2 & 0x3Fu) << 6) | (c3 & 0x3Fu);
            pos += 4;
            return (cp >= 0x10000 && cp <= 0x10FFFF) ? cp : 0xFFFDu;
        }
    }
    ++pos;
    return 0xFFFDu;
}

void encodeUtf8(uint32_t cp, std::string& out) {
    if (cp < 0x80) {
        out.push_back(static_cast<char>(cp));
    } else if (cp < 0x800) {
        out.push_back(static_cast<char>(0xC0u | (cp >> 6)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    } else if (cp < 0x10000) {
        out.push_back(static_cast<char>(0xE0u | (cp >> 12)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    } else if (cp <= 0x10FFFF) {
        out.push_back(static_cast<char>(0xF0u | (cp >> 18)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 12) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    }
}

bool isUnicodeLetter(uint32_t cp) {
    if ((cp >= 'A' && cp <= 'Z') || (cp >= 'a' && cp <= 'z')) return true;
    // Latin-1 Supplement letters (À-Ö, Ø-ö, ø-ÿ)
    if ((cp >= 0x00C0 && cp <= 0x00D6) || (cp >= 0x00D8 && cp <= 0x00F6) || (cp >= 0x00F8 && cp <= 0x00FF)) {
        return true;
    }
    // Latin Extended-A (Polish, Czech, Hungarian, etc.) & Extended-B
    if (cp >= 0x0100 && cp <= 0x024F) return true;
    // Cyrillic (basic)
    if (cp >= 0x0400 && cp <= 0x04FF) return true;
    return false;
}

uint32_t toLowerCodepoint(uint32_t cp) {
    if (cp >= 'A' && cp <= 'Z') return cp + 32;
    if ((cp >= 0x00C0 && cp <= 0x00D6) || (cp >= 0x00D8 && cp <= 0x00DE)) return cp + 32;
    if (cp == 0x0130) return 'i';
    if (cp >= 0x0100 && cp <= 0x0137 && (cp % 2 == 0)) return cp + 1;
    if (cp >= 0x0139 && cp <= 0x0148 && (cp % 2 == 1)) return cp + 1;
    if (cp >= 0x014A && cp <= 0x0177 && (cp % 2 == 0)) return cp + 1;
    if (cp == 0x0178) return 0x00FF;
    if (cp >= 0x0179 && cp <= 0x017E && (cp % 2 == 1)) return cp + 1;
    if (cp >= 0x0410 && cp <= 0x042F) return cp + 32;
    if (cp == 0x0401) return 0x0451;
    return cp;
}

} // namespace

std::string TagsAndStopwords::toLowerAscii(const std::string& s) {
    std::string out = s;
    std::transform(out.begin(), out.end(), out.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return out;
}

std::string TagsAndStopwords::trimWhitespace(const std::string& s) {
    size_t start = 0;
    while (start < s.size() && std::isspace(static_cast<unsigned char>(s[start]))) ++start;
    size_t end = s.size();
    while (end > start && std::isspace(static_cast<unsigned char>(s[end - 1]))) --end;
    return s.substr(start, end - start);
}

bool TagsAndStopwords::isPureAscii(const std::string& s) {
    for (unsigned char c : s) {
        if (c >= 0x80) return false;
    }
    return true;
}

size_t TagsAndStopwords::utf8CharCount(const std::string& s) {
    size_t count = 0;
    size_t pos = 0;
    while (pos < s.size()) {
        decodeUtf8(s, pos);
        ++count;
    }
    return count;
}

std::string TagsAndStopwords::toLowerUtf8(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    size_t pos = 0;
    while (pos < s.size()) {
        uint32_t cp = decodeUtf8(s, pos);
        encodeUtf8(toLowerCodepoint(cp), out);
    }
    return out;
}

std::vector<std::string> TagsAndStopwords::extractUtf8Words(const std::string& text) {
    std::vector<std::string> words;
    std::string current;
    size_t pos = 0;
    while (pos < text.size()) {
        uint32_t cp = decodeUtf8(text, pos);
        if (isUnicodeLetter(cp)) {
            encodeUtf8(toLowerCodepoint(cp), current);
        } else if (!current.empty()) {
            words.push_back(std::move(current));
            current.clear();
        }
    }
    if (!current.empty()) {
        words.push_back(std::move(current));
    }
    return words;
}

int TagsAndStopwords::getTagWeight(const std::string& lowerTagName) {
    static const std::unordered_map<std::string, int> kTagWeights = {
        {"title", 6},
        {"h1", 6},
        {"h2", 5},
        {"figcaption", 5},
        {"h3", 4},
        {"u", 4},
        {"b", 3},
        {"big", 3},
        {"blink", 3},
        {"blockquote", 3},
        {"bq", 3},
        {"center", 3},
        {"em", 3},
        {"h4", 3},
        {"i", 3},
        {"marquee", 3},
        {"a", 2},
        {"caption", 2},
        {"cite", 2},
        {"credit", 2},
        {"del", 2},
        {"dfn", 2},
        {"dl", 2},
        {"embed", 2},
        {"h5", 2},
        {"h6", 2},
        {"ins", 2},
        {"kbd", 2},
        {"lang", 2},
        {"li", 2},
        {"strong", 2},
        {"var", 2},
        {"img", 7},
        // Ignored / non-content tags
        {"script", 0},
        {"style", 0},
        {"noscript", 0},
        {"applet", 0},
        {"area", 0},
        {"base", 0},
        {"basefont", 0},
        {"bgsound", 0},
        {"fig", 0},
        {"form", 0},
        {"frame", 0},
        {"frameset", 0},
        {"select", 0},
        {"option", 0},
        {"svg", 0},
        {"template", 0}
    };

    auto it = kTagWeights.find(lowerTagName);
    if (it != kTagWeights.end()) {
        return it->second;
    }
    return 1; // Default body text weight
}

bool TagsAndStopwords::isImageExtension(const std::string& extLower) {
    static const std::unordered_set<std::string> kImageExts = {
        ".jpg", ".jpeg", ".jfif", ".gif", ".bmp", ".png", ".webp", ".tif", ".tiff"
    };
    return kImageExts.count(extLower) > 0;
}

std::string TagsAndStopwords::extractImageExtensionFromUrl(const std::string& url) {
    // Strip query string and fragment
    std::string path = url;
    size_t qpos = path.find_first_of("?#");
    if (qpos != std::string::npos) {
        path = path.substr(0, qpos);
    }
    size_t slashPos = path.find_last_of('/');
    std::string filename = (slashPos == std::string::npos) ? path : path.substr(slashPos + 1);
    size_t dotPos = filename.find_last_of('.');
    if (dotPos == std::string::npos) {
        return "";
    }
    std::string ext = toLowerAscii(filename.substr(dotPos));
    if (isImageExtension(ext)) {
        return ext;
    }
    return "";
}

std::string TagsAndStopwords::extensionFromContentType(const std::string& contentType) {
    std::string ct = toLowerAscii(contentType);
    size_t semi = ct.find(';');
    if (semi != std::string::npos) {
        ct = ct.substr(0, semi);
    }
    while (!ct.empty() && std::isspace(static_cast<unsigned char>(ct.back()))) ct.pop_back();
    while (!ct.empty() && std::isspace(static_cast<unsigned char>(ct.front()))) ct.erase(ct.begin());

    if (ct == "image/jpeg" || ct == "image/jpg" || ct == "image/pjpeg") return ".jpg";
    if (ct == "image/png") return ".png";
    if (ct == "image/gif") return ".gif";
    if (ct == "image/bmp" || ct == "image/x-ms-bmp") return ".bmp";
    if (ct == "image/webp") return ".webp";
    if (ct == "image/tiff") return ".tiff";
    return "";
}

bool TagsAndStopwords::isIgnoredNonHtmlUrl(const std::string& url) {
    static const std::unordered_set<std::string> kIgnoredExts = {
        ".mpeg", ".mpg", ".mp2", ".mps", ".mpa", ".mp3", ".mp4", ".webm", ".ogg",
        ".wav", ".rm", ".ra", ".ram", ".qt", ".mov", ".avi", ".awa", ".awm",
        ".rar", ".zip", ".7z", ".mod", ".doc", ".docx", ".xls", ".xlsx", ".ppt", ".pptx",
        ".pdf", ".ps", ".gz", ".tar", ".bz2", ".xz", ".zoo", ".au", ".aiff",
        ".bin", ".exe", ".dll", ".so", ".dmg", ".iso", ".hqx", ".image", ".movie",
        ".moov", ".sit", ".sea", ".uu", ".uue", ".z", ".arj", ".ace",
        ".css", ".js", ".json", ".xml", ".rss", ".atom", ".ico", ".svg", ".woff", ".woff2", ".ttf", ".eot"
    };

    std::string path = url;
    size_t qpos = path.find_first_of("?#");
    if (qpos != std::string::npos) {
        path = path.substr(0, qpos);
    }
    size_t slashPos = path.find_last_of('/');
    std::string filename = (slashPos == std::string::npos) ? path : path.substr(slashPos + 1);
    size_t dotPos = filename.find_last_of('.');
    if (dotPos == std::string::npos) return false;
    std::string ext = toLowerAscii(filename.substr(dotPos));
    return kIgnoredExts.count(ext) > 0;
}

bool TagsAndStopwords::isEnglishStopword(const std::string& lowerWord) {
    static const std::unordered_set<std::string> kStopEn = {
        "a", "able", "aboard", "about", "above", "across", "after", "afterwards",
        "again", "against", "ago", "ain't", "albeit", "all", "almost", "alone",
        "along", "alongside", "already", "also", "although", "altogether", "always",
        "am", "amid", "amidst", "among", "amongst", "amount", "an", "and", "another",
        "any", "anybody", "anyhow", "anyone", "anything", "anyway", "anywhere",
        "are", "aren't", "around", "as", "at", "away", "back", "be", "became",
        "because", "become", "becomes", "becoming", "been", "before", "beforehand",
        "began", "begin", "begins", "behind", "being", "beings", "below", "beneath",
        "beside", "besides", "best", "better", "between", "beyond", "both", "bottom",
        "but", "by", "ca", "call", "can", "can't", "cannot", "cant", "certain",
        "circa", "co", "con", "concerning", "considering", "could", "could've",
        "couldn't", "cry", "describe", "despite", "detail", "did", "didn't", "do",
        "does", "doesn't", "doing", "don't", "done", "down", "due", "during", "each",
        "eg", "eight", "either", "eleven", "else", "elsewhere", "empty", "enough",
        "ergo", "erstwhile", "etc", "even", "ever", "every", "everybody", "everyone",
        "everything", "everywhere", "except", "fact", "facts", "far", "farther",
        "farthest", "few", "fewer", "fewest", "fifteen", "fill", "finally", "find",
        "first", "five", "for", "former", "formerly", "forty", "found", "four",
        "from", "front", "full", "further", "gave", "get", "gets", "getting", "give",
        "given", "giving", "go", "goes", "going", "gone", "got", "had", "hadn't",
        "has", "hasn't", "have", "haven't", "having", "he", "he'd", "he'll", "he's",
        "hence", "her", "here", "hereafter", "hereby", "herein", "hereupon", "hers",
        "herself", "him", "himself", "his", "hopefully", "how", "how's", "however",
        "hundred", "i", "i'd", "i'll", "i'm", "i've", "ie", "if", "important", "in",
        "inc", "indeed", "inside", "instead", "interest", "into", "irregardless",
        "is", "isn't", "it", "it'll", "it's", "its", "itself", "just", "keep", "last",
        "latter", "latterly", "least", "less", "let", "let's", "lets", "letting",
        "like", "lot", "ltd", "made", "many", "may", "maybe", "me", "meantime",
        "meanwhile", "midst", "might", "might've", "mightn't", "mill", "mine", "more",
        "moreover", "most", "mostly", "move", "mr", "mrs", "ms", "much", "must",
        "must've", "mustn't", "my", "myself", "name", "namely", "near", "nearer",
        "nearest", "needn't", "neither", "never", "nevertheless", "next", "nine", "no",
        "nobody", "none", "nonetheless", "nor", "not", "nothing", "now", "nowhere",
        "o'clock", "of", "off", "often", "on", "once", "one", "oneself", "only",
        "onto", "or", "other", "others", "otherwise", "ought", "our", "ours",
        "ourselves", "out", "outside", "over", "own", "part", "per", "perhaps",
        "please", "possibly", "probably", "put", "puts", "quite", "rather", "re",
        "really", "regarding", "regardless", "respecting", "s", "said", "same", "say",
        "says", "see", "seem", "seemed", "seeming", "seems", "self", "selves",
        "serious", "several", "shall", "she", "she'd", "she'll", "she's", "should",
        "should've", "shouldn't", "show", "side", "since", "sincere", "six", "sixty",
        "so", "some", "somebody", "somehow", "someone", "something", "sometime",
        "sometimes", "somewhere", "soon", "still", "such", "system", "take", "ten",
        "th", "than", "that", "that'd", "that'll", "that's", "the", "their", "theirs",
        "them", "themselves", "then", "thence", "there", "there'd", "there'll",
        "there's", "there've", "thereafter", "thereby", "therefore", "therein",
        "thereupon", "these", "they", "they'd", "they'll", "they're", "they've",
        "thick", "thin", "third", "this", "those", "though", "three", "through",
        "throughout", "thru", "thus", "to", "together", "too", "top", "toward",
        "towards", "twelve", "twenty", "two", "un", "under", "underneath", "unless",
        "unlike", "until", "unto", "up", "upon", "us", "usually", "various", "very",
        "via", "vis-a-vis", "was", "wasn't", "we", "we'd", "we'll", "we're", "we've",
        "well", "went", "were", "weren't", "what", "what'll", "what's", "whatever",
        "when", "whence", "whenever", "where", "where'd", "where'll", "where's",
        "whereabouts", "whereafter", "whereas", "whereby", "wherein", "whereupon",
        "wherever", "whether", "which", "whichever", "while", "whilst", "whither",
        "who", "who'd", "who'll", "who's", "who've", "whoever", "whole", "whom",
        "whomever", "whose", "whosoever", "why", "why'd", "will", "with", "within",
        "without", "won't", "would", "would've", "wouldn't", "yes", "yet", "you",
        "you'd", "you'll", "you're", "you've", "your", "yours", "yourself", "yourselves",
        // Common abbreviations
        "apr", "apt", "aug", "ave", "blvd", "capt", "col", "corp", "dec", "dr",
        "ext", "feb", "hon", "hwy", "inst", "jan", "jr", "jul", "jun", "lat",
        "maj", "mar", "md", "mt", "nov", "oct", "phot", "pl", "prof", "rd",
        "rev", "sep", "sept", "sgt", "sq", "st", "tab", "tpke", "vol", "vs"
    };
    return kStopEn.count(lowerWord) > 0;
}

bool TagsAndStopwords::isPolishStopword(const std::string& lowerWord) {
    static const std::unordered_set<std::string> kStopPl = {
        "a", "aby", "albo", "albowiem", "ale", "ani", "az", "aż", "bardziej", "bardzo",
        "bez", "beda", "będą", "bedzie", "będzie", "bo", "bowiem", "by", "byc", "być",
        "byl", "był", "byla", "była", "byli", "bylo", "było", "byly", "były", "bym",
        "chce", "choc", "choć", "chocby", "choćby", "chociaz", "chociaż", "chociazby",
        "chociażby", "co", "coraz", "czesto", "często", "czy", "czyli", "dla", "dlaczego",
        "do", "dwie", "dwoch", "dwóch", "gdy", "gdyby", "gdyz", "gdyż", "gdzie", "i",
        "ich", "im", "inne", "iz", "iż", "ja", "jak", "jakie", "jako", "jakze", "jakże",
        "je", "jeden", "jednak", "jednakze", "jednakże", "jednym", "jedynie", "jego",
        "jej", "jesli", "jeśli", "jest", "jestem", "jestes", "jesteś", "jestescie",
        "jesteście", "jestesmy", "jesteśmy", "jeszcze", "jezeli", "jeżeli", "juz", "już",
        "kiedy", "kilku", "kto", "ktora", "która", "ktore", "które", "ktorego", "którego",
        "ktorej", "której", "ktory", "który", "ktorych", "których", "ktorym", "którym",
        "ktorzy", "którzy", "ku", "lat", "lecz", "lub", "ma", "maja", "mają", "mamy",
        "mial", "miał", "mimo", "mln", "moga", "mogą", "moje", "moze", "może", "mozna",
        "można", "mu", "musi", "my", "na", "nad", "nam", "nas", "nasz", "nawet", "nich",
        "nie", "niej", "nim", "niz", "niż", "nowe", "nr", "o", "od", "okolo", "około",
        "on", "one", "oni", "oraz", "po", "pod", "ponad", "poniewaz", "ponieważ",
        "ponizej", "poniżej", "poza", "przed", "przede", "przez", "przy", "raczej",
        "raz", "razie", "rok", "roku", "rowniez", "również", "sa", "są", "sie", "się",
        "sobie", "strona", "swoje", "ta", "tak", "takich", "takie", "takze", "także",
        "tam", "tamci", "tamte", "tamten", "te", "tę", "tego", "tej", "temu", "ten",
        "tez", "też", "to", "trzy", "tu", "twoje", "ty", "tych", "tylko", "tym", "u",
        "w", "was", "wasz", "we", "wie", "wiec", "więc", "wsrod", "wśród", "wy", "z",
        "za", "zas", "zaś", "ze", "że", "zeby", "żeby"
    };
    return kStopPl.count(lowerWord) > 0;
}

} // namespace wii
