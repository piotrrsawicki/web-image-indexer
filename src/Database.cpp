#include "Database.h"

#include <algorithm>
#include <sstream>
#include <stdexcept>

namespace wii {

namespace {

// Stay well below SQLite's default SQLITE_MAX_VARIABLE_NUMBER limit (999).
constexpr size_t kSqlBindChunkSize = 500;

class StmtGuard {
public:
    StmtGuard(sqlite3* db, const std::string& sql) : db_(db) {
        int rc = sqlite3_prepare_v2(db_, sql.c_str(), -1, &stmt_, nullptr);
        if (rc != SQLITE_OK) {
            throw std::runtime_error("SQLite prepare failed: " + std::string(sqlite3_errmsg(db_)) +
                                     " | SQL: " + sql);
        }
    }
    ~StmtGuard() {
        if (stmt_) sqlite3_finalize(stmt_);
    }
    sqlite3_stmt* get() const { return stmt_; }

private:
    sqlite3* db_ = nullptr;
    sqlite3_stmt* stmt_ = nullptr;
};

std::string readColumnText(sqlite3_stmt* stmt, int col) {
    const auto* txt = reinterpret_cast<const char*>(sqlite3_column_text(stmt, col));
    return txt ? std::string(txt) : std::string();
}

ResourceStatus toResourceStatus(int raw) {
    switch (raw) {
        case static_cast<int>(ResourceStatus::Ok):
            return ResourceStatus::Ok;
        case static_cast<int>(ResourceStatus::Error):
            return ResourceStatus::Error;
        default:
            return ResourceStatus::NotDownloaded;
    }
}

std::string makeInPlaceholders(size_t count) {
    std::string out;
    if (count == 0) return out;
    out.reserve(count * 2 - 1);
    for (size_t i = 0; i < count; ++i) {
        if (i > 0) out.push_back(',');
        out.push_back('?');
    }
    return out;
}

// Reads (doc_id, url, status[, etag, last_modified]) starting at column `startCol`.
DocumentRecord readDocumentRow(sqlite3_stmt* stmt, int startCol, bool includeCacheHeaders) {
    DocumentRecord rec;
    rec.doc_id = sqlite3_column_int(stmt, startCol + 0);
    rec.url = readColumnText(stmt, startCol + 1);
    rec.status = toResourceStatus(sqlite3_column_int(stmt, startCol + 2));
    if (includeCacheHeaders) {
        rec.etag = readColumnText(stmt, startCol + 3);
        rec.last_modified = readColumnText(stmt, startCol + 4);
    }
    return rec;
}

// Reads (img_id, url, name, status, width, height[, alt_text]) starting at column 0.
ImageRecord readImageRow(sqlite3_stmt* stmt, bool includeAltText) {
    ImageRecord rec;
    rec.img_id = sqlite3_column_int(stmt, 0);
    rec.url = readColumnText(stmt, 1);
    rec.name = readColumnText(stmt, 2);
    rec.status = toResourceStatus(sqlite3_column_int(stmt, 3));
    rec.width = sqlite3_column_int(stmt, 4);
    rec.height = sqlite3_column_int(stmt, 5);
    if (includeAltText) {
        rec.alt_text = readColumnText(stmt, 6);
    }
    return rec;
}

} // namespace

Database::~Database() {
    close();
}

void Database::open(const std::string& path) {
    close();
    int rc = sqlite3_open(path.c_str(), &db_);
    if (rc != SQLITE_OK) {
        std::string msg = db_ ? sqlite3_errmsg(db_) : "unknown error";
        close();
        throw std::runtime_error("Failed to open SQLite database '" + path + "': " + msg);
    }
    sqlite3_busy_timeout(db_, 5000);
    execSimple("PRAGMA foreign_keys = ON;");
    execSimple("PRAGMA journal_mode = WAL;");
}

void Database::close() {
    if (db_) {
        sqlite3_close(db_);
        db_ = nullptr;
    }
}

void Database::execSimple(const std::string& sql) {
    char* errMsg = nullptr;
    int rc = sqlite3_exec(db_, sql.c_str(), nullptr, nullptr, &errMsg);
    if (rc != SQLITE_OK) {
        std::string err = errMsg ? errMsg : sqlite3_errmsg(db_);
        if (errMsg) sqlite3_free(errMsg);
        throw std::runtime_error("SQLite exec failed: " + err + " | SQL: " + sql);
    }
}

void Database::initializeSchema() {
    const char* schemaSql = R"SQL(
        CREATE TABLE IF NOT EXISTS word (
            word_id INTEGER PRIMARY KEY AUTOINCREMENT,
            term TEXT UNIQUE NOT NULL,
            count INTEGER NOT NULL DEFAULT 1
        );

        CREATE TABLE IF NOT EXISTS document (
            doc_id INTEGER PRIMARY KEY AUTOINCREMENT,
            url TEXT UNIQUE NOT NULL,
            status INTEGER NOT NULL DEFAULT 0,
            etag TEXT DEFAULT '',
            last_modified TEXT DEFAULT ''
        );

        CREATE TABLE IF NOT EXISTS image (
            img_id INTEGER PRIMARY KEY AUTOINCREMENT,
            url TEXT UNIQUE NOT NULL,
            status INTEGER NOT NULL DEFAULT 0,
            name TEXT DEFAULT '',
            width INTEGER DEFAULT 0,
            height INTEGER DEFAULT 0,
            alt_text TEXT DEFAULT ''
        );

        CREATE TABLE IF NOT EXISTS doc_image (
            rel_id INTEGER PRIMARY KEY AUTOINCREMENT,
            doc_id INTEGER NOT NULL,
            img_id INTEGER NOT NULL,
            UNIQUE(doc_id, img_id)
        );

        CREATE TABLE IF NOT EXISTS countword (
            count_id INTEGER PRIMARY KEY AUTOINCREMENT,
            word_id INTEGER NOT NULL,
            doc_id INTEGER NOT NULL,
            count_word INTEGER NOT NULL,
            UNIQUE(word_id, doc_id)
        );

        CREATE TABLE IF NOT EXISTS term_doc_mtx (
            word_id INTEGER NOT NULL,
            doc_id INTEGER NOT NULL,
            weight REAL NOT NULL
        );

        CREATE TABLE IF NOT EXISTS lsi_term_map (
            mtx_row INTEGER PRIMARY KEY,
            word_id INTEGER UNIQUE NOT NULL
        );

        CREATE TABLE IF NOT EXISTS lsi_doc_map (
            mtx_col INTEGER PRIMARY KEY,
            doc_id INTEGER UNIQUE NOT NULL
        );

        CREATE INDEX IF NOT EXISTS idx_countword_doc ON countword(doc_id);
        CREATE INDEX IF NOT EXISTS idx_countword_word ON countword(word_id);
        CREATE INDEX IF NOT EXISTS idx_doc_image_doc ON doc_image(doc_id);
        CREATE INDEX IF NOT EXISTS idx_doc_image_img ON doc_image(img_id);
        CREATE INDEX IF NOT EXISTS idx_term_doc_word ON term_doc_mtx(word_id);
        CREATE INDEX IF NOT EXISTS idx_term_doc_doc ON term_doc_mtx(doc_id);
        CREATE INDEX IF NOT EXISTS idx_document_status ON document(status);
        CREATE INDEX IF NOT EXISTS idx_image_status ON image(status);
    )SQL";
    execSimple(schemaSql);

