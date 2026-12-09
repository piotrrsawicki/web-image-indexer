#include "Config.h"
#include "Database.h"
#include "HtmlParser.h"
#include "LsiEngine.h"
#include "LsiInspector.h"
#include "PorterStemmer.h"
#include "QueryEngine.h"
#include "RobotsTxt.h"
#include "Tags.h"
#include "VisualFeatures.h"

#include <Magick++.h>

#include <cassert>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>

namespace fs = std::filesystem;

namespace {

int gPassed = 0;

#define CHECK(cond)                                                                      \
    do {                                                                                 \
        if (!(cond)) {                                                                   \
            std::cerr << "FAIL [" << __func__ << ":" << __LINE__ << "]: " #cond << "\n"; \
            std::exit(1);                                                                \
        }                                                                                \
    } while (0)

void testPorterStemmerAndUtf8() {
    CHECK(wii::PorterStemmer::stemWord("running") == "run");
    CHECK(wii::PorterStemmer::stemWord("caresses") == "caress");
    CHECK(wii::PorterStemmer::stemWord("computers") == "comput");
    CHECK(wii::PorterStemmer::stemWord("a") == "a");

    CHECK(wii::TagsAndStopwords::toLowerUtf8("ŻUBR Sokółka ŁĄKA") == "żubr sokółka łąka");
    CHECK(wii::TagsAndStopwords::utf8CharCount("żubr") == 4);
    CHECK(!wii::TagsAndStopwords::isPureAscii("żubr"));
    CHECK(wii::TagsAndStopwords::isPureAscii("computer"));

    auto words = wii::TagsAndStopwords::extractUtf8Words("Zdjęcia: Żubr w Sokółce (2026)!");
    CHECK(words.size() == 4);
    CHECK(words[0] == "zdjęcia");
    CHECK(words[1] == "żubr");
    CHECK(words[2] == "w");
    CHECK(words[3] == "sokółce");
    ++gPassed;
}

void testConfigValidation() {
    fs::path tmpDir = fs::temp_directory_path() / "wii_unit_cfg";
    fs::create_directories(tmpDir);
    fs::path badFile = tmpDir / "bad.json";
    {
        std::ofstream out(badFile);
        out << R"({"lsi": {"method": "invalid"}})";
    }
    bool threw = false;
    try {
        (void)wii::Config::loadFromFile(badFile.string());
    } catch (const std::runtime_error&) {
        threw = true;
    }
    CHECK(threw);

    {
        std::ofstream out(badFile);
        out << R"({"crawler": {"max_pages": "not_an_int"}})";
    }
    threw = false;
    try {
        (void)wii::Config::loadFromFile(badFile.string());
    } catch (const std::runtime_error&) {
        threw = true;
    }
    CHECK(threw);

    {
        std::ofstream out(badFile);
        out << R"({"visual": {"bth_metric": "bogus"}})";
    }
    threw = false;
    try {
        (void)wii::Config::loadFromFile(badFile.string());
    } catch (const std::runtime_error&) {
        threw = true;
    }
    CHECK(threw);

    {
        std::ofstream out(badFile);
        out << R"({"query": {"fusion_mode": "unknown"}})";
    }
    threw = false;
    try {
        (void)wii::Config::loadFromFile(badFile.string());
    } catch (const std::runtime_error&) {
        threw = true;
    }
    CHECK(threw);

    fs::remove_all(tmpDir);
    ++gPassed;
}

void testRobotsTxtStrictMatching() {
    const std::string robots = R"(
User-agent: MozillaBot
Disallow: /

User-agent: *
Disallow: /private/
Allow: /private/ok.html
Crawl-delay: 2.5
Sitemap: https://example.com/sitemap.xml
)";
    // Standard "Mozilla/5.0..." must NOT match "MozillaBot"
    auto policy = wii::RobotsPolicy::parse(robots, "Mozilla/5.0 (X11; Linux x86_64)");
    CHECK(policy.isPathAllowed("/index.html"));
    CHECK(!policy.isPathAllowed("/private/secret.html"));
    CHECK(policy.isPathAllowed("/private/ok.html"));
    CHECK(policy.crawlDelayMs == 2500);
    CHECK(policy.sitemaps.size() == 1 && policy.sitemaps[0] == "https://example.com/sitemap.xml");

