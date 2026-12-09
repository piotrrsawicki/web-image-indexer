#pragma once

#include "Config.h"
#include "Database.h"
#include "LsiEngine.h"

#include <string>
#include <vector>

namespace wii {

struct InspectOptions {
    std::string outDir = "data/inspect";
    int topConcepts = 15;
    int topTerms = 40;
    int maxDocLabels = 40;
    int maxTsneDocs = 300;
    double tsnePerplexity = 15.0;
    int tsneIterations = 500;
    bool renderGnuplot = true;
    bool generateHtml = true;
};

struct InspectResult {
    bool ok = false;
    int numDocs = 0;
    int numTerms = 0;
    int numConcepts = 0;
    std::string format;
    std::vector<std::string> generatedFiles;
    std::vector<std::string> renderedPngs;
};

class LsiInspector {
public:
    LsiInspector(const Config& config, Database& db, LsiEngine& lsiEngine);

    InspectResult run(const InspectOptions& options);

    // Produces a compact human-readable slug from a document URL.
    static std::string makeShortDocLabel(const std::string& url, size_t maxLen = 28);

private:
    Config config_;
    Database& db_;
    LsiEngine& lsiEngine_;

    static bool runGnuplotScript(const std::string& workDir, const std::string& scriptName);
};

} // namespace wii