    // Safe schema migration for databases created before etag/last_modified/alt_text were added
    auto ensureColumn = [&](const std::string& table, const std::string& col, const std::string& decl) {
        StmtGuard pragma(db_, "PRAGMA table_info(" + table + ");");
        bool exists = false;
        while (sqlite3_step(pragma.get()) == SQLITE_ROW) {
            if (readColumnText(pragma.get(), 1) == col) {
                exists = true;
                break;
            }
        }
        if (!exists) {
            execSimple("ALTER TABLE " + table + " ADD COLUMN " + col + " " + decl + ";");
        }
    };
    ensureColumn("document", "etag", "TEXT DEFAULT ''");
    ensureColumn("document", "last_modified", "TEXT DEFAULT ''");
    ensureColumn("image", "alt_text", "TEXT DEFAULT ''");
}

void Database::beginTransaction() {
    execSimple("BEGIN TRANSACTION;");
}

void Database::commit() {
    execSimple("COMMIT;");
}

void Database::rollback() {
    execSimple("ROLLBACK;");
}

doc_id_t Database::addDocumentIfNotExists(const std::string& url) {
    {
        StmtGuard ins(db_, "INSERT OR IGNORE INTO document (url, status) VALUES (?, 0);");
        sqlite3_bind_text(ins.get(), 1, url.c_str(), -1, SQLITE_TRANSIENT);
        if (sqlite3_step(ins.get()) != SQLITE_DONE) {
            throw std::runtime_error(sqlite3_errmsg(db_));
        }
    }
    StmtGuard sel(db_, "SELECT doc_id FROM document WHERE url = ?;");
    sqlite3_bind_text(sel.get(), 1, url.c_str(), -1, SQLITE_TRANSIENT);
    if (sqlite3_step(sel.get()) == SQLITE_ROW) {
        return sqlite3_column_int(sel.get(), 0);
    }
    return kInvalidDocId;
}

