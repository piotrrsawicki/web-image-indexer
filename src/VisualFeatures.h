#pragma once

#include "Config.h"
#include "Database.h"
#include "Types.h"

#include <array>
#include <cstdint>
#include <map>
#include <string>
#include <vector>

namespace wii {

// Binary Tile Histogram (BTH) constants
constexpr int kBthPixelThreshold = 4;    // Percentage threshold (> 4%)
constexpr int kBthTileWidth = 32;
constexpr int kBthTileHeight = 32;
constexpr int kBthHorizTiles = 8;
constexpr int kBthVertTiles = 8;
constexpr int kBthNumTiles = kBthHorizTiles * kBthVertTiles; // 64
constexpr int kBthBinsPerTile = 29;
constexpr int kBthNumBits = kBthNumTiles * kBthBinsPerTile;  // 1856
constexpr int kBthNumBytes = kBthNumBits / 8;                // 232

// 2D Haar Wavelet Transform (WAV) constants
constexpr int kWavWidth = 128;
constexpr int kWavHeight = 128;
constexpr int kWavSteps = 7;          // 2^7 = 128
constexpr int kWavNumCoeffs = 40;     // Top-40 largest-magnitude AC coefficients per channel
constexpr int kWavChannels = 3;       // YIQ or RGB
constexpr uint16_t kWavEmptyPos = 0xFFFF;

// Color Autocorrelogram (COR) constants
constexpr int kCorWidth = 128;
constexpr int kCorHeight = 128;
constexpr int kCorColorBins = 64;     // 4x4x4 quantized RGB
constexpr int kCorNumDistances = 4;   // Chebyshev distances {1, 3, 5, 7}
constexpr int kCorVectorSize = kCorColorBins * kCorNumDistances; // 256
constexpr std::array<int, kCorNumDistances> kCorDistances = {1, 3, 5, 7};

enum class BthMetric {
    Jaccard,
    Standard,
    Modified
};

enum class WavColorSpace : uint8_t {
    Yiq = 0,
    Rgb = 1
};

BthMetric parseBthMetric(const std::string& name);
WavColorSpace parseWavColorSpace(const std::string& name);

struct BthVector {
    std::array<uint8_t, kBthNumBytes> bytes{};
};

struct WavCoeff {
    uint16_t pos = kWavEmptyPos; // y * kWavWidth + x (0..16383), or kWavEmptyPos if unused
    int8_t sign = 0;             // +1, -1, or 0
};

struct WavVector {
    std::array<float, kWavChannels> dc{}; // Normalized DC average per channel
    std::array<std::array<WavCoeff, kWavNumCoeffs>, kWavChannels> coeffs{};
    WavColorSpace colorSpace = WavColorSpace::Yiq;
};

struct CorVector {
    std::array<float, kCorVectorSize> gamma{}; // gamma[color * kCorNumDistances + distIdx] in [0, 1]
};

struct ImageMetadata {
    int width = 0;
    int height = 0;

    double aspectRatio() const {
        return (height > 0) ? (static_cast<double>(width) / static_cast<double>(height)) : 0.0;
    }
    int mass() const { return width * height; }
    bool isBanner(double minAr, double maxAr) const {
        double ar = aspectRatio();
        return ar < minAr || ar > maxAr;
    }
    bool isIcon(int minMass) const { return mass() < minMass; }
};

struct VisualQueryOptions {
    BthMetric bthMetric = BthMetric::Jaccard;
    bool useBth = true;
    bool useWav = true;
    bool useCor = true;
};

struct VisualMatch {
    image_id_t img_id = kInvalidImageId;
    int hamming_distance = kBthNumBits;
    score_t bth_similarity = 0.0;
    score_t wav_similarity = 0.0;
    score_t cor_similarity = 0.0;
    bool has_bth = false;
    bool has_wav = false;
    bool has_cor = false;
    score_t similarity = 0.0; // Default similarity (BTH similarity when available)
};

class VisualFeatureEngine {
public:
    explicit VisualFeatureEngine(const Config& config);

    // Must be called once before loading images (safe to call multiple times).
    static void initializeGraphicsLibrary(const char* argv0 = nullptr);

    // Decodes an image once and computes any requested subset of BTH, WAV, and COR descriptors.
    bool computeAllFeaturesFromFile(const std::string& filePath,
                                    BthVector* outBth,
                                    WavVector* outWav,
                                    CorVector* outCor,
                                    ImageMetadata* outMeta = nullptr,
                                    WavColorSpace wavCs = WavColorSpace::Yiq) const;

    // Convenience wrappers for single-descriptor extraction.
    bool computeBthFromFile(const std::string& filePath, BthVector& outVec, ImageMetadata* outMeta = nullptr) const;
    bool computeWavFromFile(const std::string& filePath,
                            WavVector& outVec,
                            ImageMetadata* outMeta = nullptr,
                            WavColorSpace wavCs = WavColorSpace::Yiq) const;
    bool computeCorFromFile(const std::string& filePath, CorVector& outVec, ImageMetadata* outMeta = nullptr) const;

    // Reads original dimensions only (fast check during crawl).
    bool probeImageDimensions(const std::string& filePath, ImageMetadata& outMeta) const;

    // Builds BTH, WAV, and COR feature files in a single pass over all downloaded images in SQLite.
    int buildFeatureDatabase(Database& db) const;

    // Load saved feature databases from disk.
    std::map<image_id_t, BthVector> loadFeatureDatabase() const;
    std::map<image_id_t, WavVector> loadWavFeatureDatabase(WavColorSpace* outCs = nullptr) const;
    std::map<image_id_t, CorVector> loadCorFeatureDatabase() const;

    // BTH metrics
    static int hammingDistance(const BthVector& a, const BthVector& b);
    static score_t jaccardSimilarity(const BthVector& a, const BthVector& b);
    static score_t bthSimilarity(const BthVector& a,
                                 const BthVector& b,
                                 BthMetric metric,
                                 int* outHamming = nullptr);

    // Haar Wavelet & Color Autocorrelogram similarities in [0, 1]
    static score_t wavSimilarity(const WavVector& a, const WavVector& b);
    static score_t corSimilarity(const CorVector& a, const CorVector& b);

    // Executes a visual query across enabled feature indices (BTH, WAV, COR).
    std::map<image_id_t, VisualMatch> queryByImage(const std::string& queryImagePath,
                                                   const VisualQueryOptions& opts = {}) const;

private:
    Config config_;
};

} // namespace wii
