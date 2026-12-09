#include "HtmlParser.h"
#include "Tags.h"

#include <algorithm>
#include <cctype>
#include <cstring>
#include <sstream>
#include <vector>

#include <json/json.h>
#include <libxml/HTMLparser.h>
#include <libxml/tree.h>
#include <libxml/uri.h>

namespace wii {

namespace {

constexpr term_weight_t kImgAltWeight = 7;
constexpr term_weight_t kOgImageAltWeight = 6;
constexpr term_weight_t kImgTitleWeight = 5;
constexpr term_weight_t kOgTitleWeight = 5;
constexpr term_weight_t kJsonLdCaptionWeight = 5;
constexpr term_weight_t kJsonLdHeadlineWeight = 4;
constexpr term_weight_t kMetaDescriptionWeight = 2;

std::string getAttrValue(xmlNodePtr node, const char* attrName) {
    xmlChar* val = xmlGetProp(node, reinterpret_cast<const xmlChar*>(attrName));
    if (!val) return "";
    std::string out(reinterpret_cast<const char*>(val));
    xmlFree(val);
    return TagsAndStopwords::trimWhitespace(out);
}

std::string getNodeTextContent(xmlNodePtr node) {
    xmlChar* content = xmlNodeGetContent(node);
    if (!content) return "";
    std::string out(reinterpret_cast<const char*>(content));
    xmlFree(content);
    return out;
}

void findBaseHref(xmlNodePtr node, std::string& baseHref) {
    for (xmlNodePtr cur = node; cur != nullptr; cur = cur->next) {
        if (cur->type == XML_ELEMENT_NODE && cur->name) {
            std::string name = TagsAndStopwords::toLowerAscii(reinterpret_cast<const char*>(cur->name));
            if (name == "base") {
                std::string href = getAttrValue(cur, "href");
                if (!href.empty()) {
                    baseHref = href;
                    return;
                }
            }
        }
        if (cur->children) {
            findBaseHref(cur->children, baseHref);
            if (!baseHref.empty()) return;
        }
    }
}

bool isSkippableVectorOrIconUrl(const std::string& url) {
    std::string path = url;
    size_t qpos = path.find_first_of("?#");
    if (qpos != std::string::npos) {
        path = path.substr(0, qpos);
    }
    std::string lower = TagsAndStopwords::toLowerAscii(path);
    auto endsWith = [&](const std::string& suffix) {
        return lower.size() >= suffix.size() &&
               lower.compare(lower.size() - suffix.size(), suffix.size(), suffix) == 0;
    };
    return endsWith(".svg") || endsWith(".svgz") || endsWith(".ico");
}

std::string addCandidateImageUrl(const std::string& baseUrl,
                                 const std::string& rawUri,
                                 std::set<std::string>& imageUrls) {
    if (rawUri.empty()) return "";
    std::string resolved = HtmlParser::resolveUrl(baseUrl, rawUri);
    if (resolved.empty() || isSkippableVectorOrIconUrl(resolved)) {
        return "";
    }
    imageUrls.insert(resolved);
    return resolved;
}

void appendAltText(std::map<std::string, std::string>& altMap,
                   const std::string& imgUrl,
                   const std::string& text) {
    if (imgUrl.empty() || text.empty()) return;
    auto& entry = altMap[imgUrl];
    if (entry.empty()) {
        entry = text;
    } else if (entry.find(text) == std::string::npos && entry.size() < 1000) {
        entry += " ";
        entry += text;
    }
}

} // namespace

HtmlParser::HtmlParser(LsiEngine& lsiEngine) : lsiEngine_(lsiEngine) {}

std::string HtmlParser::extractHost(const std::string& url) {
    xmlURIPtr uri = xmlParseURI(url.c_str());
    if (!uri) return "";
    std::string host = uri->server ? TagsAndStopwords::toLowerAscii(uri->server) : "";
    if (uri->port > 0) {
        host += ":" + std::to_string(uri->port);
    }
    xmlFreeURI(uri);
    return host;
}

std::string HtmlParser::normalizeHostForDomainMatch(const std::string& host) {
    std::string lower = TagsAndStopwords::toLowerAscii(host);
    if (lower.rfind("www.", 0) == 0 && lower.size() > 4) {
        return lower.substr(4);
    }
    return lower;
}

std::string HtmlParser::extractOrigin(const std::string& url) {
    xmlURIPtr uri = xmlParseURI(url.c_str());
    if (!uri || !uri->scheme || !uri->server) {
        if (uri) xmlFreeURI(uri);
        return "";
    }
    std::string origin = TagsAndStopwords::toLowerAscii(uri->scheme) + "://" +
                         TagsAndStopwords::toLowerAscii(uri->server);
    if (uri->port > 0) {
        origin += ":" + std::to_string(uri->port);
    }
    xmlFreeURI(uri);
    return origin;
}

std::string HtmlParser::extractPathAndQuery(const std::string& url) {
    xmlURIPtr uri = xmlParseURI(url.c_str());
    if (!uri) return "/";
    std::string out = (uri->path && uri->path[0] != '\0') ? std::string(uri->path) : "/";
    if (uri->query_raw && uri->query_raw[0] != '\0') {
        out += "?";
        out += uri->query_raw;
    } else if (uri->query && uri->query[0] != '\0') {
        out += "?";
        out += uri->query;
    }
    xmlFreeURI(uri);
    return out;
}

std::string HtmlParser::resolveUrl(const std::string& baseUrl, const std::string& rawUri) {
    std::string trimmed = TagsAndStopwords::trimWhitespace(rawUri);
    if (trimmed.empty()) return "";

    std::string lower = TagsAndStopwords::toLowerAscii(trimmed);
    if (lower.rfind("javascript:", 0) == 0 ||
        lower.rfind("mailto:", 0) == 0 ||
        lower.rfind("data:", 0) == 0 ||
        lower.rfind("blob:", 0) == 0 ||
        lower.rfind("tel:", 0) == 0 ||
        lower.rfind("ftp:", 0) == 0 ||
        trimmed[0] == '#') {
        return "";
    }

    xmlChar* resolved = xmlBuildURI(reinterpret_cast<const xmlChar*>(trimmed.c_str()),
                                    reinterpret_cast<const xmlChar*>(baseUrl.c_str()));
    if (!resolved) return "";

    std::string result(reinterpret_cast<const char*>(resolved));
    xmlFree(resolved);

    size_t hashPos = result.find('#');
    if (hashPos != std::string::npos) {
        result = result.substr(0, hashPos);
    }

    std::string resLower = TagsAndStopwords::toLowerAscii(result);
    if (resLower.rfind("http://", 0) != 0 && resLower.rfind("https://", 0) != 0) {
        return "";
    }

    size_t schemeEnd = result.find("://");
    if (schemeEnd != std::string::npos && result.find('/', schemeEnd + 3) == std::string::npos) {
        result.push_back('/');
    }
    return result;
}

// HTML5-compliant srcset parser: handles commas inside URLs (e.g. CDN transforms)
// and picks the highest-resolution candidate (preferring largest width/density descriptor).
std::string HtmlParser::selectBestFromSrcset(const std::string& srcset) {
    std::string bestUrl;
    double bestScore = -1.0;

    size_t pos = 0;
    const size_t n = srcset.size();

    while (pos < n) {
        // Skip leading whitespace and commas
        while (pos < n && (std::isspace(static_cast<unsigned char>(srcset[pos])) || srcset[pos] == ',')) {
            ++pos;
        }
        if (pos >= n) break;

        // Read URL token up to whitespace
        size_t urlStart = pos;
        while (pos < n && !std::isspace(static_cast<unsigned char>(srcset[pos]))) {
            ++pos;
        }
        std::string urlToken = srcset.substr(urlStart, pos - urlStart);
        bool endedWithComma = false;
        while (!urlToken.empty() && urlToken.back() == ',') {
            urlToken.pop_back();
            endedWithComma = true;
        }

        double score = 1.0;
        if (!endedWithComma) {
            // Read optional descriptor(s) up to next comma
            size_t descStart = pos;
            while (pos < n && srcset[pos] != ',') {
                ++pos;
            }
            std::string desc = TagsAndStopwords::trimWhitespace(srcset.substr(descStart, pos - descStart));
            if (pos < n && srcset[pos] == ',') ++pos;

            if (!desc.empty()) {
                std::istringstream iss(desc);
                std::string tok;
                while (iss >> tok) {
                    if (tok.size() >= 2) {
                        char unit = static_cast<char>(std::tolower(static_cast<unsigned char>(tok.back())));
                        if (unit == 'w' || unit == 'x') {
                            try {
                                double val = std::stod(tok.substr(0, tok.size() - 1));
                                if (unit == 'w') {
                                    score = val;
                                } else {
                                    score = val * 1000.0;
                                }
                            } catch (...) {
                                // Ignore malformed descriptor
                            }
                        }
                    }
                }
            }
        }

        if (!urlToken.empty() && score >= bestScore) {
            bestScore = score;
            bestUrl = urlToken;
        }
    }

    return bestUrl;
}

void HtmlParser::tokenizeText(const std::string& text,
                              term_weight_t weight,
                              std::map<std::string, term_weight_t>& words) {
    if (weight <= 0 || text.empty()) return;
    auto tokens = TagsAndStopwords::extractUtf8Words(text);
    for (const auto& token : tokens) {
        lsiEngine_.buildWordVector(words, token, weight);
    }
}

void HtmlParser::parseJsonLd(const std::string& jsonText,
                             const std::string& baseUrl,
                             ParsedDocument& out) {
    if (jsonText.empty()) return;

    Json::Value root;
    Json::CharReaderBuilder builder;
    builder["collectComments"] = false;
    std::string errs;
    std::istringstream iss(jsonText);
    if (!Json::parseFromStream(builder, iss, &root, &errs)) {
        return;
    }

    auto extractImageField = [&](auto&& selfImg, const Json::Value& v) -> void {
        if (v.isString()) {
            addCandidateImageUrl(baseUrl, v.asString(), out.imageUrls);
        } else if (v.isArray()) {
            for (const auto& elem : v) {
                selfImg(selfImg, elem);
            }
        } else if (v.isObject()) {
            std::string caption = (v.isMember("caption") && v["caption"].isString())
                                      ? v["caption"].asString()
                                      : "";
            if (v.isMember("url") && v["url"].isString()) {
                std::string u = addCandidateImageUrl(baseUrl, v["url"].asString(), out.imageUrls);
                appendAltText(out.imageAltText, u, caption);
            }
            if (v.isMember("contentUrl") && v["contentUrl"].isString()) {
                std::string u = addCandidateImageUrl(baseUrl, v["contentUrl"].asString(), out.imageUrls);
                appendAltText(out.imageAltText, u, caption);
            }
            if (!caption.empty()) {
                tokenizeText(caption, kJsonLdCaptionWeight, out.words);
            }
        }
    };

    auto walkJson = [&](auto&& self, const Json::Value& node) -> void {
        if (node.isArray()) {
            for (const auto& item : node) {
                self(self, item);
            }
            return;
        }
        if (!node.isObject()) return;

        for (const auto& key : node.getMemberNames()) {
            const Json::Value& val = node[key];
            if (key == "image" || key == "thumbnailUrl" || key == "contentUrl") {
                extractImageField(extractImageField, val);
            } else if ((key == "headline" || key == "alternativeHeadline" || key == "caption") && val.isString()) {
                tokenizeText(val.asString(), kJsonLdHeadlineWeight, out.words);
            } else if ((key == "name" || key == "description") && val.isString()) {
                tokenizeText(val.asString(), kMetaDescriptionWeight, out.words);
            } else if (key == "keywords") {
                if (val.isString()) {
                    tokenizeText(val.asString(), kMetaDescriptionWeight, out.words);
                } else if (val.isArray()) {
                    for (const auto& kw : val) {
                        if (kw.isString()) tokenizeText(kw.asString(), kMetaDescriptionWeight, out.words);
                    }
                }
            } else if (val.isObject() || val.isArray()) {
                self(self, val);
            }
        }
    };

    walkJson(walkJson, root);
}

ParsedDocument HtmlParser::parse(const std::string& htmlContent,
                                 const std::string& pageUrl,
                                 const std::string& declaredCharset) {
    ParsedDocument result;
    if (htmlContent.empty()) return result;

    const char* enc = declaredCharset.empty() ? nullptr : declaredCharset.c_str();
    htmlDocPtr doc = htmlReadMemory(
        htmlContent.data(),
        static_cast<int>(htmlContent.size()),
        pageUrl.c_str(),
        enc,
        HTML_PARSE_RECOVER | HTML_PARSE_NOERROR | HTML_PARSE_NOWARNING
    );
    if (!doc) {
        return result;
    }

    xmlNodePtr root = xmlDocGetRootElement(doc);
    if (!root) {
        xmlFreeDoc(doc);
        return result;
    }

    // Honor <base href="..."> if present
    std::string effectiveBase = pageUrl;
    std::string baseHref;
    findBaseHref(root, baseHref);
    if (!baseHref.empty()) {
        std::string resolvedBase = resolveUrl(pageUrl, baseHref);
        if (!resolvedBase.empty()) {
            effectiveBase = resolvedBase;
        }
    }

    // Tracks image URLs collected inside the current <figure> so <figcaption> text can be attached to them
    std::vector<std::vector<std::string>> figureImageStack;

    auto walk = [&](auto&& self,
                    xmlNodePtr node,
                    int inheritedWeight,
                    const std::string& enclosingAnchorImgUrl) -> void {
        for (xmlNodePtr cur = node; cur != nullptr; cur = cur->next) {
            if (cur->type == XML_TEXT_NODE && cur->content) {
                if (inheritedWeight > 0) {
                    tokenizeText(reinterpret_cast<const char*>(cur->content), inheritedWeight, result.words);
                }
                continue;
            }
            if (cur->type != XML_ELEMENT_NODE || !cur->name) {
                continue;
            }

            std::string tagName = TagsAndStopwords::toLowerAscii(reinterpret_cast<const char*>(cur->name));
            int tagWeight = TagsAndStopwords::getTagWeight(tagName);

            // JSON-LD structured data inside <script type="application/ld+json">
            if (tagName == "script") {
                std::string typeAttr = TagsAndStopwords::toLowerAscii(getAttrValue(cur, "type"));
                if (typeAttr.find("ld+json") != std::string::npos) {
                    parseJsonLd(getNodeTextContent(cur), effectiveBase, result);
                }
                continue;
            }

            // Track <figure> scope so <figcaption> binds to sibling images
            if (tagName == "figure") {
                figureImageStack.emplace_back();
                if (cur->children) {
                    self(self, cur->children, inheritedWeight, enclosingAnchorImgUrl);
                }
                figureImageStack.pop_back();
                continue;
            }

            if (tagName == "figcaption") {
                std::string capText = TagsAndStopwords::trimWhitespace(getNodeTextContent(cur));
                if (!capText.empty() && !figureImageStack.empty()) {
                    for (const auto& figImg : figureImageStack.back()) {
                        appendAltText(result.imageAltText, figImg, capText);
                    }
                }
                int nextWeight = (tagWeight > 1) ? tagWeight : inheritedWeight;
                if (cur->children) {
                    self(self, cur->children, nextWeight, enclosingAnchorImgUrl);
                }
                continue;
            }

            // Handle <img> tags: srcset, data-srcset, lazy attributes, fallback src, plus alt/title
            if (tagName == "img") {
                std::string resolvedImg;
                // If wrapped directly inside <a href="full.jpg"><img src="thumb.jpg"></a>,
                // prefer the full-resolution target URL to avoid indexing duplicate thumbnail + full variants.
                if (!enclosingAnchorImgUrl.empty()) {
                    resolvedImg = enclosingAnchorImgUrl;
                } else {
                    std::string chosenUrl;
                    std::string srcset = getAttrValue(cur, "data-srcset");
                    if (srcset.empty()) srcset = getAttrValue(cur, "srcset");
                    if (!srcset.empty()) {
                        chosenUrl = selectBestFromSrcset(srcset);
                    }

                    if (chosenUrl.empty()) {
                        static constexpr const char* kLazyImgAttrs[] = {
                            "data-src", "data-original", "data-lazy-src", "data-lazy",
                            "data-hi-res-src", "data-url", "src"
                        };
                        for (const char* attr : kLazyImgAttrs) {
                            std::string candidate = getAttrValue(cur, attr);
                            if (!candidate.empty()) {
                                std::string lowerCand = TagsAndStopwords::toLowerAscii(candidate);
                                if (lowerCand.rfind("data:", 0) == 0) continue;
                                chosenUrl = candidate;
                                break;
                            }
                        }
                    }

                    resolvedImg = addCandidateImageUrl(effectiveBase, chosenUrl, result.imageUrls);
                }

                if (!resolvedImg.empty() && !figureImageStack.empty()) {
                    figureImageStack.back().push_back(resolvedImg);
                }

                std::string alt = getAttrValue(cur, "alt");
                if (!alt.empty()) {
                    tokenizeText(alt, kImgAltWeight, result.words);
                    appendAltText(result.imageAltText, resolvedImg, alt);
                }
                std::string title = getAttrValue(cur, "title");
                if (!title.empty()) {
                    tokenizeText(title, kImgTitleWeight, result.words);
                    appendAltText(result.imageAltText, resolvedImg, title);
                }
                continue;
            }

            // Handle <picture><source srcset="...">
            if (tagName == "source") {
                std::string typeAttr = TagsAndStopwords::toLowerAscii(getAttrValue(cur, "type"));
                bool isRasterOrUnspecified = typeAttr.empty() ||
                                             (typeAttr.rfind("image/", 0) == 0 &&
                                              typeAttr.find("svg") == std::string::npos);
                if (isRasterOrUnspecified && enclosingAnchorImgUrl.empty()) {
                    std::string srcset = getAttrValue(cur, "data-srcset");
                    if (srcset.empty()) srcset = getAttrValue(cur, "srcset");
                    if (!srcset.empty()) {
                        std::string u = addCandidateImageUrl(effectiveBase, selectBestFromSrcset(srcset), result.imageUrls);
                        if (!u.empty() && !figureImageStack.empty()) {
                            figureImageStack.back().push_back(u);
                        }
                    }
                }
                continue;
            }

            // Handle <link rel="preload" as="image" href="...">
            if (tagName == "link") {
                std::string rel = TagsAndStopwords::toLowerAscii(getAttrValue(cur, "rel"));
                std::string asAttr = TagsAndStopwords::toLowerAscii(getAttrValue(cur, "as"));
                if (rel == "preload" && asAttr == "image") {
                    std::string href = getAttrValue(cur, "href");
                    if (href.empty()) {
                        std::string ss = getAttrValue(cur, "imagesrcset");
                        if (!ss.empty()) href = selectBestFromSrcset(ss);
                    }
                    addCandidateImageUrl(effectiveBase, href, result.imageUrls);
                }
                continue;
            }

            // Handle <meta> (description, keywords, OpenGraph, Twitter Cards)
            if (tagName == "meta") {
                std::string metaName = TagsAndStopwords::toLowerAscii(getAttrValue(cur, "name"));
                std::string metaProp = TagsAndStopwords::toLowerAscii(getAttrValue(cur, "property"));
                std::string content = getAttrValue(cur, "content");
                if (!content.empty()) {
                    if (metaProp == "og:image" || metaProp == "og:image:url" ||
                        metaProp == "og:image:secure_url" ||
                        metaName == "twitter:image" || metaName == "twitter:image:src" ||
                        metaProp == "twitter:image") {
                        addCandidateImageUrl(effectiveBase, content, result.imageUrls);
                    } else if (metaProp == "og:title" || metaName == "twitter:title") {
                        tokenizeText(content, kOgTitleWeight, result.words);
                    } else if (metaProp == "og:image:alt" || metaName == "twitter:image:alt") {
                        tokenizeText(content, kOgImageAltWeight, result.words);
                    } else if (metaName == "description" || metaName == "keywords" ||
                               metaProp == "og:description" || metaName == "twitter:description") {
                        tokenizeText(content, kMetaDescriptionWeight, result.words);
                    }
                }
                continue;
            }

            // Handle hyperlinks (<a href>, <area href>)
            std::string childAnchorImg = enclosingAnchorImgUrl;
            if (tagName == "a" || tagName == "area") {
                std::string href = getAttrValue(cur, "href");
                if (!href.empty()) {
                    std::string resolved = resolveUrl(effectiveBase, href);
                    if (!resolved.empty()) {
                        if (!TagsAndStopwords::extractImageExtensionFromUrl(resolved).empty()) {
                            if (!isSkippableVectorOrIconUrl(resolved)) {
                                result.imageUrls.insert(resolved);
                                childAnchorImg = resolved;
                                if (!figureImageStack.empty()) {
                                    figureImageStack.back().push_back(resolved);
                                }
                            }
                        } else if (!TagsAndStopwords::isIgnoredNonHtmlUrl(resolved)) {
                            result.documentUrls.insert(resolved);
                        }
                    }
                }
            }

            // Handle frames (<frame src>, <iframe src>)
            if (tagName == "frame" || tagName == "iframe") {
                std::string src = getAttrValue(cur, "src");
                if (!src.empty()) {
                    std::string resolved = resolveUrl(effectiveBase, src);
                    if (!resolved.empty() && !TagsAndStopwords::isIgnoredNonHtmlUrl(resolved)) {
                        result.documentUrls.insert(resolved);
                    }
                }
            }

            if (tagWeight == 0) {
                continue;
            }

            int nextWeight = (tagWeight > 1) ? tagWeight : inheritedWeight;
            if (cur->children) {
                self(self, cur->children, nextWeight, childAnchorImg);
            }
        }
    };

    walk(walk, root, 1, "");
    xmlFreeDoc(doc);
    return result;
}

} // namespace wii
