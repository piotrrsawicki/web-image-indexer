#pragma once

#include "Config.h"
#include "Database.h"
#include "LsiEngine.h"
#include "Types.h"
#include "VisualFeatures.h"

#include <optional>
#include <string>
#include <vector>

namespace wii {

struct QueryRequest {
    std::string text;
    std::string imagePath;
    std::string textMethod; // "lsi" or "vsm" (empty = use config)
    std::string fusionMode; // "additive", "multiplicative", or "two-stage" (empty = use config)
    std::string bthMetric;  // "jaccard", "standard", or "modified" (empty = use config)
    int topK = 0;           // <= 0 = use config
    double textWeight = -1.0;
    double visualWeight = -1.0;
    double bthWeight = -1.0;
    double wavWeight = -1.0;
    double corWeight = -1.0;
    double textThreshold = -1.0;
    double bthThreshold = -1.0;
    double wavThreshold = -1.0;
    double corThreshold = -1.0;
    std::optional<bool> filterIconsOverride; // unset = use config
};

struct QueryResultItem {
    int rank = 0;
    image_id_t imgId = kInvalidImageId;
    score_t score = 0.0;
    score_t textScore = 0.0;
    score_t visualScore = 0.0;
    score_t bthScore = 0.0;
    score_t wavScore = 0.0;
    score_t corScore = 0.0;
    int hammingDistance = -1;
    bool hasTextScore = false;
    bool hasVisualScore = false;
    bool hasBthScore = false;
    bool hasWavScore = false;
    bool hasCorScore = false;
    std::string imagePath;
    std::string imageUrl;
    std::string pageUrl;
    int width = 0;
    int height = 0;
};

class QueryEngine {
public:
    QueryEngine(const Config& config,
                Database& db,
                LsiEngine& lsiEngine,
                VisualFeatureEngine& visualEngine);

    std::vector<QueryResultItem> execute(const QueryRequest& request);

private:
    Config config_;
    Database& db_;
    LsiEngine& lsiEngine_;
    VisualFeatureEngine& visualEngine_;
};

} // namespace wii