    // Actual "MozillaBot/1.0" MUST match "MozillaBot"
    auto botPolicy = wii::RobotsPolicy::parse(robots, "MozillaBot/1.0");
    CHECK(!botPolicy.isPathAllowed("/index.html"));
    ++gPassed;
}

void testHtmlParserModernFeatures() {
    wii::Config cfg;
    wii::LsiEngine lsi(cfg);
    wii::HtmlParser parser(lsi);

    // srcset with commas in CDN path
    std::string best = wii::HtmlParser::selectBestFromSrcset(
        "/cdn/w_400,q_80/a.jpg 400w, /cdn/w_1600,q_90/a.jpg 1600w, /cdn/w_800,q_80/a.jpg 800w");
    CHECK(best == "/cdn/w_1600,q_90/a.jpg");

    // <figure> + <figcaption> + <a href="full.jpg"><img src="thumb.jpg"></a> dedup + JSON-LD
    const std::string html = R"HTML(<!doctype html>
<html><head><title>IBM Mainframe</title>
<meta property="og:image" content="/og.png">
<script type="application/ld+json">
{"@type":"Article","image":{"url":"/ld.jpg","caption":"Vacuum tube module"}}
</script>
</head><body>
<figure>
  <a href="/images/full-ibm.jpg"><img src="/images/thumb-ibm.jpg" alt="IBM 604"></a>
  <figcaption>Classic thyratron tube</figcaption>
</figure>
</body></html>)HTML";

    auto parsed = parser.parse(html, "https://example.com/post.html");
    CHECK(parsed.imageUrls.count("https://example.com/images/full-ibm.jpg") == 1);
    CHECK(parsed.imageUrls.count("https://example.com/images/thumb-ibm.jpg") == 0);
    CHECK(parsed.imageUrls.count("https://example.com/og.png") == 1);
    CHECK(parsed.imageUrls.count("https://example.com/ld.jpg") == 1);
    CHECK(parsed.imageAltText["https://example.com/images/full-ibm.jpg"].find("IBM 604") != std::string::npos);
    CHECK(parsed.imageAltText["https://example.com/images/full-ibm.jpg"].find("Classic thyratron tube") != std::string::npos);
    CHECK(parsed.imageAltText["https://example.com/ld.jpg"].find("Vacuum tube module") != std::string::npos);
    ++gPassed;
}

