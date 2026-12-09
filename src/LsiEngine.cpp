#include "LsiEngine.h"
#include "HtmlParser.h"
#include "Tags.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <random>
#include <set>
#include <sstream>
#include <stdexcept>

#include <Eigen/Dense>
#include <Eigen/Sparse>
#include "sdd.h"

namespace wii {

namespace {

constexpr size_t kMinWordChars = 3;
constexpr size_t kMaxWordChars = 200;
constexpr long long kDenseSvdElementLimit = 2000000LL;
constexpr double kMinDocScoreForImageMap = 1e-6;
constexpr double kAltMatchWeight = 0.20;
constexpr double kFilenameMatchWeight = 0.12;
constexpr double kDirMatchWeight = 0.05;

inline double& matrixAt(std::vector<double>& mat, int row, int col, int numCols) {
    return mat[static_cast<size_t>(row) * static_cast<size_t>(numCols) + static_cast<size_t>(col)];
}

inline double matrixAt(const std::vector<double>& mat, int row, int col, int numCols) {
    return mat[static_cast<size_t>(row) * static_cast<size_t>(numCols) + static_cast<size_t>(col)];
}

} // namespace

LsiEngine::LsiEngine(const Config& config) : config_(config) {}

std::string LsiEngine::filterWord(const std::string& word) {
    std::string lower = TagsAndStopwords::toLowerUtf8(word);
    size_t charLen = TagsAndStopwords::utf8CharCount(lower);
    if (charLen < kMinWordChars || charLen > kMaxWordChars) {
        return "";
    }

    if (config_.crawler.use_english_stopwords && TagsAndStopwords::isEnglishStopword(lower)) {
        return "";
    }
    if (config_.crawler.use_polish_stopwords && TagsAndStopwords::isPolishStopword(lower)) {
        return "";
    }

    // Apply English Porter Stemmer only to pure-ASCII words so non-ASCII words (e.g. Polish) remain intact
    if (TagsAndStopwords::isPureAscii(lower)) {
        return stemmer_.stemWord(lower);
    }
    return lower;
}

void LsiEngine::buildWordVector(std::map<std::string, term_weight_t>& words,
                                const std::string& word,
                                term_weight_t weight) {
    if (weight <= 0) return;
    std::string filtered = filterWord(word);
    if (!filtered.empty()) {
        words[filtered] += weight;
    }
}

void LsiEngine::sliceQuery(std::map<std::string, term_weight_t>& words, const std::string& query) {
    auto tokens = TagsAndStopwords::extractUtf8Words(query);
    for (const auto& token : tokens) {
        buildWordVector(words, token, 1);
    }
}

void LsiEngine::saveDocumentVector(Database& db,
                                   doc_id_t docId,
                                   const std::map<std::string, term_weight_t>& words) {
    db.beginTransaction();
    try {
        // Replace any previous counts for this docId so re-crawls stay exact
        db.deleteDocumentCounts(docId);
        for (const auto& [term, weight] : words) {
            if (weight > config_.crawler.word_weight_threshold) {
                word_id_t wordId = db.getOrCreateWord(term);
                db.addCountWord(wordId, docId, weight);
            }
        }
        db.commit();
    } catch (...) {
        db.rollback();
        throw;
    }
}

bool LsiEngine::extractTermDocMatrix(Database& db) {
    auto rows = db.getAllTermCountsOrderedByDoc();
    if (rows.empty()) {
        std::cerr << "[LSI] No indexed term counts in database; cannot build term-document matrix.\n";
        return false;
    }

    // Build contiguous 1-based mappings for all terms and documents present in countword
    std::map<word_id_t, matrix_row_t> wordIdToRow;
    std::map<doc_id_t, matrix_col_t> docIdToCol;
    for (const auto& r : rows) {
        if (wordIdToRow.find(r.word_id) == wordIdToRow.end()) {
            matrix_row_t nextRow = static_cast<matrix_row_t>(wordIdToRow.size()) + 1;
            wordIdToRow[r.word_id] = nextRow;
        }
        if (docIdToCol.find(r.doc_id) == docIdToCol.end()) {
            matrix_col_t nextCol = static_cast<matrix_col_t>(docIdToCol.size()) + 1;
            docIdToCol[r.doc_id] = nextCol;
        }
    }

    int termCount = static_cast<int>(wordIdToRow.size());
    int docCount = static_cast<int>(docIdToCol.size());

    std::ofstream outFile(config_.lsi.matrix_path);
    if (!outFile.is_open()) {
        std::cerr << "[LSI] Cannot open matrix output file: " << config_.lsi.matrix_path << "\n";
        return false;
    }

    outFile << "%%MatrixMarket matrix coordinate real general\n";
    outFile << termCount << " " << docCount << " " << rows.size() << "\n";
    outFile << std::fixed << std::setprecision(10);

    db.beginTransaction();
    try {
        db.syncWordDocumentFrequencies();
        db.clearVsmAndLsiMaps();
        for (const auto& [wordId, mtxRow] : wordIdToRow) {
            db.insertLsiTermMap(mtxRow, wordId);
        }
        for (const auto& [docId, mtxCol] : docIdToCol) {
            db.insertLsiDocMap(mtxCol, docId);
        }

        // Group entries by doc_id (rows are already ordered by doc_id, word_id)
        size_t idx = 0;
        while (idx < rows.size()) {
            doc_id_t currentDocId = rows[idx].doc_id;
            matrix_col_t mtxCol = docIdToCol[currentDocId];

            std::vector<std::pair<word_id_t, double>> docWeights;
            double sumSq = 0.0;

            while (idx < rows.size() && rows[idx].doc_id == currentDocId) {
                const auto& r = rows[idx];
                double df = std::max(1, r.doc_freq);
                // Smooth TF-IDF so terms appearing in all docs still retain positive weight on small corpora
                double idf = std::log10(static_cast<double>(docCount) / df) + 1.0;
                double w = static_cast<double>(r.count_word) * idf;
                docWeights.emplace_back(r.word_id, w);
                sumSq += w * w;
                ++idx;
            }

            double norm = std::sqrt(sumSq);
            for (const auto& [wordId, rawWeight] : docWeights) {
                double normWeight = (norm > 0.0) ? (rawWeight / norm) : 0.0;
                db.insertVsmEntry(wordId, currentDocId, normWeight);
                outFile << wordIdToRow[wordId] << " " << mtxCol << " " << normWeight << "\n";
            }
        }

        db.commit();
    } catch (...) {
        db.rollback();
        throw;
    }

    outFile.close();
    std::cout << "[LSI] Extracted TF-IDF matrix (" << termCount << " terms x "
              << docCount << " docs, " << rows.size() << " nnz) -> "
              << config_.lsi.matrix_path << "\n";
    return true;
}

bool LsiEngine::buildSddFromMatrixFile(const std::string& matrixPath, const std::string& outPath) {
    matrix* M = read_matrix(matrixPath.c_str(), 0);
    if (!M) {
        std::cerr << "[LSI] SDDPACK failed to read matrix file: " << matrixPath << "\n";
        return false;
    }

    int k = std::max(1, config_.lsi.concepts);
    // Avoid degenerate k larger than m*n
    int maxReasonableK = std::max(1, std::min(k, std::max(M->m, M->n) * 2));
    k = std::min(k, maxReasonableK);

    sdd* S = compute_sdd(M, nullptr, 0, k,
                         config_.lsi.sdd_accuracy,
                         config_.lsi.sdd_max_inner_its,
                         config_.lsi.sdd_tolerance,
                         config_.lsi.sdd_yinit);
    if (!S) {
        free_matrix(M);
        std::cerr << "[LSI] SDD decomposition failed.\n";
        return false;
    }

    write_sdd(S, outPath.c_str(), 0, "Web Image Indexer SDD");
    int actualK = S->k;
    int m = S->m;
    int n = S->n;
    free_sdd(S);
    free_matrix(M);

    std::cout << "[LSI] Built SDD representation (k=" << actualK << ", "
              << m << " terms x " << n << " docs) -> " << outPath << "\n";
    return true;
}

bool LsiEngine::buildSvdFromMatrixFile(const std::string& matrixPath, const std::string& outPath) {
    std::ifstream in(matrixPath);
    if (!in.is_open()) {
        std::cerr << "[LSI] Cannot open matrix file for SVD: " << matrixPath << "\n";
        return false;
    }

    std::string line;
    while (std::getline(in, line)) {
        if (!line.empty() && line[0] != '%') break;
    }
    int m = 0, n = 0, nnz = 0;
    {
        std::istringstream iss(line);
        if (!(iss >> m >> n >> nnz) || m <= 0 || n <= 0) {
            std::cerr << "[LSI] Invalid MatrixMarket header in " << matrixPath << "\n";
            return false;
        }
    }

    const int maxRank = std::min(m, n);
    const int k = std::max(1, std::min(config_.lsi.concepts, maxRank));

    Eigen::VectorXd S;
    Eigen::MatrixXd U;
    Eigen::MatrixXd V;

    const long long denseElements = static_cast<long long>(m) * static_cast<long long>(n);
    if (denseElements <= kDenseSvdElementLimit || k >= maxRank - 2) {
        // Exact thin BDCSVD for small/medium matrices
        Eigen::MatrixXd M = Eigen::MatrixXd::Zero(m, n);
        for (int idx = 0; idx < nnz; ++idx) {
            matrix_row_t r = 0;
            matrix_col_t c = 0;
            double val = 0.0;
            if (!(in >> r >> c >> val)) break;
            if (r >= 1 && r <= m && c >= 1 && c <= n) {
                M(r - 1, c - 1) = val;
            }
        }
        in.close();

        Eigen::BDCSVD<Eigen::MatrixXd> svd(M, Eigen::ComputeThinU | Eigen::ComputeThinV);
        S = svd.singularValues().head(k);
        U = svd.matrixU().leftCols(k);
        V = svd.matrixV().leftCols(k);
    } else {
        // Memory-efficient Sparse Randomized SVD (Halko-Martinsson-Tropp) for large matrices
        std::vector<Eigen::Triplet<double>> triplets;
        triplets.reserve(static_cast<size_t>(nnz));
        for (int idx = 0; idx < nnz; ++idx) {
            matrix_row_t r = 0;
            matrix_col_t c = 0;
            double val = 0.0;
            if (!(in >> r >> c >> val)) break;
            if (r >= 1 && r <= m && c >= 1 && c <= n && val != 0.0) {
                triplets.emplace_back(r - 1, c - 1, val);
            }
        }
        in.close();

        Eigen::SparseMatrix<double> M(m, n);
        M.setFromTriplets(triplets.begin(), triplets.end());

        int oversample = std::min(10, maxRank - k);
        int ell = k + oversample;

        std::mt19937 rng(42);
        std::normal_distribution<double> normal(0.0, 1.0);
        Eigen::MatrixXd Omega(n, ell);
        for (int r = 0; r < n; ++r) {
            for (int c = 0; c < ell; ++c) {
                Omega(r, c) = normal(rng);
            }
        }

        // Power iterations for accurate singular spectrum on slowly decaying TF-IDF matrices
        Eigen::MatrixXd Y = M * Omega;
        Eigen::HouseholderQR<Eigen::MatrixXd> qr(Y);
        Eigen::MatrixXd Q = qr.householderQ() * Eigen::MatrixXd::Identity(m, ell);
        for (int p = 0; p < 2; ++p) {
            Eigen::MatrixXd Z = M.transpose() * Q;
            Eigen::HouseholderQR<Eigen::MatrixXd> qrZ(Z);
            Eigen::MatrixXd Qz = qrZ.householderQ() * Eigen::MatrixXd::Identity(n, ell);
            Y = M * Qz;
            Eigen::HouseholderQR<Eigen::MatrixXd> qrY(Y);
            Q = qrY.householderQ() * Eigen::MatrixXd::Identity(m, ell);
        }

        Eigen::MatrixXd B = Q.transpose() * M; // (ell x n)
        Eigen::BDCSVD<Eigen::MatrixXd> svdB(B, Eigen::ComputeThinU | Eigen::ComputeThinV);
        S = svdB.singularValues().head(k);
        U = (Q * svdB.matrixU()).leftCols(k);
        V = svdB.matrixV().leftCols(k);
    }

    std::ofstream out(outPath);
    if (!out.is_open()) {
        std::cerr << "[LSI] Cannot write SVD file: " << outPath << "\n";
        return false;
    }

    out << "%% Singular Value Decomposition (SVD)\n";
    out << "%% Web Image Indexer Truncated SVD\n";
    out << k << " " << m << " " << n << "\n";
    out << std::setprecision(12);

    // Singular values D (k)
    for (int i = 0; i < k; ++i) {
        out << S(i) << (i + 1 == k ? "\n" : " ");
    }
    // U columns: k blocks of m values (matching SDD column-major layout)
    for (int c = 0; c < k; ++c) {
        for (int r = 0; r < m; ++r) {
            out << U(r, c) << (r + 1 == m ? "\n" : " ");
        }
    }
    // V columns: k blocks of n values
    for (int c = 0; c < k; ++c) {
        for (int r = 0; r < n; ++r) {
            out << V(r, c) << (r + 1 == n ? "\n" : " ");
        }
    }
    out.close();

    std::cout << "[LSI] Built SVD representation (k=" << k << ", "
              << m << " terms x " << n << " docs) -> " << outPath << "\n";
    return true;
}

bool LsiEngine::buildLsiRepresentation(Database& db) {
    if (!extractTermDocMatrix(db)) {
        return false;
    }
    std::string method = TagsAndStopwords::toLowerAscii(config_.lsi.method);
    if (method == "svd") {
        return buildSvdFromMatrixFile(config_.lsi.matrix_path, config_.lsi.representation_path);
    } else if (method == "sdd") {
        return buildSddFromMatrixFile(config_.lsi.matrix_path, config_.lsi.representation_path);
    } else {
        std::cerr << "[LSI] Unknown lsi.method '" << config_.lsi.method << "' (expected 'sdd' or 'svd').\n";
        return false;
    }
}

bool LsiEngine::loadMatrixFile(const std::string& path,
                               const std::string& format,
                               bool integerEntries) {
    std::ifstream in(path);
    if (!in.is_open()) {
        std::cerr << "[LSI] Cannot open " << format << " file: " << path << "\n";
        return false;
    }

    std::string line;
    while (std::getline(in, line)) {
        if (!line.empty() && line[0] != '%') break;
    }

    int k = 0, m = 0, n = 0;
    {
        std::istringstream iss(line);
        if (!(iss >> k >> m >> n) || k <= 0 || m <= 0 || n <= 0) {
            std::cerr << "[LSI] Invalid " << format << " header in " << path << "\n";
            return false;
        }
    }

    // Load into local buffers first so a truncated/corrupt file never leaves partial member state
    std::vector<double> tmpD(static_cast<size_t>(k), 0.0);
    std::vector<double> tmpX(static_cast<size_t>(m) * static_cast<size_t>(k), 0.0);
    std::vector<double> tmpRight(static_cast<size_t>(n) * static_cast<size_t>(k), 0.0);
    std::vector<double> tmpA(static_cast<size_t>(n) * static_cast<size_t>(k), 0.0);

    for (int i = 0; i < k; ++i) {
        if (!(in >> tmpD[static_cast<size_t>(i)])) {
            std::cerr << "[LSI] Truncated D vector in " << path << "\n";
            return false;
        }
    }

    auto readEntry = [&](double& outVal) -> bool {
        if (integerEntries) {
            int iv = 0;
            if (!(in >> iv)) return false;
            outVal = static_cast<double>(iv);
            return true;
        }
        return static_cast<bool>(in >> outVal);
    };

    for (int c = 0; c < k; ++c) {
        for (int r = 0; r < m; ++r) {
            double val = 0.0;
            if (!readEntry(val)) {
                std::cerr << "[LSI] Truncated left factor matrix in " << path << "\n";
                return false;
            }
            matrixAt(tmpX, r, c, k) = val;
        }
    }

    for (int c = 0; c < k; ++c) {
        for (int d = 0; d < n; ++d) {
            double val = 0.0;
            if (!readEntry(val)) {
                std::cerr << "[LSI] Truncated right factor matrix in " << path << "\n";
                return false;
            }
            matrixAt(tmpRight, d, c, k) = val;
        }
    }

    // Build A = Right * diag(D) per document row and L2-normalize each row
    for (int d = 0; d < n; ++d) {
        double sqrSum = 0.0;
        for (int c = 0; c < k; ++c) {
            double v = matrixAt(tmpRight, d, c, k) * tmpD[static_cast<size_t>(c)];
            matrixAt(tmpA, d, c, k) = v;
            sqrSum += v * v;
        }
        double norm = std::sqrt(sqrSum);
        if (norm > 0.0) {
            for (int c = 0; c < k; ++c) {
                matrixAt(tmpA, d, c, k) /= norm;
            }
        }
    }

    // Commit loaded state atomically
    numConcepts_ = k;
    numTerms_ = m;
    numDocs_ = n;
    D_ = std::move(tmpD);
    X_ = std::move(tmpX);
    A_ = std::move(tmpA);
    loadedFormat_ = format;
    return true;
}

bool LsiEngine::loadLsiRepresentation() {
    const std::string& path = config_.lsi.representation_path;
    std::ifstream in(path);
    if (!in.is_open()) {
        std::cerr << "[LSI] Cannot open LSI representation file: " << path << "\n";
        return false;
    }
    std::string firstLine;
    std::getline(in, firstLine);
    in.close();

    if (firstLine.find("Singular Value Decomposition") != std::string::npos) {
        return loadMatrixFile(path, "svd", false);
    }
    if (firstLine.find("Semidiscrete Decomposition") != std::string::npos) {
        return loadMatrixFile(path, "sdd", true);
    }

    if (TagsAndStopwords::toLowerAscii(config_.lsi.method) == "svd") {
        return loadMatrixFile(path, "svd", false);
    }
    return loadMatrixFile(path, "sdd", true);
}

std::map<doc_id_t, score_t> LsiEngine::queryDocumentsLsi(Database& db, const std::string& queryText) {
    std::map<doc_id_t, score_t> docScores;
    if (numConcepts_ == 0 || numTerms_ == 0 || numDocs_ == 0) {
        if (!loadLsiRepresentation()) {
            return docScores;
        }
    }

    int dbTermCnt = db.getLsiTermCount();
    int dbDocCnt = db.getLsiDocCount();
    if ((dbTermCnt > 0 && dbTermCnt != numTerms_) || (dbDocCnt > 0 && dbDocCnt != numDocs_)) {
        std::cerr << "[LSI] Warning: LSI file dimensions (" << numTerms_ << "x" << numDocs_
                  << ") differ from SQLite maps (" << dbTermCnt << "x" << dbDocCnt
                  << "). Re-run 'index' mode to synchronize.\n";
    }

    std::map<std::string, term_weight_t> queryWords;
    sliceQuery(queryWords, queryText);
    if (queryWords.empty()) {
        return docScores;
    }

    std::vector<std::string> termList;
    termList.reserve(queryWords.size());
    for (const auto& [term, _] : queryWords) {
        termList.push_back(term);
    }

    auto matchedWords = db.lookupWordsWithLsiRow(termList);
    if (matchedWords.empty()) {
        return docScores;
    }

    // Build sparse query vector in term space using smooth TF-IDF
    std::vector<double> qTerm(static_cast<size_t>(numTerms_), 0.0);
    for (const auto& wi : matchedWords) {
        int rowIdx = wi.mtx_row - 1;
        if (rowIdx < 0 || rowIdx >= numTerms_) continue;
        double tf = static_cast<double>(queryWords[wi.term]);
        double df = std::max(1, wi.doc_freq);
        double idf = std::log10(static_cast<double>(numDocs_) / df) + 1.0;
        qTerm[static_cast<size_t>(rowIdx)] = tf * idf;
    }

    // Project query into concept space: qConcept = X^T * qTerm
    std::vector<double> qConcept(static_cast<size_t>(numConcepts_), 0.0);
    for (int t = 0; t < numTerms_; ++t) {
        double qt = qTerm[static_cast<size_t>(t)];
        if (qt == 0.0) continue;
        for (int c = 0; c < numConcepts_; ++c) {
            qConcept[static_cast<size_t>(c)] += qt * matrixAt(X_, t, c, numConcepts_);
        }
    }

    // L2-normalize qConcept
    double sqrSum = 0.0;
    for (double v : qConcept) sqrSum += v * v;
    double norm = std::sqrt(sqrSum);
    if (norm <= 0.0) {
        return docScores;
    }
    for (double& v : qConcept) v /= norm;

    // Cosine similarity against each document row in A
    std::map<matrix_col_t, doc_id_t> colToDoc = db.getLsiColToDocMap();
    for (int d = 0; d < numDocs_; ++d) {
        score_t dot = 0.0;
        for (int c = 0; c < numConcepts_; ++c) {
            dot += matrixAt(A_, d, c, numConcepts_) * qConcept[static_cast<size_t>(c)];
        }
        auto it = colToDoc.find(static_cast<matrix_col_t>(d + 1));
        if (it != colToDoc.end()) {
            docScores[it->second] = dot;
        }
    }

    return docScores;
}

std::map<doc_id_t, score_t> LsiEngine::queryDocumentsVsm(Database& db, const std::string& queryText) {
    std::map<doc_id_t, score_t> docScores;
    std::map<std::string, term_weight_t> queryWords;
    sliceQuery(queryWords, queryText);
    if (queryWords.empty()) {
        return docScores;
    }

    std::vector<std::string> termList;
    termList.reserve(queryWords.size());
    for (const auto& [term, _] : queryWords) {
        termList.push_back(term);
    }

    auto entries = db.lookupVsmEntriesForTerms(termList);
    if (entries.empty()) {
        return docScores;
    }

    int docCount = std::max(1, db.getLsiDocCount());
    // Compute TF-IDF query weights per matched term and L2-normalize the query vector
    std::map<word_id_t, double> qWeights;
    for (const auto& e : entries) {
        if (qWeights.find(e.word_id) == qWeights.end()) {
            double tf = static_cast<double>(queryWords[e.term]);
            double df = std::max(1, e.doc_freq);
            double idf = std::log10(static_cast<double>(docCount) / df) + 1.0;
            qWeights[e.word_id] = tf * idf;
        }
    }
    double sumSq = 0.0;
    for (const auto& [_, qw] : qWeights) sumSq += qw * qw;
    double normQuery = std::sqrt(sumSq);
    if (normQuery <= 0.0) return docScores;

    for (const auto& e : entries) {
        docScores[e.doc_id] += e.weight * (qWeights[e.word_id] / normQuery);
    }
    return docScores;
}

score_t LsiEngine::computeImageMetadataBonus(const ImageRecord& imgRec,
                                             const std::map<std::string, term_weight_t>& queryWordCounts,
                                             double specificity) {
    if (queryWordCounts.empty()) return 0.0;

    auto extractFilteredSet = [&](const std::string& text) {
        std::set<std::string> terms;
        if (text.empty()) return terms;
        for (const auto& tok : TagsAndStopwords::extractUtf8Words(text)) {
            std::string f = filterWord(tok);
            if (!f.empty()) terms.insert(std::move(f));
        }
        return terms;
    };

    std::string pathOnly = HtmlParser::extractPathAndQuery(imgRec.url);
    size_t qPos = pathOnly.find('?');
    std::string cleanPath = (qPos == std::string::npos) ? pathOnly : pathOnly.substr(0, qPos);
    size_t lastSlash = cleanPath.find_last_of('/');
    std::string dirPart = (lastSlash == std::string::npos) ? "" : cleanPath.substr(0, lastSlash);
    std::string filePart = (lastSlash == std::string::npos) ? cleanPath : cleanPath.substr(lastSlash + 1);

    std::set<std::string> altTerms = extractFilteredSet(imgRec.alt_text);
    std::set<std::string> fileTerms = extractFilteredSet(filePart);
    std::set<std::string> dirTerms = extractFilteredSet(dirPart);

    int matchedAlt = 0;
    int matchedFile = 0;
    int matchedDir = 0;
    for (const auto& [qTerm, _] : queryWordCounts) {
        if (altTerms.count(qTerm) > 0) ++matchedAlt;
        if (fileTerms.count(qTerm) > 0) ++matchedFile;
        if (dirTerms.count(qTerm) > 0) ++matchedDir;
    }

    double qTotal = static_cast<double>(queryWordCounts.size());
    double altRatio = static_cast<double>(matchedAlt) / qTotal;
    double fileRatio = static_cast<double>(matchedFile) / qTotal;
    double dirRatio = static_cast<double>(matchedDir) / qTotal;

    return (kAltMatchWeight * altRatio +
            kFilenameMatchWeight * fileRatio +
            kDirMatchWeight * dirRatio) * specificity;
}

std::map<image_id_t, ImageTextMatch> LsiEngine::mapDocScoresToImages(Database& db,
                                                                     const std::map<doc_id_t, score_t>& docScores,
                                                                     const std::string& queryText) {
    std::map<image_id_t, ImageTextMatch> imgMatches;
    if (docScores.empty()) return imgMatches;

    std::vector<doc_id_t> docIds;
    docIds.reserve(docScores.size());
    for (const auto& [docId, score] : docScores) {
        if (score > kMinDocScoreForImageMap) {
            docIds.push_back(docId);
        }
    }
    if (docIds.empty()) return imgMatches;

    auto links = db.getImagesForDocuments(docIds);
    for (const auto& [imgId, docId] : links) {
        score_t score = std::max(0.0, docScores.at(docId));
        auto it = imgMatches.find(imgId);
        if (it == imgMatches.end() || score > it->second.docScore) {
            ImageTextMatch m;
            m.docScore = score;
            m.bestDocId = docId;
            imgMatches[imgId] = m;
        }
    }

    if (imgMatches.empty()) return imgMatches;

    // Fetch how many total documents each candidate image appears on (to downweight site-wide boilerplate/icons)
    std::vector<image_id_t> imgIds;
    imgIds.reserve(imgMatches.size());
    for (const auto& [imgId, _] : imgMatches) {
        imgIds.push_back(imgId);
    }
    std::map<image_id_t, int> docFreqs = db.getImageDocumentFrequencies(imgIds);

    // Prepare filtered query terms for per-image alt_text & URL path matching
    std::map<std::string, term_weight_t> queryWordCounts;
    std::map<image_id_t, ImageRecord> imageRecords;
    if (!queryText.empty()) {
        sliceQuery(queryWordCounts, queryText);
        if (!queryWordCounts.empty()) {
            imageRecords = db.getImagesByIds(imgIds);
        }
    }

    for (auto& [imgId, match] : imgMatches) {
        int freq = 1;
        auto fIt = docFreqs.find(imgId);
        if (fIt != docFreqs.end() && fIt->second > 0) {
            freq = fIt->second;
        }
        match.imageDocFreq = freq;

        // Specificity factor: 1.0 for unique article images (freq=1), drops smoothly for repeated site chrome
        double specificity = 1.0 / (1.0 + std::log2(static_cast<double>(freq)));

        score_t metaBonus = 0.0;
        if (!queryWordCounts.empty()) {
            auto recIt = imageRecords.find(imgId);
            if (recIt != imageRecords.end()) {
                metaBonus = computeImageMetadataBonus(recIt->second, queryWordCounts, specificity);
            }
        }

        match.metaBonus = metaBonus;
        match.score = std::min(1.0, match.docScore * specificity + metaBonus);
    }

    return imgMatches;
}

} // namespace wii
