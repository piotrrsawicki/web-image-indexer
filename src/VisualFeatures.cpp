#include "VisualFeatures.h"
#include "Tags.h"

#include <Magick++.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <mutex>

namespace fs = std::filesystem;

namespace wii {

namespace {

static_assert(sizeof(image_id_t) == sizeof(int32_t),
              "Visual feature binary files serialize 32-bit image IDs");

constexpr char kBthFileMagic[8] = {'W', 'I', 'I', 'B', 'T', 'H', '0', '1'};
constexpr char kWavFileMagic[8] = {'W', 'I', 'I', 'W', 'H', 'T', '0', '1'};
constexpr char kCorFileMagic[8] = {'W', 'I', 'I', 'C', 'O', 'R', '0', '1'};

constexpr size_t kWavRecordBytes = sizeof(image_id_t) +
                                   kWavChannels * sizeof(float) +
                                   kWavChannels * kWavNumCoeffs * (sizeof(uint16_t) + sizeof(int8_t));

constexpr double kBthModifiedScale = 341.0; // Empirical scaling factor for density-normalized Hamming
constexpr double kWavZeroEps = 1e-4;
constexpr double kWavDcDecay = 3.0;
constexpr double kWavDcWeight = 0.35;
constexpr double kWavCoeffWeight = 0.65;

std::once_flag gMagickInitFlag;

inline int scaleChannelTo255(Magick::Quantum q) {
    int v = static_cast<int>((static_cast<double>(q) * 255.0) / static_cast<double>(MaxRGB) + 0.5);
    return std::clamp(v, 0, 255);
}

inline void setBit(std::array<uint8_t, kBthNumBytes>& bytes, int bitIndex) {
    bytes[static_cast<size_t>(bitIndex / 8)] |= static_cast<uint8_t>(1u << (bitIndex % 8));
}

inline void rgbToHsv(int r, int g, int b, int& h, int& s, int& v) {
    double maxVal = static_cast<double>(std::max({r, g, b}));
    double minVal = static_cast<double>(std::min({r, g, b}));

    double saturation = (maxVal != 0.0) ? ((maxVal - minVal) / maxVal) : 0.0;
    double value = maxVal / 255.0;

    double hue = 0.0;
    if (saturation != 0.0) {
        double delta = maxVal - minVal;
        if (r == static_cast<int>(maxVal)) {
            hue = static_cast<double>(g - b) / delta;
        } else if (g == static_cast<int>(maxVal)) {
            hue = 2.0 + static_cast<double>(b - r) / delta;
        } else {
            hue = 4.0 + static_cast<double>(r - g) / delta;
        }
        hue *= 60.0;
        if (hue < 0.0) hue += 360.0;
    }

    s = static_cast<int>(saturation * 100.0 + 0.5);
    v = static_cast<int>(value * 100.0 + 0.5);
    h = static_cast<int>(hue);
}

// Maps hue in [0, 360) into 9 perceptual chromatic sectors.
inline int hueToSector(int h) {
    if (h < 25 || h >= 335) return 0; // red
    if (h < 48) return 1;             // orange
    if (h < 66) return 2;             // yellow
    if (h < 160) return 3;            // green
    if (h < 185) return 4;            // cyan-green
    if (h < 200) return 5;            // cyan
    if (h < 270) return 6;            // blue
    if (h < 295) return 7;            // purple
    return 8;                         // magenta
}

// Quantizes HSV (h in [0,360), s/v in [0,100]) into 29 perceptual BTH color bins.
inline int quantizeHsvBin(int h, int s, int v) {
    if (v < 25) return 0;              // black
    if (v > 75 && s < 20) return 1;    // white
    if (v >= 75 && s >= 20) {
        return 2 + hueToSector(h);     // 9 bright chromatic hues (bins 2..10)
    }
    int base = (s > 50) ? 11 : 20;     // 9 saturated (11..19) or 9 desaturated (20..28) mid-value hues
    return base + hueToSector(h);
}

void haarTransform1D(double* data, int n) {
    constexpr double kInvSqrt2 = 0.70710678118654752440;
    std::vector<double> tmp(static_cast<size_t>(n));
    for (int len = n; len >= 2; len >>= 1) {
        int half = len >> 1;
        for (int i = 0; i < half; ++i) {
            double a = data[2 * i];
            double b = data[2 * i + 1];
            tmp[static_cast<size_t>(i)] = (a + b) * kInvSqrt2;
            tmp[static_cast<size_t>(half + i)] = (a - b) * kInvSqrt2;
        }
        std::memcpy(data, tmp.data(), static_cast<size_t>(len) * sizeof(double));
    }
}

void haarTransform2D(std::vector<double>& mat, int width, int height) {
    // 1. Standard 1D Haar decomposition along every row
    for (int y = 0; y < height; ++y) {
        haarTransform1D(mat.data() + static_cast<size_t>(y) * static_cast<size_t>(width), width);
    }
    // 2. Standard 1D Haar decomposition along every column
    std::vector<double> col(static_cast<size_t>(height));
    for (int x = 0; x < width; ++x) {
        for (int y = 0; y < height; ++y) {
            col[static_cast<size_t>(y)] = mat[static_cast<size_t>(y * width + x)];
        }
        haarTransform1D(col.data(), height);
        for (int y = 0; y < height; ++y) {
            mat[static_cast<size_t>(y * width + x)] = col[static_cast<size_t>(y)];
        }
    }
}

Magick::Image resizeToTrueColor(const Magick::Image& src, int width, int height) {
    Magick::Image resized = src;
    Magick::Geometry geom(static_cast<unsigned int>(width), static_cast<unsigned int>(height));
    geom.aspect(true);
    resized.resize(geom);
    resized.type(Magick::TrueColorType);
    return resized;
}

void computeBthFromPixels(const Magick::PixelPacket* pixels, int targetW, BthVector& outVec) {
    outVec.bytes.fill(0);

    int tile = 0;
    for (int tx = 0; tx < kBthHorizTiles; ++tx) {
        int xStart = tx * kBthTileWidth;
        int xEnd = xStart + kBthTileWidth;
        for (int ty = 0; ty < kBthVertTiles; ++ty) {
            int yStart = ty * kBthTileHeight;
            int yEnd = yStart + kBthTileHeight;

            std::array<int, kBthBinsPerTile> hist{};
            int pixelCount = 0;

            for (int x = xStart; x < xEnd; ++x) {
                for (int y = yStart; y < yEnd; ++y) {
                    const Magick::PixelPacket& px = pixels[y * targetW + x];
                    int r = scaleChannelTo255(px.red);
                    int g = scaleChannelTo255(px.green);
                    int b = scaleChannelTo255(px.blue);

                    int h = 0, s = 0, v = 0;
                    rgbToHsv(r, g, b, h, s, v);
                    hist[static_cast<size_t>(quantizeHsvBin(h, s, v))]++;
                    ++pixelCount;
                }
            }

            for (int bin = 0; bin < kBthBinsPerTile; ++bin) {
                int pct = (pixelCount > 0) ? ((hist[static_cast<size_t>(bin)] * 100) / pixelCount) : 0;
                if (pct > kBthPixelThreshold) {
                    setBit(outVec.bytes, tile * kBthBinsPerTile + bin);
                }
            }
            ++tile;
        }
    }
}

void computeWavFrom128Pixels(const Magick::PixelPacket* pixels, WavColorSpace wavCs, WavVector& outWav) {
    outWav.colorSpace = wavCs;
    constexpr int kNumPixels = kWavWidth * kWavHeight;
    std::array<std::vector<double>, kWavChannels> channels = {
        std::vector<double>(static_cast<size_t>(kNumPixels)),
        std::vector<double>(static_cast<size_t>(kNumPixels)),
        std::vector<double>(static_cast<size_t>(kNumPixels))
    };

    for (int i = 0; i < kNumPixels; ++i) {
        double r = static_cast<double>(scaleChannelTo255(pixels[i].red)) / 255.0;
        double g = static_cast<double>(scaleChannelTo255(pixels[i].green)) / 255.0;
        double b = static_cast<double>(scaleChannelTo255(pixels[i].blue)) / 255.0;
        if (wavCs == WavColorSpace::Yiq) {
            channels[0][static_cast<size_t>(i)] = 0.299 * r + 0.587 * g + 0.114 * b;
            channels[1][static_cast<size_t>(i)] = 0.596 * r - 0.274 * g - 0.322 * b;
            channels[2][static_cast<size_t>(i)] = 0.211 * r - 0.523 * g + 0.312 * b;
        } else {
            channels[0][static_cast<size_t>(i)] = r;
            channels[1][static_cast<size_t>(i)] = g;
            channels[2][static_cast<size_t>(i)] = b;
        }
    }

    struct CoeffCandidate {
        uint16_t pos;
        double val;
    };
    std::vector<CoeffCandidate> candidates;
    candidates.reserve(static_cast<size_t>(kNumPixels - 1));

    for (int c = 0; c < kWavChannels; ++c) {
        auto& chData = channels[static_cast<size_t>(c)];
        haarTransform2D(chData, kWavWidth, kWavHeight);

        // Orthonormal 2D Haar scales DC by sqrt(W*H) = 128; divide to store true channel mean
        outWav.dc[static_cast<size_t>(c)] = static_cast<float>(chData[0] / static_cast<double>(kWavWidth));

        candidates.clear();
        for (int idx = 1; idx < kNumPixels; ++idx) {
            double val = chData[static_cast<size_t>(idx)];
            if (std::fabs(val) > kWavZeroEps) {
                candidates.push_back({static_cast<uint16_t>(idx), val});
            }
        }

        size_t keep = std::min(candidates.size(), static_cast<size_t>(kWavNumCoeffs));
        if (keep > 0) {
            std::partial_sort(
                candidates.begin(),
                candidates.begin() + static_cast<std::ptrdiff_t>(keep),
                candidates.end(),
                [](const CoeffCandidate& a, const CoeffCandidate& b) {
                    double absA = std::fabs(a.val);
                    double absB = std::fabs(b.val);
                    if (absA != absB) return absA > absB;
                    return a.pos < b.pos;
                });
            candidates.resize(keep);
            std::sort(candidates.begin(), candidates.end(),
                      [](const CoeffCandidate& a, const CoeffCandidate& b) { return a.pos < b.pos; });
        }

        auto& dstArr = outWav.coeffs[static_cast<size_t>(c)];
        for (size_t k = 0; k < static_cast<size_t>(kWavNumCoeffs); ++k) {
            if (k < keep) {
                dstArr[k].pos = candidates[k].pos;
                dstArr[k].sign = (candidates[k].val >= 0.0) ? int8_t{1} : int8_t{-1};
            } else {
                dstArr[k].pos = kWavEmptyPos;
                dstArr[k].sign = 0;
            }
        }
    }
}

void computeCorFrom128Pixels(const Magick::PixelPacket* pixels, CorVector& outCor) {
    constexpr int W = kCorWidth;
    constexpr int H = kCorHeight;
    std::array<uint8_t, static_cast<size_t>(W * H)> qImg{};

    for (int i = 0; i < W * H; ++i) {
        int r = scaleChannelTo255(pixels[i].red);
        int g = scaleChannelTo255(pixels[i].green);
        int b = scaleChannelTo255(pixels[i].blue);
        qImg[static_cast<size_t>(i)] =
            static_cast<uint8_t>(((r >> 6) << 4) | ((g >> 6) << 2) | (b >> 6));
    }

    std::array<uint64_t, kCorVectorSize> sameCount{};
    std::array<uint64_t, kCorVectorSize> totalCount{};

    for (int y = 0; y < H; ++y) {
        const int rowOff = y * W;
        for (int x = 0; x < W; ++x) {
            const uint8_t color = qImg[static_cast<size_t>(rowOff + x)];
            const size_t baseBin = static_cast<size_t>(color) * kCorNumDistances;

            for (int di = 0; di < kCorNumDistances; ++di) {
                const int d = kCorDistances[static_cast<size_t>(di)];
                uint64_t same = 0;
                uint64_t total = 0;

                const int xMin = std::max(0, x - d);
                const int xMax = std::min(W - 1, x + d);

                // Top horizontal edge of Chebyshev ring
                if (y - d >= 0) {
                    const int topOff = (y - d) * W;
                    for (int nx = xMin; nx <= xMax; ++nx) {
                        ++total;
                        if (qImg[static_cast<size_t>(topOff + nx)] == color) ++same;
                    }
                }
                // Bottom horizontal edge of Chebyshev ring
                if (y + d < H) {
                    const int botOff = (y + d) * W;
                    for (int nx = xMin; nx <= xMax; ++nx) {
                        ++total;
                        if (qImg[static_cast<size_t>(botOff + nx)] == color) ++same;
                    }
                }

                const int yMin = std::max(0, y - d + 1);
                const int yMax = std::min(H - 1, y + d - 1);

                // Left vertical edge (excluding corners already visited)
                if (x - d >= 0) {
                    const int lx = x - d;
                    for (int ny = yMin; ny <= yMax; ++ny) {
                        ++total;
                        if (qImg[static_cast<size_t>(ny * W + lx)] == color) ++same;
                    }
                }
                // Right vertical edge (excluding corners already visited)
                if (x + d < W) {
                    const int rx = x + d;
                    for (int ny = yMin; ny <= yMax; ++ny) {
                        ++total;
                        if (qImg[static_cast<size_t>(ny * W + rx)] == color) ++same;
                    }
                }

                sameCount[baseBin + static_cast<size_t>(di)] += same;
                totalCount[baseBin + static_cast<size_t>(di)] += total;
            }
        }
    }

    for (size_t k = 0; k < kCorVectorSize; ++k) {
        if (totalCount[k] > 0) {
            outCor.gamma[k] = static_cast<float>(
                static_cast<double>(sameCount[k]) / static_cast<double>(totalCount[k]));
        } else {
            outCor.gamma[k] = 0.0f;
        }
    }
}

void packWavRecord(image_id_t imgId, const WavVector& vec, uint8_t* dst) {
    size_t off = 0;
    std::memcpy(dst + off, &imgId, sizeof(imgId));
    off += sizeof(imgId);
    for (int c = 0; c < kWavChannels; ++c) {
        float dcVal = vec.dc[static_cast<size_t>(c)];
        std::memcpy(dst + off, &dcVal, sizeof(dcVal));
        off += sizeof(dcVal);
    }
    for (int c = 0; c < kWavChannels; ++c) {
        for (int k = 0; k < kWavNumCoeffs; ++k) {
            const auto& cf = vec.coeffs[static_cast<size_t>(c)][static_cast<size_t>(k)];
            std::memcpy(dst + off, &cf.pos, sizeof(cf.pos));
            off += sizeof(cf.pos);
            std::memcpy(dst + off, &cf.sign, sizeof(cf.sign));
            off += sizeof(cf.sign);
        }
    }
}

void unpackWavRecord(const uint8_t* src, WavColorSpace cs, image_id_t& outImgId, WavVector& outVec) {
    size_t off = 0;
    std::memcpy(&outImgId, src + off, sizeof(outImgId));
    off += sizeof(outImgId);
    outVec.colorSpace = cs;
    for (int c = 0; c < kWavChannels; ++c) {
        float dcVal = 0.0f;
        std::memcpy(&dcVal, src + off, sizeof(dcVal));
        outVec.dc[static_cast<size_t>(c)] = dcVal;
        off += sizeof(dcVal);
    }
    for (int c = 0; c < kWavChannels; ++c) {
        for (int k = 0; k < kWavNumCoeffs; ++k) {
            auto& cf = outVec.coeffs[static_cast<size_t>(c)][static_cast<size_t>(k)];
            std::memcpy(&cf.pos, src + off, sizeof(cf.pos));
            off += sizeof(cf.pos);
            std::memcpy(&cf.sign, src + off, sizeof(cf.sign));
            off += sizeof(cf.sign);
        }
    }
}

} // namespace

BthMetric parseBthMetric(const std::string& name) {
    std::string lower = TagsAndStopwords::toLowerAscii(name);
    if (lower == "standard") return BthMetric::Standard;
    if (lower == "modified") return BthMetric::Modified;
    return BthMetric::Jaccard;
}

WavColorSpace parseWavColorSpace(const std::string& name) {
    std::string lower = TagsAndStopwords::toLowerAscii(name);
    if (lower == "rgb") return WavColorSpace::Rgb;
    return WavColorSpace::Yiq;
}

VisualFeatureEngine::VisualFeatureEngine(const Config& config) : config_(config) {
    initializeGraphicsLibrary(nullptr);
}

void VisualFeatureEngine::initializeGraphicsLibrary(const char* argv0) {
    std::call_once(gMagickInitFlag, [argv0]() {
        Magick::InitializeMagick(argv0);
    });
}

bool VisualFeatureEngine::probeImageDimensions(const std::string& filePath, ImageMetadata& outMeta) const {
    try {
        Magick::Image img;
        img.ping(filePath);
        outMeta.width = static_cast<int>(img.columns());
        outMeta.height = static_cast<int>(img.rows());
        return outMeta.width > 0 && outMeta.height > 0;
    } catch (const std::exception&) {
        return false;
    }
}

bool VisualFeatureEngine::computeAllFeaturesFromFile(const std::string& filePath,
                                                     BthVector* outBth,
                                                     WavVector* outWav,
                                                     CorVector* outCor,
                                                     ImageMetadata* outMeta,
                                                     WavColorSpace wavCs) const {
    try {
        Magick::Image img;
        // Read first frame (handles animated GIFs cleanly as well as JPEG/PNG/BMP/WebP/TIFF)
        try {
            img.read(filePath + "[0]");
        } catch (const std::exception&) {
            img.read(filePath);
        }

        int origW = static_cast<int>(img.columns());
        int origH = static_cast<int>(img.rows());
        if (origW <= 0 || origH <= 0) {
            return false;
        }
        if (outMeta) {
            outMeta->width = origW;
            outMeta->height = origH;
        }

        // Composite images with alpha channel onto a white background so transparent pixels don't skew colors
        if (img.matte()) {
            Magick::Image bg(img.size(), Magick::Color("white"));
            bg.composite(img, 0, 0, Magick::OverCompositeOp);
            img = bg;
        }

        // 1. BTH on 256x256 (8x8 grid of 32x32 tiles)
        if (outBth) {
            const int targetW = kBthHorizTiles * kBthTileWidth;
            const int targetH = kBthVertTiles * kBthTileHeight;
            Magick::Image img256 = resizeToTrueColor(img, targetW, targetH);
            const Magick::PixelPacket* pixels256 =
                img256.getConstPixels(0, 0, static_cast<unsigned int>(targetW), static_cast<unsigned int>(targetH));
            if (!pixels256) {
                return false;
            }
            computeBthFromPixels(pixels256, targetW, *outBth);
        }

        // 2. WAV & COR share a single 128x128 resize
        if (outWav || outCor) {
            Magick::Image img128 = resizeToTrueColor(img, kWavWidth, kWavHeight);
            const Magick::PixelPacket* pixels128 =
                img128.getConstPixels(0, 0, static_cast<unsigned int>(kWavWidth), static_cast<unsigned int>(kWavHeight));
            if (!pixels128) {
                return false;
            }
            if (outWav) {
                computeWavFrom128Pixels(pixels128, wavCs, *outWav);
            }
            if (outCor) {
                computeCorFrom128Pixels(pixels128, *outCor);
            }
        }

        return true;
    } catch (const std::exception& ex) {
        std::cerr << "[Visual] Failed to process image '" << filePath << "': " << ex.what() << "\n";
        return false;
    }
}

bool VisualFeatureEngine::computeBthFromFile(const std::string& filePath,
                                             BthVector& outVec,
                                             ImageMetadata* outMeta) const {
    return computeAllFeaturesFromFile(filePath, &outVec, nullptr, nullptr, outMeta);
}

bool VisualFeatureEngine::computeWavFromFile(const std::string& filePath,
                                             WavVector& outVec,
                                             ImageMetadata* outMeta,
                                             WavColorSpace wavCs) const {
    return computeAllFeaturesFromFile(filePath, nullptr, &outVec, nullptr, outMeta, wavCs);
}

bool VisualFeatureEngine::computeCorFromFile(const std::string& filePath,
                                             CorVector& outVec,
                                             ImageMetadata* outMeta) const {
    return computeAllFeaturesFromFile(filePath, nullptr, nullptr, &outVec, outMeta);
}

int VisualFeatureEngine::buildFeatureDatabase(Database& db) const {
    auto images = db.getDownloadedImages();
    WavColorSpace wavCs = parseWavColorSpace(config_.visual.wavelet_color_space);

    std::ofstream outBth(config_.visual.features_path, std::ios::binary | std::ios::trunc);
    if (!outBth.is_open()) {
        std::cerr << "[Visual] Cannot open BTH feature file for writing: "
                  << config_.visual.features_path << "\n";
        return 0;
    }
    std::ofstream outWav(config_.visual.wavelet_features_path, std::ios::binary | std::ios::trunc);
    if (!outWav.is_open()) {
        std::cerr << "[Visual] Cannot open WAV feature file for writing: "
                  << config_.visual.wavelet_features_path << "\n";
        return 0;
    }
    std::ofstream outCor(config_.visual.correlogram_features_path, std::ios::binary | std::ios::trunc);
    if (!outCor.is_open()) {
        std::cerr << "[Visual] Cannot open COR feature file for writing: "
                  << config_.visual.correlogram_features_path << "\n";
        return 0;
    }

    uint32_t placeholderCount = 0;
    outBth.write(kBthFileMagic, sizeof(kBthFileMagic));
    outBth.write(reinterpret_cast<const char*>(&placeholderCount), sizeof(placeholderCount));

    uint8_t csByte = static_cast<uint8_t>(wavCs);
    outWav.write(kWavFileMagic, sizeof(kWavFileMagic));
    outWav.write(reinterpret_cast<const char*>(&csByte), sizeof(csByte));
    outWav.write(reinterpret_cast<const char*>(&placeholderCount), sizeof(placeholderCount));

    outCor.write(kCorFileMagic, sizeof(kCorFileMagic));
    outCor.write(reinterpret_cast<const char*>(&placeholderCount), sizeof(placeholderCount));

    uint32_t written = 0;
    int skippedFilter = 0;
    int failedDecode = 0;
    std::array<uint8_t, kWavRecordBytes> wavBuf{};

    auto shouldSkipByFilter = [&](const ImageMetadata& meta) {
        return config_.visual.filter_banners_and_icons &&
               (meta.isBanner(config_.visual.min_aspect_ratio, config_.visual.max_aspect_ratio) ||
                meta.isIcon(config_.visual.min_mass));
    };

    for (const auto& img : images) {
        fs::path imgPath = fs::path(config_.images_dir) / img.name;
        if (!fs::exists(imgPath)) {
            ++failedDecode;
            continue;
        }

        // Fast pre-filter using dimensions already recorded in SQLite to avoid decoding tiny icons/banners
        if (img.width > 0 && img.height > 0 && shouldSkipByFilter(ImageMetadata{img.width, img.height})) {
            ++skippedFilter;
            continue;
        }

        BthVector bthVec;
        WavVector wavVec;
        CorVector corVec;
        ImageMetadata meta;
        if (!computeAllFeaturesFromFile(imgPath.string(), &bthVec, &wavVec, &corVec, &meta, wavCs)) {
            ++failedDecode;
            continue;
        }

        if (shouldSkipByFilter(meta)) {
            ++skippedFilter;
            continue;
        }

        image_id_t imgId = img.img_id;
        outBth.write(reinterpret_cast<const char*>(&imgId), sizeof(imgId));
        outBth.write(reinterpret_cast<const char*>(bthVec.bytes.data()), kBthNumBytes);

        packWavRecord(imgId, wavVec, wavBuf.data());
        outWav.write(reinterpret_cast<const char*>(wavBuf.data()), static_cast<std::streamsize>(kWavRecordBytes));

        outCor.write(reinterpret_cast<const char*>(&imgId), sizeof(imgId));
        outCor.write(reinterpret_cast<const char*>(corVec.gamma.data()),
                     static_cast<std::streamsize>(kCorVectorSize * sizeof(float)));
        ++written;
    }

    // Backfill total count in headers
    outBth.seekp(static_cast<std::streamoff>(sizeof(kBthFileMagic)), std::ios::beg);
    outBth.write(reinterpret_cast<const char*>(&written), sizeof(written));
    outBth.close();

    outWav.seekp(static_cast<std::streamoff>(sizeof(kWavFileMagic) + sizeof(csByte)), std::ios::beg);
    outWav.write(reinterpret_cast<const char*>(&written), sizeof(written));
    outWav.close();

    outCor.seekp(static_cast<std::streamoff>(sizeof(kCorFileMagic)), std::ios::beg);
    outCor.write(reinterpret_cast<const char*>(&written), sizeof(written));
    outCor.close();

    std::cout << "[Visual] Built visual feature indices (BTH, WAV/" << config_.visual.wavelet_color_space
              << ", COR) for " << written << " images"
              << " (skipped banners/icons: " << skippedFilter
              << ", decode failures: " << failedDecode << ")\n"
              << "         BTH -> " << config_.visual.features_path << "\n"
              << "         WAV -> " << config_.visual.wavelet_features_path << "\n"
              << "         COR -> " << config_.visual.correlogram_features_path << "\n";
    return static_cast<int>(written);
}

std::map<image_id_t, BthVector> VisualFeatureEngine::loadFeatureDatabase() const {
    std::map<image_id_t, BthVector> dbMap;
    std::ifstream in(config_.visual.features_path, std::ios::binary);
    if (!in.is_open()) {
        std::cerr << "[Visual] Cannot open BTH feature database: "
                  << config_.visual.features_path << "\n";
        return dbMap;
    }

    char magic[8] = {0};
    in.read(magic, sizeof(magic));
    if (!in || std::memcmp(magic, kBthFileMagic, sizeof(kBthFileMagic)) != 0) {
        std::cerr << "[Visual] Invalid BTH feature file header: "
                  << config_.visual.features_path << "\n";
        return dbMap;
    }

    uint32_t count = 0;
    in.read(reinterpret_cast<char*>(&count), sizeof(count));
    if (!in) return dbMap;

    constexpr size_t recBytes = sizeof(image_id_t) + kBthNumBytes;
    std::vector<uint8_t> raw(static_cast<size_t>(count) * recBytes);
    in.read(reinterpret_cast<char*>(raw.data()), static_cast<std::streamsize>(raw.size()));
    size_t readRecords = static_cast<size_t>(in.gcount()) / recBytes;

    for (size_t i = 0; i < readRecords; ++i) {
        const uint8_t* ptr = raw.data() + i * recBytes;
        image_id_t imgId = kInvalidImageId;
        BthVector vec;
        std::memcpy(&imgId, ptr, sizeof(imgId));
        std::memcpy(vec.bytes.data(), ptr + sizeof(imgId), kBthNumBytes);
        dbMap[imgId] = vec;
    }
    return dbMap;
}

std::map<image_id_t, WavVector> VisualFeatureEngine::loadWavFeatureDatabase(WavColorSpace* outCs) const {
    std::map<image_id_t, WavVector> dbMap;
    std::ifstream in(config_.visual.wavelet_features_path, std::ios::binary);
    if (!in.is_open()) {
        return dbMap;
    }

    char magic[8] = {0};
    in.read(magic, sizeof(magic));
    if (!in || std::memcmp(magic, kWavFileMagic, sizeof(kWavFileMagic)) != 0) {
        std::cerr << "[Visual] Invalid WAV feature file header: "
                  << config_.visual.wavelet_features_path << "\n";
        return dbMap;
    }

    uint8_t csByte = 0;
    uint32_t count = 0;
    in.read(reinterpret_cast<char*>(&csByte), sizeof(csByte));
    in.read(reinterpret_cast<char*>(&count), sizeof(count));
    if (!in) return dbMap;

    WavColorSpace cs = (csByte == static_cast<uint8_t>(WavColorSpace::Rgb))
                           ? WavColorSpace::Rgb
                           : WavColorSpace::Yiq;
    if (outCs) *outCs = cs;

    std::vector<uint8_t> raw(static_cast<size_t>(count) * kWavRecordBytes);
    in.read(reinterpret_cast<char*>(raw.data()), static_cast<std::streamsize>(raw.size()));
    size_t readRecords = static_cast<size_t>(in.gcount()) / kWavRecordBytes;

    for (size_t i = 0; i < readRecords; ++i) {
        image_id_t imgId = kInvalidImageId;
        WavVector vec;
        unpackWavRecord(raw.data() + i * kWavRecordBytes, cs, imgId, vec);
        dbMap[imgId] = vec;
    }
    return dbMap;
}

std::map<image_id_t, CorVector> VisualFeatureEngine::loadCorFeatureDatabase() const {
    std::map<image_id_t, CorVector> dbMap;
    std::ifstream in(config_.visual.correlogram_features_path, std::ios::binary);
    if (!in.is_open()) {
        return dbMap;
    }

    char magic[8] = {0};
    in.read(magic, sizeof(magic));
    if (!in || std::memcmp(magic, kCorFileMagic, sizeof(kCorFileMagic)) != 0) {
        std::cerr << "[Visual] Invalid COR feature file header: "
                  << config_.visual.correlogram_features_path << "\n";
        return dbMap;
    }

    uint32_t count = 0;
    in.read(reinterpret_cast<char*>(&count), sizeof(count));
    if (!in) return dbMap;

    constexpr size_t recBytes = sizeof(image_id_t) + kCorVectorSize * sizeof(float);
    std::vector<uint8_t> raw(static_cast<size_t>(count) * recBytes);
    in.read(reinterpret_cast<char*>(raw.data()), static_cast<std::streamsize>(raw.size()));
    size_t readRecords = static_cast<size_t>(in.gcount()) / recBytes;

    for (size_t i = 0; i < readRecords; ++i) {
        const uint8_t* ptr = raw.data() + i * recBytes;
        image_id_t imgId = kInvalidImageId;
        CorVector vec;
        std::memcpy(&imgId, ptr, sizeof(imgId));
        std::memcpy(vec.gamma.data(), ptr + sizeof(imgId), kCorVectorSize * sizeof(float));
        dbMap[imgId] = vec;
    }
    return dbMap;
}

int VisualFeatureEngine::hammingDistance(const BthVector& a, const BthVector& b) {
    int dist = 0;
    for (size_t i = 0; i < kBthNumBytes; ++i) {
        unsigned int diff = static_cast<unsigned int>(a.bytes[i] ^ b.bytes[i]);
        dist += __builtin_popcount(diff);
    }
    return dist;
}

score_t VisualFeatureEngine::jaccardSimilarity(const BthVector& a, const BthVector& b) {
    int inter = 0;
    int uni = 0;
    for (size_t i = 0; i < kBthNumBytes; ++i) {
        unsigned int ba = a.bytes[i];
        unsigned int bb = b.bytes[i];
        inter += __builtin_popcount(ba & bb);
        uni += __builtin_popcount(ba | bb);
    }
    if (uni == 0) return 1.0;
    return static_cast<score_t>(inter) / static_cast<score_t>(uni);
}

score_t VisualFeatureEngine::bthSimilarity(const BthVector& a,
                                           const BthVector& b,
                                           BthMetric metric,
                                           int* outHamming) {
    int dist = 0;
    int inter = 0;
    int uni = 0;
    int allBits = 0;

    for (size_t i = 0; i < kBthNumBytes; ++i) {
        unsigned int ba = a.bytes[i];
        unsigned int bb = b.bytes[i];
        dist += __builtin_popcount(ba ^ bb);
        if (metric == BthMetric::Jaccard) {
            inter += __builtin_popcount(ba & bb);
            uni += __builtin_popcount(ba | bb);
        } else if (metric == BthMetric::Modified) {
            allBits += __builtin_popcount(ba) + __builtin_popcount(bb);
        }
    }
    if (outHamming) *outHamming = dist;

    switch (metric) {
        case BthMetric::Standard:
            return 1.0 / (1.0 + static_cast<double>(dist));
        case BthMetric::Modified:
            if (allBits == 0) return 1.0;
            return 1.0 / (1.0 + kBthModifiedScale * static_cast<double>(dist) / static_cast<double>(allBits));
        case BthMetric::Jaccard:
        default:
            if (uni == 0) return 1.0;
            return static_cast<score_t>(inter) / static_cast<score_t>(uni);
    }
}

score_t VisualFeatureEngine::wavSimilarity(const WavVector& a, const WavVector& b) {
    // Channel weights: emphasize luminance (Y) in YIQ, uniform in RGB
    const std::array<double, kWavChannels> chWeights =
        (a.colorSpace == WavColorSpace::Yiq)
            ? std::array<double, kWavChannels>{0.50, 0.25, 0.25}
            : std::array<double, kWavChannels>{1.0 / 3.0, 1.0 / 3.0, 1.0 / 3.0};

    score_t totalSim = 0.0;

    for (size_t c = 0; c < kWavChannels; ++c) {
        double dcDiff = std::fabs(static_cast<double>(a.dc[c]) - static_cast<double>(b.dc[c]));
        double dcSim = 1.0 / (1.0 + kWavDcDecay * dcDiff);

        const auto& ca = a.coeffs[c];
        const auto& cb = b.coeffs[c];

        size_t activeA = 0;
        while (activeA < kWavNumCoeffs && ca[activeA].pos != kWavEmptyPos) {
            ++activeA;
        }
        size_t activeB = 0;
        while (activeB < kWavNumCoeffs && cb[activeB].pos != kWavEmptyPos) {
            ++activeB;
        }

        double chSim = 0.0;
        if (activeA == 0 && activeB == 0) {
            // Both channels are spatially flat: rely purely on DC average match
            chSim = dcSim;
        } else {
            size_t i = 0;
            size_t j = 0;
            int sameSign = 0;
            int oppSign = 0;
            while (i < activeA && j < activeB) {
                uint16_t pa = ca[i].pos;
                uint16_t pb = cb[j].pos;
                if (pa == pb) {
                    if (ca[i].sign == cb[j].sign) {
                        ++sameSign;
                    } else {
                        ++oppSign;
                    }
                    ++i;
                    ++j;
                } else if (pa < pb) {
                    ++i;
                } else {
                    ++j;
                }
            }

            double denom = static_cast<double>(activeA + activeB);
            double coeffSim = std::max(0.0, (2.0 * static_cast<double>(sameSign) - static_cast<double>(oppSign)) / denom);
            chSim = kWavDcWeight * dcSim + kWavCoeffWeight * coeffSim;
        }

        totalSim += chWeights[c] * chSim;
    }

    return std::clamp(totalSim, 0.0, 1.0);
}

score_t VisualFeatureEngine::corSimilarity(const CorVector& a, const CorVector& b) {
    double diffSum = 0.0;
    double totalSum = 0.0;
    for (size_t k = 0; k < kCorVectorSize; ++k) {
        double va = static_cast<double>(a.gamma[k]);
        double vb = static_cast<double>(b.gamma[k]);
        diffSum += std::fabs(va - vb);
        totalSum += va + vb;
    }
    if (totalSum <= 1e-12) return 1.0;
    return std::clamp(1.0 - (diffSum / totalSum), 0.0, 1.0);
}

std::map<image_id_t, VisualMatch> VisualFeatureEngine::queryByImage(const std::string& queryImagePath,
                                                                    const VisualQueryOptions& opts) const {
    std::map<image_id_t, VisualMatch> results;

    std::map<image_id_t, BthVector> bthDb;
    std::map<image_id_t, WavVector> wavDb;
    std::map<image_id_t, CorVector> corDb;
    WavColorSpace wavCs = parseWavColorSpace(config_.visual.wavelet_color_space);

    if (opts.useBth) {
        bthDb = loadFeatureDatabase();
    }
    if (opts.useWav) {
        wavDb = loadWavFeatureDatabase(&wavCs);
    }
    if (opts.useCor) {
        corDb = loadCorFeatureDatabase();
    }

    bool needBth = !bthDb.empty();
    bool needWav = !wavDb.empty();
    bool needCor = !corDb.empty();
    if (!needBth && !needWav && !needCor) {
        return results;
    }

    BthVector qBth;
    WavVector qWav;
    CorVector qCor;
    if (!computeAllFeaturesFromFile(queryImagePath,
                                    needBth ? &qBth : nullptr,
                                    needWav ? &qWav : nullptr,
                                    needCor ? &qCor : nullptr,
                                    nullptr,
                                    wavCs)) {
        std::cerr << "[Visual] Failed to compute visual features for query image: "
                  << queryImagePath << "\n";
        return results;
    }

    for (const auto& [imgId, dbVec] : bthDb) {
        int dist = kBthNumBits;
        score_t sim = bthSimilarity(qBth, dbVec, opts.bthMetric, &dist);
        auto& m = results[imgId];
        m.img_id = imgId;
        m.hamming_distance = dist;
        m.bth_similarity = sim;
        m.has_bth = true;
        m.similarity = sim;
    }

    for (const auto& [imgId, dbVec] : wavDb) {
        score_t sim = wavSimilarity(qWav, dbVec);
        auto& m = results[imgId];
        m.img_id = imgId;
        m.wav_similarity = sim;
        m.has_wav = true;
        if (!m.has_bth) m.similarity = sim;
    }

    for (const auto& [imgId, dbVec] : corDb) {
        score_t sim = corSimilarity(qCor, dbVec);
        auto& m = results[imgId];
        m.img_id = imgId;
        m.cor_similarity = sim;
        m.has_cor = true;
        if (!m.has_bth && !m.has_wav) m.similarity = sim;
    }

    return results;
}

} // namespace wii