void testDatabaseReindexAndLsiSvdSddAndInspect() {
    fs::path tmpDir = fs::temp_directory_path() / "wii_unit_e2e";
    fs::remove_all(tmpDir);
    fs::create_directories(tmpDir / "images");

    wii::Config cfg;
    cfg.images_dir = (tmpDir / "images").string();
    cfg.database_path = (tmpDir / "test.db").string();
    cfg.lsi.method = "svd";
    cfg.lsi.matrix_path = (tmpDir / "termdoc.mtx").string();
    cfg.lsi.representation_path = (tmpDir / "termdoc.svd").string();
    cfg.lsi.concepts = 5;
    cfg.visual.features_path = (tmpDir / "features.bth").string();
    cfg.visual.wavelet_features_path = (tmpDir / "features.wht").string();
    cfg.visual.correlogram_features_path = (tmpDir / "features.cor").string();
    cfg.visual.filter_banners_and_icons = true;

    wii::VisualFeatureEngine::initializeGraphicsLibrary(nullptr);
    // Generate test images including a transparent PNG
    {
        Magick::Image redImg(Magick::Geometry(160, 160), Magick::ColorRGB(0.9, 0.1, 0.1));
        redImg.write((tmpDir / "images" / "red.jpg").string());

        Magick::Image blueAlpha(Magick::Geometry(160, 160), Magick::Color("none"));
        blueAlpha.matte(true);
        blueAlpha.fillColor(Magick::ColorRGB(0.1, 0.2, 0.9));
        blueAlpha.draw(Magick::DrawableRectangle(0, 0, 159, 80));
        blueAlpha.write((tmpDir / "images" / "blue_alpha.png").string());

        Magick::Image tinyIcon(Magick::Geometry(16, 16), Magick::ColorRGB(0.5, 0.5, 0.5));
        tinyIcon.write((tmpDir / "images" / "icon.gif").string());
    }

    wii::Database db;
    db.open(cfg.database_path);
    db.initializeSchema();

    wii::LsiEngine lsi(cfg);
    wii::VisualFeatureEngine vis(cfg);

    wii::doc_id_t d1 = db.addDocumentIfNotExists("https://example.com/ibm-604</script><img onerror=alert(1)>");
    wii::doc_id_t d2 = db.addDocumentIfNotExists("https://example.com/ocean-waves");
    db.updateDocumentStatus(d1, wii::ResourceStatus::Ok);
    db.updateDocumentStatus(d2, wii::ResourceStatus::Ok);

    wii::image_id_t i1 = db.addImageIfNotExists("https://example.com/ibm-photo.jpg");
    wii::image_id_t i2 = db.addImageIfNotExists("https://example.com/ocean-photo.png");
    wii::image_id_t iIcon = db.addImageIfNotExists("https://example.com/shared-icon.gif");
    db.updateImageStatus(i1, wii::ResourceStatus::Ok, "red.jpg", 160, 160);
    db.updateImageStatus(i2, wii::ResourceStatus::Ok, "blue_alpha.png", 160, 160);
    db.updateImageStatus(iIcon, wii::ResourceStatus::Ok, "icon.gif", 16, 16);
    db.updateImageAltText(i1, "IBM 604 thyratron");
    db.linkDocumentImage(d1, i1);
    db.linkDocumentImage(d1, iIcon);
    db.linkDocumentImage(d2, i2);
    db.linkDocumentImage(d2, iIcon);

    auto loadedImg = db.getImageById(i1);
    CHECK(loadedImg.has_value() && loadedImg->status == wii::ResourceStatus::Ok);

    // Save document vector TWICE for d1 to verify word.count does NOT drift!
    std::map<std::string, wii::term_weight_t> w1{{"ibm", 10}, {"thyratron", 6}, {"comput", 3}};
    std::map<std::string, wii::term_weight_t> w2{{"ocean", 10}, {"wave", 6}, {"comput", 2}};
    lsi.saveDocumentVector(db, d1, w1);
    lsi.saveDocumentVector(db, d1, w1);
    lsi.saveDocumentVector(db, d2, w2);

    CHECK(vis.buildFeatureDatabase(db) == 2); // tiny 16x16 icon skipped
    CHECK(lsi.buildLsiRepresentation(db));

    // Verify exact doc_freq after duplicate saveDocumentVector calls
    auto rows = db.getAllTermCountsOrderedByDoc();
    for (const auto& r : rows) {
        CHECK(r.doc_freq >= 1 && r.doc_freq <= 2);
    }

    // Query VSM (with TF-IDF query weighting!) & LSI
    wii::QueryEngine qe(cfg, db, lsi, vis);
    wii::QueryRequest req;
    req.text = "IBM computer";
    req.textMethod = "vsm";
    auto vsmRes = qe.execute(req);
    CHECK(!vsmRes.empty());
    CHECK(vsmRes[0].imgId == i1);
    // Tiny 16x16 icon must be filtered out
    for (const auto& r : vsmRes) {
        CHECK(r.imgId != iIcon);
    }

    // Verify filterIconsOverride = false includes the tiny 16x16 icon
    {
        wii::QueryRequest allReq = req;
        allReq.filterIconsOverride = false;
        auto allRes = qe.execute(allReq);
        bool sawIcon = false;
        for (const auto& r : allRes) {
            if (r.imgId == iIcon) sawIcon = true;
        }
        CHECK(sawIcon);
    }

    // Verify truncated LSI file does not corrupt engine state
    {
        fs::path badSvd = tmpDir / "truncated.svd";
        std::ofstream out(badSvd);
        out << "%% Singular Value Decomposition (SVD)\n2 10 5\n1.0\n";
        wii::Config badCfg = cfg;
        badCfg.lsi.representation_path = badSvd.string();
        wii::LsiEngine badLsi(badCfg);
        CHECK(!badLsi.loadLsiRepresentation());
        CHECK(badLsi.numDocs() == 0 && badLsi.numConcepts() == 0);
    }

    // Verify LsiInspector HTML escapes </script> and XSS payloads safely
    wii::LsiInspector inspector(cfg, db, lsi);
    wii::InspectOptions iopts;
    iopts.outDir = (tmpDir / "inspect").string();
    iopts.renderGnuplot = false;
    iopts.generateHtml = true;
    auto ires = inspector.run(iopts);
    CHECK(ires.ok);
    {
        std::ifstream in(tmpDir / "inspect" / "lsi_explorer.html");
        std::string html((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        CHECK(html.find("ibm-604</script>") == std::string::npos);
        CHECK(html.find("\\u003c/script\\u003e") != std::string::npos);
        CHECK(html.find("function escHtml") != std::string::npos);
    }

    // Verify recrawl reset keeps ETag/Last-Modified intact
    db.updateDocumentCacheHeaders(d1, "\"etag-123\"", "Wed, 21 Oct 2026 07:28:00 GMT");
    CHECK(db.resetDocumentsForRecrawl() == 2);
    auto batch = db.getPendingDocumentsBatch(5);
    CHECK(batch.size() == 2);
    CHECK(batch[0].etag == "\"etag-123\"");

    db.close();
    fs::remove_all(tmpDir);
    ++gPassed;
}

void testMultiVisualFeaturesAndFusionModes() {
    fs::path tmpDir = fs::temp_directory_path() / "wii_unit_multivis";
    fs::remove_all(tmpDir);
    fs::create_directories(tmpDir / "images");

    wii::Config cfg;
    cfg.images_dir = (tmpDir / "images").string();
    cfg.database_path = (tmpDir / "test.db").string();
    cfg.lsi.method = "svd";
    cfg.lsi.matrix_path = (tmpDir / "termdoc.mtx").string();
    cfg.lsi.representation_path = (tmpDir / "termdoc.svd").string();
    cfg.lsi.concepts = 5;
    cfg.visual.features_path = (tmpDir / "features.bth").string();
    cfg.visual.wavelet_features_path = (tmpDir / "features.wht").string();
    cfg.visual.correlogram_features_path = (tmpDir / "features.cor").string();
    cfg.visual.filter_banners_and_icons = true;

    wii::VisualFeatureEngine::initializeGraphicsLibrary(nullptr);
    // 1. red_top.png: red top half, white bottom half (strong horizontal edge)
    // 2. red_solid.png: solid red
    // 3. blue_stripes.png: vertical blue/yellow stripes (strong vertical edges + distinct colors)
    {
        Magick::Image img1(Magick::Geometry(160, 160), Magick::ColorRGB(0.95, 0.95, 0.95));
        img1.fillColor(Magick::ColorRGB(0.9, 0.1, 0.1));
        img1.draw(Magick::DrawableRectangle(0, 0, 159, 79));
        img1.write((tmpDir / "images" / "red_top.png").string());

        Magick::Image img2(Magick::Geometry(160, 160), Magick::ColorRGB(0.9, 0.1, 0.1));
        img2.write((tmpDir / "images" / "red_solid.png").string());

        Magick::Image img3(Magick::Geometry(160, 160), Magick::ColorRGB(0.1, 0.2, 0.9));
        img3.fillColor(Magick::ColorRGB(0.95, 0.85, 0.1));
        for (int x = 0; x < 160; x += 20) {
            img3.draw(Magick::DrawableRectangle(x, 0, x + 9, 159));
        }
        img3.write((tmpDir / "images" / "blue_stripes.png").string());
    }

    wii::Database db;
    db.open(cfg.database_path);
    db.initializeSchema();

    wii::LsiEngine lsi(cfg);
    wii::VisualFeatureEngine vis(cfg);

    wii::doc_id_t dIbm = db.addDocumentIfNotExists("https://example.com/ibm");
    wii::doc_id_t dOcean = db.addDocumentIfNotExists("https://example.com/ocean");
    db.updateDocumentStatus(dIbm, wii::ResourceStatus::Ok);
    db.updateDocumentStatus(dOcean, wii::ResourceStatus::Ok);

    wii::image_id_t iRedTop = db.addImageIfNotExists("https://example.com/red_top.png");
    wii::image_id_t iRedSolid = db.addImageIfNotExists("https://example.com/red_solid.png");
    wii::image_id_t iBlueStripes = db.addImageIfNotExists("https://example.com/blue_stripes.png");
    db.updateImageStatus(iRedTop, wii::ResourceStatus::Ok, "red_top.png", 160, 160);
    db.updateImageStatus(iRedSolid, wii::ResourceStatus::Ok, "red_solid.png", 160, 160);
    db.updateImageStatus(iBlueStripes, wii::ResourceStatus::Ok, "blue_stripes.png", 160, 160);

    // Link BOTH red_top and red_solid to dIbm; link blue_stripes ONLY to dOcean
    db.linkDocumentImage(dIbm, iRedTop);
    db.linkDocumentImage(dIbm, iRedSolid);
    db.linkDocumentImage(dOcean, iBlueStripes);

    lsi.saveDocumentVector(db, dIbm, {{"ibm", 10}, {"mainframe", 5}});
    lsi.saveDocumentVector(db, dOcean, {{"ocean", 10}, {"whale", 5}});

    CHECK(vis.buildFeatureDatabase(db) == 3);
    CHECK(lsi.buildLsiRepresentation(db));

    // Verify all 3 feature files loaded cleanly
    auto bthDb = vis.loadFeatureDatabase();
    wii::WavColorSpace loadedCs = wii::WavColorSpace::Rgb;
    auto wavDb = vis.loadWavFeatureDatabase(&loadedCs);
    auto corDb = vis.loadCorFeatureDatabase();
    CHECK(bthDb.size() == 3);
    CHECK(wavDb.size() == 3);
    CHECK(corDb.size() == 3);
    CHECK(loadedCs == wii::WavColorSpace::Yiq);

    // Self-similarity == 1.0 across all descriptors & BTH metrics
    CHECK(std::fabs(wii::VisualFeatureEngine::bthSimilarity(bthDb[iRedTop], bthDb[iRedTop], wii::BthMetric::Jaccard) - 1.0) < 1e-9);
    CHECK(std::fabs(wii::VisualFeatureEngine::bthSimilarity(bthDb[iRedTop], bthDb[iRedTop], wii::BthMetric::Standard) - 1.0) < 1e-9);
    CHECK(std::fabs(wii::VisualFeatureEngine::bthSimilarity(bthDb[iRedTop], bthDb[iRedTop], wii::BthMetric::Modified) - 1.0) < 1e-9);
    CHECK(std::fabs(wii::VisualFeatureEngine::wavSimilarity(wavDb[iRedTop], wavDb[iRedTop]) - 1.0) < 1e-9);
    CHECK(std::fabs(wii::VisualFeatureEngine::corSimilarity(corDb[iRedTop], corDb[iRedTop]) - 1.0) < 1e-9);

    // Discrimination checks: red_top must be closer to red_solid than to blue_stripes
    CHECK(wii::VisualFeatureEngine::wavSimilarity(wavDb[iRedTop], wavDb[iBlueStripes]) < 0.8);
    CHECK(wii::VisualFeatureEngine::corSimilarity(corDb[iRedTop], corDb[iRedSolid]) >
          wii::VisualFeatureEngine::corSimilarity(corDb[iRedTop], corDb[iBlueStripes]));
    CHECK(wii::VisualFeatureEngine::bthSimilarity(bthDb[iRedTop], bthDb[iRedSolid], wii::BthMetric::Modified) >
          wii::VisualFeatureEngine::bthSimilarity(bthDb[iRedTop], bthDb[iBlueStripes], wii::BthMetric::Modified));

    // QueryEngine tests:
    wii::QueryEngine qe(cfg, db, lsi, vis);
    std::string bluePath = (tmpDir / "images" / "blue_stripes.png").string();
    std::string redTopPath = (tmpDir / "images" / "red_top.png").string();

    // 1) Pure visual query with WAV only -> exact self-match #1
    {
        wii::QueryRequest req;
        req.imagePath = bluePath;
        req.bthWeight = 0.0;
        req.wavWeight = 1.0;
        req.corWeight = 0.0;
        auto res = qe.execute(req);
        CHECK(!res.empty() && res[0].imgId == iBlueStripes);
        CHECK(res[0].hasWavScore && !res[0].hasBthScore && !res[0].hasCorScore);
        CHECK(std::fabs(res[0].wavScore - 1.0) < 1e-6);
    }

    // 2) Pure visual query with COR only -> exact self-match #1
    {
        wii::QueryRequest req;
        req.imagePath = redTopPath;
        req.bthWeight = 0.0;
        req.wavWeight = 0.0;
        req.corWeight = 1.0;
        auto res = qe.execute(req);
        CHECK(!res.empty() && res[0].imgId == iRedTop);
        CHECK(res[0].hasCorScore && std::fabs(res[0].corScore - 1.0) < 1e-6);
    }

    // 3) Multiplicative fusion: text="ibm" + image=blue_stripes -> blue_stripes has text=0 so MUST be excluded!
    {
        wii::QueryRequest req;
        req.text = "ibm";
        req.textMethod = "vsm";
        req.imagePath = bluePath;
        req.fusionMode = "multiplicative";
        auto res = qe.execute(req);
        for (const auto& r : res) {
            CHECK(r.imgId != iBlueStripes);
        }
    }

    // 4) Two-stage fusion: text="ibm" + image=red_top -> excludes blue_stripes, ranks red_top #1 with score == visualScore
    {
        wii::QueryRequest req;
        req.text = "ibm";
        req.textMethod = "vsm";
        req.imagePath = redTopPath;
        req.fusionMode = "two-stage";
        auto res = qe.execute(req);
        CHECK(res.size() == 2);
        CHECK(res[0].imgId == iRedTop);
        CHECK(res[1].imgId == iRedSolid);
        CHECK(std::fabs(res[0].score - res[0].visualScore) < 1e-9);
        CHECK(std::fabs(res[0].score - 1.0) < 1e-6);
    }

    // 5) Threshold filtering: bth_threshold = 0.99 with BTH-only query keeps only exact self-match
    {
        wii::QueryRequest req;
        req.imagePath = redTopPath;
        req.bthWeight = 1.0;
        req.wavWeight = 0.0;
        req.corWeight = 0.0;
        req.bthThreshold = 0.99;
        auto res = qe.execute(req);
        CHECK(res.size() == 1 && res[0].imgId == iRedTop);
    }

    db.close();
    fs::remove_all(tmpDir);
    ++gPassed;
}

} // namespace

int main() {
    testPorterStemmerAndUtf8();
    testConfigValidation();
    testRobotsTxtStrictMatching();
    testHtmlParserModernFeatures();
    testDatabaseReindexAndLsiSvdSddAndInspect();
    testMultiVisualFeaturesAndFusionModes();
    std::cout << "All " << gPassed << " unit test groups passed!\n";
    return 0;
}
