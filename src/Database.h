#pragma once

#include "Types.h"

#include <sqlite3.h>
#include <map>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace wii {

enum class ResourceStatus : int {
    NotDownloaded = 0,
    Ok = 1,
    Error = 2
};

struct DocumentRecord {
    doc_id_t doc_id = kInvalidDocId;
    std::string url;
    ResourceStatus status = ResourceStatus::NotDownloaded;
    std::string etag;
    std::string last_modified;
};

struct ImageRecord {
    image_id_t img_id = kInvalidImageId;
    std::string url;
    std::string name;
    ResourceStatus status = ResourceStatus::NotDownloaded;
    int width = 0;
    int height = 0;
    std::string alt_text;
};

struct TermCountRow {
    doc_id_t doc_id = 0;
    word_id_t word_id = 0;
    term_weight_t count_word = 0;
    int doc_freq = 0;
};

struct WordInfo {
    word_id_t word_id = 0;
    std::string term;
    int doc_freq = 0;
    matrix_row_t mtx_row = 0; // 1-based matrix row index
};

struct VsmEntry {
    doc_id_t doc_id = 0;
    word_id_t word_id = 0;
    std::string term;
    int doc_freq = 1;
    double weight = 0.0;
};

struct ResetResourceCounts {
    int documents = 0;
    int images = 0;
};

class Database {
public:
    Database() = default;
    ~Database();

    Database(const Database&) = delete;
    Database& operator=(const Database&) = delete;

    void open(const std::string& path);
    void close();
    bool isOpen() const { return db_ != nullptr; }

    void initializeSchema();

    void beginTransaction();
    void commit();
    void rollback();

    // Document operations
    doc_id_t addDocumentIfNotExists(const std::string& url);
    std::optional<DocumentRecord> getNextPendingDocument();
    std::vector<DocumentRecord> getPendingDocumentsBatch(int limit);
    void updateDocumentStatus(doc_id_t docId, ResourceStatus status);
    void updateDocumentCacheHeaders(doc_id_t docId, const std::string& etag, const std::string& lastModified);
    std::optional<DocumentRecord> getDocumentById(doc_id_t docId);
    int getDocumentCount() const;
    int getIndexedDocumentCount() const;

    // Image operations
    image_id_t addImageIfNotExists(const std::string& url);
    void updateImageAltText(image_id_t imgId, const std::string& altText);
    void linkDocumentImage(doc_id_t docId, image_id_t imgId);
    std::optional<ImageRecord> getNextPendingImage();
    std::vector<ImageRecord> getPendingImagesBatch(int limit);
    void updateImageStatus(image_id_t imgId, ResourceStatus status, const std::string& filename,
                           int width = 0, int height = 0);

    // Resets failed documents and images (status = Error) back to pending (status = NotDownloaded).
    ResetResourceCounts resetFailedResources();
    // Resets all documents to pending while preserving ETag/Last-Modified for conditional 304 recrawl.
    int resetDocumentsForRecrawl();

    std::vector<ImageRecord> getDownloadedImages();
    std::optional<ImageRecord> getImageById(image_id_t imgId);
    std::map<image_id_t, ImageRecord> getImagesByIds(const std::vector<image_id_t>& imgIds);
    std::map<doc_id_t, DocumentRecord> getDocumentsByIds(const std::vector<doc_id_t>& docIds);
    std::vector<std::pair<image_id_t, doc_id_t>> getImagesForDocuments(const std::vector<doc_id_t>& docIds);
    std::map<image_id_t, int> getImageDocumentFrequencies(const std::vector<image_id_t>& imgIds);
    std::vector<std::string> getDocumentUrlsForImage(image_id_t imgId);

    // Term & countword operations
    word_id_t getOrCreateWord(const std::string& term);
    void deleteDocumentCounts(doc_id_t docId);
    void addCountWord(word_id_t wordId, doc_id_t docId, term_weight_t weight);
    void syncWordDocumentFrequencies();
    int getWordCount() const;

    // Matrix / VSM / LSI mapping operations
    std::vector<TermCountRow> getAllTermCountsOrderedByDoc();
    void clearVsmAndLsiMaps();
    void insertVsmEntry(word_id_t wordId, doc_id_t docId, double weight);
    void insertLsiTermMap(matrix_row_t mtxRow, word_id_t wordId);
    void insertLsiDocMap(matrix_col_t mtxCol, doc_id_t docId);

    std::vector<WordInfo> lookupWordsWithLsiRow(const std::vector<std::string>& terms);
    std::vector<VsmEntry> lookupVsmEntriesForTerms(const std::vector<std::string>& terms);
    std::map<matrix_col_t, doc_id_t> getLsiColToDocMap();
    std::map<matrix_row_t, std::string> getLsiRowToTermMap();
    std::map<matrix_col_t, DocumentRecord> getLsiColToDocInfoMap();
    std::map<doc_id_t, int> getDocImageCounts();
    int getLsiDocCount() const;
    int getLsiTermCount() const;

private:
    sqlite3* db_ = nullptr;
    void execSimple(const std::string& sql);
};

} // namespace wii
