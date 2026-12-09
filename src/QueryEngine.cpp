#include "QueryEngine.h"
#include "Tags.h"

#include <algorithm>
#include <filesystem>
#include <iostream>
#include <map>
#include <set>

namespace fs = std::filesystem;

namespace wii {

namespace {

constexpr score_t kMinTextScoreEps = 1e-6;
constexpr score_t kMinScoreEps = 1e-9;

enum class TextMethod {
    Lsi,
    Vsm
};

enum class FusionMode {
    Additive,
    Multiplicative,
    TwoStage
};

TextMethod parseTextMethod(const std::string& name) {
    return (TagsAndStopwords::toLowerAscii(name) == "vsm") ? TextMethod::Vsm : TextMethod::Lsi;
}

FusionMode parseFusionMode(const std::string& name) {
    std::string lower = TagsAndStopwords::toLowerAscii(name);
    if (lower == "two-stage") return FusionMode::TwoStage;
    if (lower == "multiplicative") return FusionMode::Multiplicative;
    return FusionMode::Additive;
}

struct EffectiveQueryParams {
    int topK = 20;
    double textWeight = 0.5;
    double visualWeight = 0.5;
    double bthWeight = 0.5;
    double wavWeight = 0.3;
    double corWeight = 0.2;
    score_t textThreshold = 0.0;
    score_t bthThreshold = 0.0;
    score_t wavThreshold = 0.0;
    score_t corThreshold = 0.0;
    TextMethod textMethod = TextMethod::Lsi;
    FusionMode fusionMode = FusionMode::Additive;
    BthMetric bthMetric = BthMetric::Jaccard;
    bool filterBannersAndIcons = false;
    VisualQueryOptions visualOpts;
};

EffectiveQueryParams resolveQueryParams(const Config& config,
                                        const QueryRequest& request,
                                        bool useVisual) {
    EffectiveQueryParams p;
    p.topK = (request.topK > 0) ? request.topK : config.query.top_k;
    p.textWeight = (request.textWeight >= 0.0) ? request.textWeight : config.query.text_weight;
    p.visualWeight = (request.visualWeight >= 0.0) ? request.visualWeight : config.query.visual_weight;
    p.bthWeight = (request.bthWeight >= 0.0) ? request.bthWeight : config.query.bth_weight;
    p.wavWeight = (request.wavWeight >= 0.0) ? request.wavWeight : config.query.wav_weight;
    p.corWeight = (request.corWeight >= 0.0) ? request.corWeight : config.query.cor_weight;

    p.textThreshold = (request.textThreshold >= 0.0) ? request.textThreshold : config.query.text_threshold;
    p.bthThreshold = (request.bthThreshold >= 0.0) ? request.bthThreshold : config.query.bth_threshold;
    p.wavThreshold = (request.wavThreshold >= 0.0) ? request.wavThreshold : config.query.wav_threshold;
    p.corThreshold = (request.corThreshold >= 0.0) ? request.corThreshold : config.query.cor_threshold;

    p.textMethod = parseTextMethod(request.textMethod.empty() ? config.query.text_method : request.textMethod);
    p.fusionMode = parseFusionMode(request.fusionMode.empty() ? config.query.fusion_mode : request.fusionMode);
    p.bthMetric = parseBthMetric(request.bthMetric.empty() ? config.visual.bth_metric : request.bthMetric);
    p.filterBannersAndIcons = request.filterIconsOverride.value_or(config.visual.filter_banners_and_icons);

    if (useVisual) {
        p.visualOpts.bthMetric = p.bthMetric;
        p.visualOpts.useBth = (p.bthWeight > 0.0);
        p.visualOpts.useWav = (p.wavWeight > 0.0);
        p.visualOpts.useCor = (p.corWeight > 0.0);
        if (!p.visualOpts.useBth && !p.visualOpts.useWav && !p.visualOpts.useCor) {
            p.visualOpts.useBth = true;
            p.bthWeight = 1.0;
        }
    }
    return p;
}

void applyVisualMatch(const VisualMatch& vm, const EffectiveQueryParams& params, QueryResultItem& item) {
    item.hasVisualScore = true;
    double visNum = 0.0;
    double visDen = 0.0;

    if (params.visualOpts.useBth && vm.has_bth) {
        item.hasBthScore = true;
        item.hammingDistance = vm.hamming_distance;
        item.bthScore = (vm.bth_similarity >= params.bthThreshold) ? vm.bth_similarity : 0.0;
        visNum += params.bthWeight * item.bthScore;
        visDen += params.bthWeight;
    }
    if (params.visualOpts.useWav && vm.has_wav) {
        item.hasWavScore = true;
        item.wavScore = (vm.wav_similarity >= params.wavThreshold) ? vm.wav_similarity : 0.0;
        visNum += params.wavWeight * item.wavScore;
        visDen += params.wavWeight;
    }
    if (params.visualOpts.useCor && vm.has_cor) {
        item.hasCorScore = true;
        item.corScore = (vm.cor_similarity >= params.corThreshold) ? vm.cor_similarity : 0.0;
        visNum += params.corWeight * item.corScore;
        visDen += params.corWeight;
    }
    item.visualScore = (visDen > 0.0) ? (visNum / visDen) : 0.0;
}

// Computes the fused score for `item`. Returns false if the candidate should be excluded.
bool computeFusedScore(bool useText,
                       bool useVisual,
                       const EffectiveQueryParams& params,
                       QueryResultItem& item) {
    if (useText && useVisual) {
        switch (params.fusionMode) {
            case FusionMode::TwoStage:
                // Stage 1 filter: must pass text match threshold; Stage 2 rank: purely by visual similarity
                if (item.textScore <= kMinTextScoreEps || item.visualScore <= kMinScoreEps) {
                    return false;
                }
                item.score = item.visualScore;
                return true;

            case FusionMode::Multiplicative:
                item.score = item.textScore * item.visualScore;
                return item.score > kMinScoreEps;

            case FusionMode::Additive:
            default: {
                double denom = params.textWeight + params.visualWeight;
                if (denom <= 0.0) denom = 1.0;
                item.score = (params.textWeight * item.textScore + params.visualWeight * item.visualScore) / denom;
                return item.score > kMinScoreEps;
            }
        }
    }

    if (useText) {
        if (item.textScore <= kMinTextScoreEps) return false;
        item.score = item.textScore;
        return true;
    }

    if (item.visualScore <= kMinScoreEps) return false;
    item.score = item.visualScore;
    return true;
}

} // namespace

QueryEngine::QueryEngine(const Config& config,
                         Database& db,
                         LsiEngine& lsiEngine,
                         VisualFeatureEngine& visualEngine)
    : config_(config),
      db_(db),
      lsiEngine_(lsiEngine),
      visualEngine_(visualEngine) {}

std::vector<QueryResultItem> QueryEngine::execute(const QueryRequest& request) {
    const bool useText = !request.text.empty();
    const bool useVisual = !request.imagePath.empty();
    if (!useText && !useVisual) {
        return {};
    }

    EffectiveQueryParams params = resolveQueryParams(config_, request, useVisual);

    std::map<image_id_t, ImageTextMatch> textImgMatches;
    if (useText) {
        std::map<doc_id_t, score_t> docScores =
            (params.textMethod == TextMethod::Vsm)
                ? lsiEngine_.queryDocumentsVsm(db_, request.text)
                : lsiEngine_.queryDocumentsLsi(db_, request.text);
        textImgMatches = lsiEngine_.mapDocScoresToImages(db_, docScores, request.text);
    }

    std::map<image_id_t, VisualMatch> visualImgMatches;
    if (useVisual) {
        visualImgMatches = visualEngine_.queryByImage(request.imagePath, params.visualOpts);
    }

    // Gather candidate image IDs and batch-fetch image & document metadata to avoid N+1 SQLite queries
    std::set<image_id_t> candidateIds;
    std::set<doc_id_t> matchedDocIds;
    for (const auto& [imgId, match] : textImgMatches) {
        candidateIds.insert(imgId);
        if (match.bestDocId != kInvalidDocId) {
            matchedDocIds.insert(match.bestDocId);
        }
    }
    for (const auto& [imgId, _] : visualImgMatches) {
        candidateIds.insert(imgId);
    }

    std::vector<image_id_t> candidateVec(candidateIds.begin(), candidateIds.end());
    std::vector<doc_id_t> matchedDocVec(matchedDocIds.begin(), matchedDocIds.end());
    std::map<image_id_t, ImageRecord> imageMap = db_.getImagesByIds(candidateVec);
    std::map<doc_id_t, DocumentRecord> docMap = db_.getDocumentsByIds(matchedDocVec);

    std::vector<QueryResultItem> items;
    items.reserve(candidateIds.size());

    for (image_id_t imgId : candidateIds) {
        auto imgIt = imageMap.find(imgId);
        if (imgIt == imageMap.end() || imgIt->second.status != ResourceStatus::Ok) {
            continue;
        }
        const auto& imgRec = imgIt->second;

        if (params.filterBannersAndIcons && imgRec.width > 0 && imgRec.height > 0) {
            ImageMetadata meta{imgRec.width, imgRec.height};
            if (meta.isBanner(config_.visual.min_aspect_ratio, config_.visual.max_aspect_ratio) ||
                meta.isIcon(config_.visual.min_mass)) {
                continue;
            }
        }

        QueryResultItem item;
        item.imgId = imgId;
        item.imagePath = (fs::path(config_.images_dir) / imgRec.name).string();
        item.imageUrl = imgRec.url;
        item.width = imgRec.width;
        item.height = imgRec.height;

        doc_id_t matchedDocId = kInvalidDocId;
        if (useText) {
            auto it = textImgMatches.find(imgId);
            if (it != textImgMatches.end()) {
                item.hasTextScore = true;
                score_t rawText = std::max(0.0, it->second.score);
                item.textScore = (rawText > kMinTextScoreEps && rawText >= params.textThreshold) ? rawText : 0.0;
                matchedDocId = it->second.bestDocId;
            }
        }

        // Show the actual highest-scoring document URL rather than an arbitrary first page
        if (matchedDocId != kInvalidDocId) {
            auto docIt = docMap.find(matchedDocId);
            if (docIt != docMap.end()) {
                item.pageUrl = docIt->second.url;
            }
        }
        if (item.pageUrl.empty()) {
            auto pageUrls = db_.getDocumentUrlsForImage(imgId);
            if (!pageUrls.empty()) {
                item.pageUrl = pageUrls.front();
            }
        }

        if (useVisual) {
            auto it = visualImgMatches.find(imgId);
            if (it != visualImgMatches.end()) {
                applyVisualMatch(it->second, params, item);
            }
        }

        if (!computeFusedScore(useText, useVisual, params, item)) {
            continue;
        }

        items.push_back(std::move(item));
    }

    std::sort(items.begin(), items.end(), [](const QueryResultItem& a, const QueryResultItem& b) {
        if (a.score != b.score) return a.score > b.score;
        if (a.textScore != b.textScore) return a.textScore > b.textScore;
        if (a.visualScore != b.visualScore) return a.visualScore > b.visualScore;
        long long areaA = static_cast<long long>(a.width) * static_cast<long long>(a.height);
        long long areaB = static_cast<long long>(b.width) * static_cast<long long>(b.height);
        if (areaA != areaB) return areaA > areaB;
        return a.imgId < b.imgId;
    });

    if (params.topK > 0 && static_cast<int>(items.size()) > params.topK) {
        items.resize(static_cast<size_t>(params.topK));
    }

    for (size_t i = 0; i < items.size(); ++i) {
        items[i].rank = static_cast<int>(i + 1);
    }

    return items;
}

} // namespace wii