std::optional<DocumentRecord> Database::getNextPendingDocument() {
    auto batch = getPendingDocumentsBatch(1);
    if (batch.empty()) return std::nullopt;
    return batch.front();
}

std::vector<DocumentRecord> Database::getPendingDocumentsBatch(int limit) {
    std::vector<DocumentRecord> out;
    if (limit <= 0) return out;
    StmtGuard stmt(db_,
        "SELECT doc_id, url, status, COALESCE(etag, ''), COALESCE(last_modified, '') "
        "FROM document WHERE status = 0 ORDER BY doc_id ASC LIMIT ?;");
    sqlite3_bind_int(stmt.get(), 1, limit);
    while (sqlite3_step(stmt.get()) == SQLITE_ROW) {
        out.push_back(readDocumentRow(stmt.get(), 0, /*includeCacheHeaders=*/true));
    }
    return out;
}

void Database::updateDocumentStatus(doc_id_t docId, ResourceStatus status) {
    StmtGuard stmt(db_, "UPDATE document SET status = ? WHERE doc_id = ?;");
    sqlite3_bind_int(stmt.get(), 1, static_cast<int>(status));
    sqlite3_bind_int(stmt.get(), 2, docId);
    if (sqlite3_step(stmt.get()) != SQLITE_DONE) {
        throw std::runtime_error(sqlite3_errmsg(db_));
    }
}

