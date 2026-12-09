#pragma once

#include <cstdint>

namespace wii {

// Semantic scalar types for domain identifiers, 1-based matrix coordinates,
// term weights, and similarity scores. Container types (e.g. std::map<image_id_t, VisualMatch>)
// are kept explicit at use sites so data structure semantics remain obvious.

using doc_id_t = int32_t;      // SQLite document.doc_id
using image_id_t = int32_t;    // SQLite image.img_id (also stored as 32-bit int in visual feature files)
using word_id_t = int32_t;     // SQLite word.word_id

using matrix_row_t = int32_t;  // 1-based term row index in MatrixMarket / lsi_term_map
using matrix_col_t = int32_t;  // 1-based document column index in MatrixMarket / lsi_doc_map

using term_weight_t = int;     // Accumulated HTML tag-weighted term count
using score_t = double;        // Similarity or relevance score

constexpr doc_id_t kInvalidDocId = -1;
constexpr image_id_t kInvalidImageId = -1;
constexpr word_id_t kInvalidWordId = -1;

} // namespace wii
