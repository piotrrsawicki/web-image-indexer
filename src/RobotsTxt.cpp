#include "RobotsTxt.h"
#include "Tags.h"

#include <algorithm>
#include <cctype>
#include <sstream>

#include <libxml/parser.h>
#include <libxml/tree.h>

namespace wii {

namespace {

std::string extractProductToken(const std::string& userAgent) {
    std::string trimmed = TagsAndStopwords::trimWhitespace(userAgent);
    size_t end = 0;
    while (end < trimmed.size() &&
           !std::isspace(static_cast<unsigned char>(trimmed[end])) &&
           trimmed[end] != '/') {
        ++end;
    }
    return TagsAndStopwords::toLowerAscii(trimmed.substr(0, end));
}

// Wildcard matcher supporting '*' (zero or more chars) and trailing '$' (end anchor).
bool matchRobotsPattern(const std::string& pattern, const std::string& path) {
    if (pattern.empty()) return false;
    bool anchorEnd = (!pattern.empty() && pattern.back() == '$');
    std::string pat = anchorEnd ? pattern.substr(0, pattern.size() - 1) : pattern;

    // Simple DP / two-pointer glob prefix match
    size_t pi = 0, ti = 0;
    size_t starIdx = std::string::npos;
    size_t matchTi = 0;

    while (ti < path.size()) {
        if (pi < pat.size() && pat[pi] == '*') {
            starIdx = pi++;
            matchTi = ti;
        } else if (pi < pat.size() && pat[pi] == path[ti]) {
            ++pi;
            ++ti;
        } else if (starIdx != std::string::npos) {
            pi = starIdx + 1;
            ti = ++matchTi;
        } else {
            break;
        }
    }

    while (pi < pat.size() && pat[pi] == '*') {
        ++pi;
    }

    if (pi < pat.size()) return false;
    if (anchorEnd && ti < path.size()) return false;
    return true;
}

std::string getXmlNodeText(xmlNodePtr node) {
    xmlChar* content = xmlNodeGetContent(node);
    if (!content) return "";
    std::string out = TagsAndStopwords::trimWhitespace(reinterpret_cast<const char*>(content));
    xmlFree(content);
    return out;
}

} // namespace

bool RobotsPolicy::isPathAllowed(const std::string& pathAndQuery) const {
    if (rules.empty()) return true;

    std::string path = pathAndQuery.empty() ? "/" : pathAndQuery;
    int bestLen = -1;
    bool allowed = true;

    for (const auto& rule : rules) {
        if (rule.pattern.empty()) continue;
        if (matchRobotsPattern(rule.pattern, path)) {
            int len = static_cast<int>(rule.pattern.size());
            if (len > bestLen || (len == bestLen && rule.allow)) {
                bestLen = len;
                allowed = rule.allow;
            }
        }
    }
    return allowed;
}

RobotsPolicy RobotsPolicy::parse(const std::string& robotsTxtContent, const std::string& userAgent) {
    RobotsPolicy result;
    std::string myToken = extractProductToken(userAgent);

    struct Group {
        std::vector<std::string> agents;
        std::vector<RobotsRule> rules;
        int crawlDelayMs = 0;
    };

    std::vector<Group> groups;
    Group current;
    bool seenRuleInGroup = false;

    std::istringstream iss(robotsTxtContent);
    std::string rawLine;
    while (std::getline(iss, rawLine)) {
        // Strip comments
        size_t hash = rawLine.find('#');
        if (hash != std::string::npos) {
            rawLine = rawLine.substr(0, hash);
        }
        std::string line = TagsAndStopwords::trimWhitespace(rawLine);
        if (line.empty()) continue;

        size_t colon = line.find(':');
        if (colon == std::string::npos) continue;

        std::string key = TagsAndStopwords::toLowerAscii(TagsAndStopwords::trimWhitespace(line.substr(0, colon)));
        std::string val = TagsAndStopwords::trimWhitespace(line.substr(colon + 1));

        if (key == "sitemap") {
            if (!val.empty()) {
                result.sitemaps.push_back(val);
            }
            continue;
        }

        if (key == "user-agent") {
            if (seenRuleInGroup) {
                groups.push_back(std::move(current));
                current = Group{};
                seenRuleInGroup = false;
            }
            if (!val.empty()) {
                current.agents.push_back(TagsAndStopwords::toLowerAscii(val));
            }
        } else if (key == "disallow") {
            seenRuleInGroup = true;
            if (!val.empty()) {
                current.rules.push_back(RobotsRule{val, false});
            }
        } else if (key == "allow") {
            seenRuleInGroup = true;
            if (!val.empty()) {
                current.rules.push_back(RobotsRule{val, true});
            }
        } else if (key == "crawl-delay") {
            seenRuleInGroup = true;
            try {
                double secs = std::stod(val);
                if (secs > 0.0 && secs <= 60.0) {
                    current.crawlDelayMs = static_cast<int>(secs * 1000.0);
                }
            } catch (...) {
            }
        }
    }
    if (!current.agents.empty() || seenRuleInGroup) {
        groups.push_back(std::move(current));
    }

    // Choose the most specific matching group (exact/prefix product token match > wildcard '*')
    const Group* specificMatch = nullptr;
    size_t bestSpecificLen = 0;
    const Group* wildcardMatch = nullptr;

    for (const auto& g : groups) {
        for (const auto& agent : g.agents) {
            if (agent == "*") {
                if (!wildcardMatch) wildcardMatch = &g;
            } else if (!myToken.empty() &&
                       (myToken == agent || myToken.rfind(agent, 0) == 0)) {
                if (agent.size() > bestSpecificLen) {
                    bestSpecificLen = agent.size();
                    specificMatch = &g;
                }
            }
        }
    }

    const Group* chosen = specificMatch ? specificMatch : wildcardMatch;
    if (chosen) {
        result.rules = chosen->rules;
        result.crawlDelayMs = chosen->crawlDelayMs;
    }

    return result;
}

ParsedSitemap ParsedSitemap::parse(const std::string& xmlContent) {
    ParsedSitemap out;
    if (xmlContent.empty()) return out;

    xmlDocPtr doc = xmlReadMemory(
        xmlContent.data(),
        static_cast<int>(xmlContent.size()),
        "sitemap.xml",
        nullptr,
        XML_PARSE_RECOVER | XML_PARSE_NOERROR | XML_PARSE_NOWARNING | XML_PARSE_NONET
    );
    if (!doc) return out;

    xmlNodePtr root = xmlDocGetRootElement(doc);
    if (!root || !root->name) {
        xmlFreeDoc(doc);
        return out;
    }

    std::string rootName = TagsAndStopwords::toLowerAscii(reinterpret_cast<const char*>(root->name));

    if (rootName == "sitemapindex") {
        for (xmlNodePtr cur = root->children; cur != nullptr; cur = cur->next) {
            if (cur->type != XML_ELEMENT_NODE || !cur->name) continue;
            std::string name = TagsAndStopwords::toLowerAscii(reinterpret_cast<const char*>(cur->name));
            if (name != "sitemap") continue;
            for (xmlNodePtr child = cur->children; child != nullptr; child = child->next) {
                if (child->type == XML_ELEMENT_NODE && child->name &&
                    TagsAndStopwords::toLowerAscii(reinterpret_cast<const char*>(child->name)) == "loc") {
                    std::string loc = getXmlNodeText(child);
                    if (!loc.empty()) out.childSitemaps.push_back(loc);
                }
            }
        }
    } else if (rootName == "urlset") {
        for (xmlNodePtr cur = root->children; cur != nullptr; cur = cur->next) {
            if (cur->type != XML_ELEMENT_NODE || !cur->name) continue;
            std::string name = TagsAndStopwords::toLowerAscii(reinterpret_cast<const char*>(cur->name));
            if (name != "url") continue;

            for (xmlNodePtr child = cur->children; child != nullptr; child = child->next) {
                if (child->type != XML_ELEMENT_NODE || !child->name) continue;
                std::string cname = TagsAndStopwords::toLowerAscii(reinterpret_cast<const char*>(child->name));
                if (cname == "loc") {
                    std::string loc = getXmlNodeText(child);
                    if (!loc.empty()) out.pageUrls.push_back(loc);
                } else if (cname == "image") {
                    // Google Image Sitemap extension (<image:image><image:loc>...</image:loc></image:image>)
                    for (xmlNodePtr imgChild = child->children; imgChild != nullptr; imgChild = imgChild->next) {
                        if (imgChild->type == XML_ELEMENT_NODE && imgChild->name &&
                            TagsAndStopwords::toLowerAscii(reinterpret_cast<const char*>(imgChild->name)) == "loc") {
                            std::string iloc = getXmlNodeText(imgChild);
                            if (!iloc.empty()) out.imageUrls.push_back(iloc);
                        }
                    }
                }
            }
        }
    }

    xmlFreeDoc(doc);
    return out;
}

} // namespace wii