void Database::updateDocumentCacheHeaders(doc_id_t docId,
                                          const std::string& etag,
                                          const std::string& lastModified) {
    StmtGuard stmt(db_, "UPDATE document SET etag = ?, last_modified = ? WHERE doc_id = ?;");
    sqlite3_bind_text(stmt.get(), 1, etag.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt.get(), 2, lastModified.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int(stmt.get(), 3, docId);
    if (sqlite3_step(stmt.get()) != SQLITE_DONE) {
        throw std::runtime_error(sqlite3_errmsg(db_));
    }
}

std::optional<DocumentRecord> Database::getDocumentById(doc_id_t docId) {
    StmtGuard stmt(db_, "SELECT doc_id, url, status FROM document WHERE doc_id = ?;");
    sqlite3_bind_int(stmt.get(), 1, docId);
    if (sqlite3_step(stmt.get()) == SQLITE_ROW) {
        return readDocumentRow(stmt.get(), 0, /*includeCacheHeaders=*/false);
    }
    return std::nullopt;
}

int Database::getDocumentCount() const {
    StmtGuard stmt(db_, "SELECT COUNT(*) FROM document;");
    if (sqlite3_step(stmt.get()) == SQLITE_ROW) {
        return sqlite3_column_int(stmt.get(), 0);
    }
    return 0;
}

int Database::getIndexedDocumentCount() const {
    StmtGuard stmt(db_, "SELECT COUNT(DISTINCT doc_id) FROM countword;");
    if (sqlite3_step(stmt.get()) == SQLITE_ROW) {
        return sqlite3_column_int(stmt.get(), 0);
    }
    return 0;
}

image_id_t Database::addImageIfNotExists(const std::string& url) {
    {
        StmtGuard ins(db_, "INSERT OR IGNORE INTO image (url, status, name) VALUES (?, 0, '');");
        sqlite3_bind_text(ins.get(), 1, url.c_str(), -1, SQLITE_TRANSIENT);
        if (sqlite3_step(ins.get()) != SQLITE_DONE) {
            throw std::runtime_error(sqlite3_errmsg(db_));
        }
    }
    StmtGuard sel(db_, "SELECT img_id FROM image WHERE url = ?;");
    sqlite3_bind_text(sel.get(), 1, url.c_str(), -1, SQLITE_TRANSIENT);
    if (sqlite3_step(sel.get()) == SQLITE_ROW) {
        return sqlite3_column_int(sel.get(), 0);
    }
    return kInvalidImageId;
}

void Database::updateImageAltText(image_id_t imgId, const std::string& altText) {
    if (altText.empty()) return;
    StmtGuard stmt(db_,
        "UPDATE image SET alt_text = CASE "
        "WHEN COALESCE(alt_text, '') = '' THEN ? "
        "WHEN instr(alt_text, ?) > 0 THEN alt_text "
        "WHEN length(alt_text) < 2000 THEN alt_text || ' ' || ? "
        "ELSE alt_text END "
        "WHERE img_id = ?;");
    sqlite3_bind_text(stmt.get(), 1, altText.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt.get(), 2, altText.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt.get(), 3, altText.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int(stmt.get(), 4, imgId);
    if (sqlite3_step(stmt.get()) != SQLITE_DONE) {
        throw std::runtime_error(sqlite3_errmsg(db_));
    }
}

void Database::linkDocumentImage(doc_id_t docId, image_id_t imgId) {
    StmtGuard stmt(db_, "INSERT OR IGNORE INTO doc_image (doc_id, img_id) VALUES (?, ?);");
    sqlite3_bind_int(stmt.get(), 1, docId);
    sqlite3_bind_int(stmt.get(), 2, imgId);
    if (sqlite3_step(stmt.get()) != SQLITE_DONE) {
        throw std::runtime_error(sqlite3_errmsg(db_));
    }
}

std::optional<ImageRecord> Database::getNextPendingImage() {
    auto batch = getPendingImagesBatch(1);
    if (batch.empty()) return std::nullopt;
    return batch.front();
}

std::vector<ImageRecord> Database::getPendingImagesBatch(int limit) {
    std::vector<ImageRecord> out;
    if (limit <= 0) return out;
    StmtGuard stmt(db_,
        "SELECT img_id, url, name, status, width, height "
        "FROM image WHERE status = 0 ORDER BY img_id ASC LIMIT ?;");
    sqlite3_bind_int(stmt.get(), 1, limit);
    while (sqlite3_step(stmt.get()) == SQLITE_ROW) {
        out.push_back(readImageRow(stmt.get(), /*includeAltText=*/false));
    }
    return out;
}

ResetResourceCounts Database::resetFailedResources() {
    ResetResourceCounts counts;
    beginTransaction();
    try {
        execSimple("UPDATE document SET status = 0 WHERE status = 2;");
        counts.documents = sqlite3_changes(db_);
        execSimple("UPDATE image SET status = 0 WHERE status = 2;");
        counts.images = sqlite3_changes(db_);
        commit();
    } catch (...) {
        rollback();
        throw;
    }
    return counts;
}

int Database::resetDocumentsForRecrawl() {
    beginTransaction();
    int count = 0;
    try {
        execSimple("UPDATE document SET status = 0;");
        count = sqlite3_changes(db_);
        commit();
    } catch (...) {
        rollback();
        throw;
    }
    return count;
}

void Database::updateImageStatus(image_id_t imgId, ResourceStatus status, const std::string& filename,
                                 int width, int height) {
    StmtGuard stmt(db_, "UPDATE image SET status = ?, name = ?, width = ?, height = ? WHERE img_id = ?;");
    sqlite3_bind_int(stmt.get(), 1, static_cast<int>(status));
    sqlite3_bind_text(stmt.get(), 2, filename.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int(stmt.get(), 3, width);
    sqlite3_bind_int(stmt.get(), 4, height);
    sqlite3_bind_int(stmt.get(), 5, imgId);
    if (sqlite3_step(stmt.get()) != SQLITE_DONE) {
        throw std::runtime_error(sqlite3_errmsg(db_));
    }
}

std::vector<ImageRecord> Database::getDownloadedImages() {
    std::vector<ImageRecord> out;
    StmtGuard stmt(db_, "SELECT img_id, url, name, status, width, height FROM image WHERE status = 1 ORDER BY img_id ASC;");
    while (sqlite3_step(stmt.get()) == SQLITE_ROW) {
        out.push_back(readImageRow(stmt.get(), /*includeAltText=*/false));
    }
    return out;
}

std::optional<ImageRecord> Database::getImageById(image_id_t imgId) {
    StmtGuard stmt(db_, "SELECT img_id, url, name, status, width, height, COALESCE(alt_text, '') FROM image WHERE img_id = ?;");
    sqlite3_bind_int(stmt.get(), 1, imgId);
    if (sqlite3_step(stmt.get()) == SQLITE_ROW) {
        return readImageRow(stmt.get(), /*includeAltText=*/true);
    }
    return std::nullopt;
}

std::map<image_id_t, ImageRecord> Database::getImagesByIds(const std::vector<image_id_t>& imgIds) {
    std::map<image_id_t, ImageRecord> out;
    if (imgIds.empty()) return out;

    for (size_t start = 0; start < imgIds.size(); start += kSqlBindChunkSize) {
        size_t end = std::min(imgIds.size(), start + kSqlBindChunkSize);
        std::string sql =
            "SELECT img_id, url, name, status, width, height, COALESCE(alt_text, '') "
            "FROM image WHERE img_id IN (" + makeInPlaceholders(end - start) + ");";

        StmtGuard stmt(db_, sql);
        for (size_t i = start; i < end; ++i) {
            sqlite3_bind_int(stmt.get(), static_cast<int>(i - start + 1), imgIds[i]);
        }
        while (sqlite3_step(stmt.get()) == SQLITE_ROW) {
            ImageRecord rec = readImageRow(stmt.get(), /*includeAltText=*/true);
            out[rec.img_id] = std::move(rec);
        }
    }
    return out;
}

std::map<doc_id_t, DocumentRecord> Database::getDocumentsByIds(const std::vector<doc_id_t>& docIds) {
    std::map<doc_id_t, DocumentRecord> out;
    if (docIds.empty()) return out;

    for (size_t start = 0; start < docIds.size(); start += kSqlBindChunkSize) {
        size_t end = std::min(docIds.size(), start + kSqlBindChunkSize);
        std::string sql =
            "SELECT doc_id, url, status FROM document WHERE doc_id IN (" +
            makeInPlaceholders(end - start) + ");";

        StmtGuard stmt(db_, sql);
        for (size_t i = start; i < end; ++i) {
            sqlite3_bind_int(stmt.get(), static_cast<int>(i - start + 1), docIds[i]);
        }
        while (sqlite3_step(stmt.get()) == SQLITE_ROW) {
            DocumentRecord rec = readDocumentRow(stmt.get(), 0, /*includeCacheHeaders=*/false);
            out[rec.doc_id] = std::move(rec);
        }
    }
    return out;
}

std::vector<std::pair<image_id_t, doc_id_t>> Database::getImagesForDocuments(const std::vector<doc_id_t>& docIds) {
    std::vector<std::pair<image_id_t, doc_id_t>> result;
    if (docIds.empty()) return result;

    for (size_t start = 0; start < docIds.size(); start += kSqlBindChunkSize) {
        size_t end = std::min(docIds.size(), start + kSqlBindChunkSize);
        std::string sql =
            "SELECT di.img_id, di.doc_id FROM doc_image di "
            "JOIN image i ON i.img_id = di.img_id "
            "WHERE i.status = 1 AND di.doc_id IN (" + makeInPlaceholders(end - start) + ");";

        StmtGuard stmt(db_, sql);
        for (size_t i = start; i < end; ++i) {
            sqlite3_bind_int(stmt.get(), static_cast<int>(i - start + 1), docIds[i]);
        }
        while (sqlite3_step(stmt.get()) == SQLITE_ROW) {
            result.emplace_back(sqlite3_column_int(stmt.get(), 0), sqlite3_column_int(stmt.get(), 1));
        }
    }
    return result;
}

std::map<image_id_t, int> Database::getImageDocumentFrequencies(const std::vector<image_id_t>& imgIds) {
    std::map<image_id_t, int> freqs;
    if (imgIds.empty()) return freqs;

    for (size_t start = 0; start < imgIds.size(); start += kSqlBindChunkSize) {
        size_t end = std::min(imgIds.size(), start + kSqlBindChunkSize);
        std::string sql =
            "SELECT img_id, COUNT(DISTINCT doc_id) FROM doc_image WHERE img_id IN (" +
            makeInPlaceholders(end - start) + ") GROUP BY img_id;";

        StmtGuard stmt(db_, sql);
        for (size_t i = start; i < end; ++i) {
            sqlite3_bind_int(stmt.get(), static_cast<int>(i - start + 1), imgIds[i]);
        }
        while (sqlite3_step(stmt.get()) == SQLITE_ROW) {
            freqs[sqlite3_column_int(stmt.get(), 0)] = sqlite3_column_int(stmt.get(), 1);
        }
    }
    return freqs;
}

std::vector<std::string> Database::getDocumentUrlsForImage(image_id_t imgId) {
    std::vector<std::string> urls;
    StmtGuard stmt(db_,
        "SELECT d.url FROM document d "
        "JOIN doc_image di ON di.doc_id = d.doc_id "
        "WHERE di.img_id = ? ORDER BY d.doc_id ASC;");
    sqlite3_bind_int(stmt.get(), 1, imgId);
    while (sqlite3_step(stmt.get()) == SQLITE_ROW) {
        std::string url = readColumnText(stmt.get(), 0);
        if (!url.empty()) urls.push_back(std::move(url));
    }
    return urls;
}

word_id_t Database::getOrCreateWord(const std::string& term) {
    {
        StmtGuard ins(db_, "INSERT OR IGNORE INTO word (term, count) VALUES (?, 0);");
        sqlite3_bind_text(ins.get(), 1, term.c_str(), -1, SQLITE_TRANSIENT);
        if (sqlite3_step(ins.get()) != SQLITE_DONE) {
            throw std::runtime_error(sqlite3_errmsg(db_));
        }
    }
    StmtGuard sel(db_, "SELECT word_id FROM word WHERE term = ?;");
    sqlite3_bind_text(sel.get(), 1, term.c_str(), -1, SQLITE_TRANSIENT);
    if (sqlite3_step(sel.get()) == SQLITE_ROW) {
        return sqlite3_column_int(sel.get(), 0);
    }
    throw std::runtime_error("Failed to retrieve word_id for term: " + term);
}

void Database::deleteDocumentCounts(doc_id_t docId) {
    StmtGuard stmt(db_, "DELETE FROM countword WHERE doc_id = ?;");
    sqlite3_bind_int(stmt.get(), 1, docId);
    if (sqlite3_step(stmt.get()) != SQLITE_DONE) {
        throw std::runtime_error(sqlite3_errmsg(db_));
    }
}

void Database::addCountWord(word_id_t wordId, doc_id_t docId, term_weight_t weight) {
    StmtGuard stmt(db_,
        "INSERT INTO countword (word_id, doc_id, count_word) VALUES (?, ?, ?) "
        "ON CONFLICT(word_id, doc_id) DO UPDATE SET count_word = excluded.count_word;");
    sqlite3_bind_int(stmt.get(), 1, wordId);
    sqlite3_bind_int(stmt.get(), 2, docId);
    sqlite3_bind_int(stmt.get(), 3, weight);
    if (sqlite3_step(stmt.get()) != SQLITE_DONE) {
        throw std::runtime_error(sqlite3_errmsg(db_));
    }
}

void Database::syncWordDocumentFrequencies() {
    execSimple(
        "UPDATE word SET count = ("
        "  SELECT COUNT(DISTINCT doc_id) FROM countword WHERE countword.word_id = word.word_id"
        ");"
    );
}

int Database::getWordCount() const {
    StmtGuard stmt(db_, "SELECT COUNT(*) FROM word;");
    if (sqlite3_step(stmt.get()) == SQLITE_ROW) {
        return sqlite3_column_int(stmt.get(), 0);
    }
    return 0;
}

std::vector<TermCountRow> Database::getAllTermCountsOrderedByDoc() {
    // Derive exact document frequency directly from countword so re-crawls never drift word.count
    std::vector<TermCountRow> rows;
    StmtGuard stmt(db_,
        "WITH df AS ("
        "  SELECT word_id, COUNT(DISTINCT doc_id) AS doc_freq FROM countword GROUP BY word_id"
        ") "
        "SELECT c.doc_id, c.word_id, c.count_word, df.doc_freq "
        "FROM countword c "
        "JOIN df ON c.word_id = df.word_id "
        "ORDER BY c.doc_id ASC, c.word_id ASC;");
    while (sqlite3_step(stmt.get()) == SQLITE_ROW) {
        TermCountRow r;
        r.doc_id = sqlite3_column_int(stmt.get(), 0);
        r.word_id = sqlite3_column_int(stmt.get(), 1);
        r.count_word = sqlite3_column_int(stmt.get(), 2);
        r.doc_freq = sqlite3_column_int(stmt.get(), 3);
        rows.push_back(r);
    }
    return rows;
}

void Database::clearVsmAndLsiMaps() {
    execSimple("DELETE FROM term_doc_mtx;");
    execSimple("DELETE FROM lsi_term_map;");
    execSimple("DELETE FROM lsi_doc_map;");
}

void Database::insertVsmEntry(word_id_t wordId, doc_id_t docId, double weight) {
    StmtGuard stmt(db_, "INSERT INTO term_doc_mtx (word_id, doc_id, weight) VALUES (?, ?, ?);");
    sqlite3_bind_int(stmt.get(), 1, wordId);
    sqlite3_bind_int(stmt.get(), 2, docId);
    sqlite3_bind_double(stmt.get(), 3, weight);
    if (sqlite3_step(stmt.get()) != SQLITE_DONE) {
        throw std::runtime_error(sqlite3_errmsg(db_));
    }
}

void Database::insertLsiTermMap(matrix_row_t mtxRow, word_id_t wordId) {
    StmtGuard stmt(db_, "INSERT INTO lsi_term_map (mtx_row, word_id) VALUES (?, ?);");
    sqlite3_bind_int(stmt.get(), 1, mtxRow);
    sqlite3_bind_int(stmt.get(), 2, wordId);
    if (sqlite3_step(stmt.get()) != SQLITE_DONE) {
        throw std::runtime_error(sqlite3_errmsg(db_));
    }
}

void Database::insertLsiDocMap(matrix_col_t mtxCol, doc_id_t docId) {
    StmtGuard stmt(db_, "INSERT INTO lsi_doc_map (mtx_col, doc_id) VALUES (?, ?);");
    sqlite3_bind_int(stmt.get(), 1, mtxCol);
    sqlite3_bind_int(stmt.get(), 2, docId);
    if (sqlite3_step(stmt.get()) != SQLITE_DONE) {
        throw std::runtime_error(sqlite3_errmsg(db_));
    }
}

std::vector<WordInfo> Database::lookupWordsWithLsiRow(const std::vector<std::string>& terms) {
    std::vector<WordInfo> result;
    if (terms.empty()) return result;

    for (size_t start = 0; start < terms.size(); start += kSqlBindChunkSize) {
        size_t end = std::min(terms.size(), start + kSqlBindChunkSize);
        std::string sql =
            "SELECT w.word_id, w.term, "
            "(SELECT COUNT(DISTINCT doc_id) FROM countword WHERE word_id = w.word_id) AS df, "
            "m.mtx_row "
            "FROM word w JOIN lsi_term_map m ON m.word_id = w.word_id "
            "WHERE w.term IN (" + makeInPlaceholders(end - start) + ");";

        StmtGuard stmt(db_, sql);
        for (size_t i = start; i < end; ++i) {
            sqlite3_bind_text(stmt.get(), static_cast<int>(i - start + 1), terms[i].c_str(), -1, SQLITE_TRANSIENT);
        }
        while (sqlite3_step(stmt.get()) == SQLITE_ROW) {
            WordInfo info;
            info.word_id = sqlite3_column_int(stmt.get(), 0);
            info.term = readColumnText(stmt.get(), 1);
            info.doc_freq = sqlite3_column_int(stmt.get(), 2);
            info.mtx_row = sqlite3_column_int(stmt.get(), 3);
            result.push_back(std::move(info));
        }
    }
    return result;
}

std::vector<VsmEntry> Database::lookupVsmEntriesForTerms(const std::vector<std::string>& terms) {
    std::vector<VsmEntry> result;
    if (terms.empty()) return result;

    for (size_t start = 0; start < terms.size(); start += kSqlBindChunkSize) {
        size_t end = std::min(terms.size(), start + kSqlBindChunkSize);
        std::string sql =
            "SELECT m.doc_id, m.word_id, w.term, "
            "(SELECT COUNT(DISTINCT doc_id) FROM countword WHERE word_id = w.word_id) AS df, "
            "m.weight "
            "FROM term_doc_mtx m "
            "JOIN word w ON w.word_id = m.word_id "
            "WHERE w.term IN (" + makeInPlaceholders(end - start) + ");";

        StmtGuard stmt(db_, sql);
        for (size_t i = start; i < end; ++i) {
            sqlite3_bind_text(stmt.get(), static_cast<int>(i - start + 1), terms[i].c_str(), -1, SQLITE_TRANSIENT);
        }
        while (sqlite3_step(stmt.get()) == SQLITE_ROW) {
            VsmEntry e;
            e.doc_id = sqlite3_column_int(stmt.get(), 0);
            e.word_id = sqlite3_column_int(stmt.get(), 1);
            e.term = readColumnText(stmt.get(), 2);
            e.doc_freq = sqlite3_column_int(stmt.get(), 3);
            e.weight = sqlite3_column_double(stmt.get(), 4);
            result.push_back(std::move(e));
        }
    }
    return result;
}

std::map<matrix_col_t, doc_id_t> Database::getLsiColToDocMap() {
    std::map<matrix_col_t, doc_id_t> m;
    StmtGuard stmt(db_, "SELECT mtx_col, doc_id FROM lsi_doc_map;");
    while (sqlite3_step(stmt.get()) == SQLITE_ROW) {
        m[sqlite3_column_int(stmt.get(), 0)] = sqlite3_column_int(stmt.get(), 1);
    }
    return m;
}

std::map<matrix_row_t, std::string> Database::getLsiRowToTermMap() {
    std::map<matrix_row_t, std::string> m;
    StmtGuard stmt(db_,
        "SELECT lm.mtx_row, w.term FROM lsi_term_map lm "
        "JOIN word w ON w.word_id = lm.word_id;");
    while (sqlite3_step(stmt.get()) == SQLITE_ROW) {
        matrix_row_t row = sqlite3_column_int(stmt.get(), 0);
        m[row] = readColumnText(stmt.get(), 1);
    }
    return m;
}

std::map<matrix_col_t, DocumentRecord> Database::getLsiColToDocInfoMap() {
    std::map<matrix_col_t, DocumentRecord> m;
    StmtGuard stmt(db_,
        "SELECT lm.mtx_col, d.doc_id, d.url, d.status FROM lsi_doc_map lm "
        "JOIN document d ON d.doc_id = lm.doc_id;");
    while (sqlite3_step(stmt.get()) == SQLITE_ROW) {
        matrix_col_t col = sqlite3_column_int(stmt.get(), 0);
        m[col] = readDocumentRow(stmt.get(), 1, /*includeCacheHeaders=*/false);
    }
    return m;
}

std::map<doc_id_t, int> Database::getDocImageCounts() {
    std::map<doc_id_t, int> counts;
    StmtGuard stmt(db_,
        "SELECT di.doc_id, COUNT(DISTINCT di.img_id) FROM doc_image di "
        "JOIN image i ON i.img_id = di.img_id WHERE i.status = 1 GROUP BY di.doc_id;");
    while (sqlite3_step(stmt.get()) == SQLITE_ROW) {
        counts[sqlite3_column_int(stmt.get(), 0)] = sqlite3_column_int(stmt.get(), 1);
    }
    return counts;
}

int Database::getLsiDocCount() const {
    StmtGuard stmt(db_, "SELECT COUNT(*) FROM lsi_doc_map;");
    if (sqlite3_step(stmt.get()) == SQLITE_ROW) {
        return sqlite3_column_int(stmt.get(), 0);
    }
    return 0;
}

int Database::getLsiTermCount() const {
    StmtGuard stmt(db_, "SELECT COUNT(*) FROM lsi_term_map;");
    if (sqlite3_step(stmt.get()) == SQLITE_ROW) {
        return sqlite3_column_int(stmt.get(), 0);
    }
    return 0;
}

} // namespace wii
