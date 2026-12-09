#pragma once

#include "Config.h"
#include "Database.h"
#include "PorterStemmer.h"
#include "Types.h"

#include <map>
#include <string>
#include <vector>

namespace wii {

struct ImageTextMatch {
    score_t score = 0.0;                // specificity-weighted doc score + per-image alt/URL match bonus
    score_t docScore = 0.0;             // raw similarity score of bestDocId
    doc_id_t bestDocId = kInvalidDocId; // document ID that produced docScore
    int imageDocFreq = 1;               // number of documents referencing this image
    score_t metaBonus = 0.0;            // bonus from matching query terms in image alt_text / URL path
};

// Handles text tokenization, stopword filtering, Porter stemming,
// TF-IDF term-document matrix generation, VSM querying, and LSI (SDD & SVD).
class LsiEngine {
public:
    explicit LsiEngine(const Config& config);

    // Text processing utilities (ported from TermDocMtx)
    std::string filterWord(const std::string& word);
    void buildWordVector(std::map<std::string, term_weight_t>& words,
                         const std::string& word,
                         term_weight_t weight);
    void sliceQuery(std::map<std::string, term_weight_t>& words, const std::string& query);

    // Persists a document's extracted word weights into SQLite (word + countword tables)
    void saveDocumentVector(Database& db, doc_id_t docId, const std::map<std::string, term_weight_t>& words);

    // Builds TF-IDF matrix in SQLite (term_doc_mtx, lsi_term_map, lsi_doc_map) and writes MatrixMarket file.
    // Returns true if non-empty matrix was written.
    bool extractTermDocMatrix(Database& db);

    // Decomposes the MatrixMarket file into LSI representation (SDD or SVD based on config.lsi.method).
    bool buildLsiRepresentation(Database& db);

    // Loads the LSI representation file from config.lsi.representation_path (auto-detects SDD or SVD).
    bool loadLsiRepresentation();

    // Executes a textual query returning doc_id -> similarity score (in [0, 1] or cosine range).
    std::map<doc_id_t, score_t> queryDocumentsLsi(Database& db, const std::string& queryText);
    std::map<doc_id_t, score_t> queryDocumentsVsm(Database& db, const std::string& queryText);

    // Maps document scores to image scores with image-IDF specificity weighting and per-image alt/URL matching.
    std::map<image_id_t, ImageTextMatch> mapDocScoresToImages(Database& db,
                                                              const std::map<doc_id_t, score_t>& docScores,
                                                              const std::string& queryText = "");

    int numTerms() const { return numTerms_; }
    int numDocs() const { return numDocs_; }
    int numConcepts() const { return numConcepts_; }
    const std::string& loadedFormat() const { return loadedFormat_; }

    // Read-only accessors for inspection & visualization
    const std::vector<double>& matrixX() const { return X_; }
    const std::vector<double>& matrixA() const { return A_; }
    const std::vector<double>& diagD() const { return D_; }

private:
    Config config_;
    PorterStemmer stemmer_;

    // Loaded LSI representation (unified for SDD and SVD)
    std::string loadedFormat_; // "sdd" or "svd"
    int numTerms_ = 0;
    int numDocs_ = 0;
    int numConcepts_ = 0;

    // Term-concept matrix X (numTerms x numConcepts) - float for both SDD (-1/0/1) and SVD (U_k)
    std::vector<double> X_;
    // Normalized document-concept matrix A (numDocs x numConcepts): rows are L2-normalized (D * Y^T or S * V^T)
    std::vector<double> A_;
    // Diagonal singular/SDD values D (numConcepts)
    std::vector<double> D_;

    bool buildSddFromMatrixFile(const std::string& matrixPath, const std::string& outPath);
    bool buildSvdFromMatrixFile(const std::string& matrixPath, const std::string& outPath);

    bool loadMatrixFile(const std::string& path, const std::string& format, bool integerEntries);
    score_t computeImageMetadataBonus(const ImageRecord& imgRec,
                                      const std::map<std::string, term_weight_t>& queryWordCounts,
                                      double specificity);
};

} // namespace wii
