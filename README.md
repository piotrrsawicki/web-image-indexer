# Web Image Indexer

A Linux C++17 console and HTTP/AJAX application for crawling web pages, extracting text and images, indexing them with **Latent Semantic Indexing (LSI)** and **three Content-Based Image Retrieval (CBIR) visual descriptors**, and running hybrid text + visual image queries.

Originally ported and modernized from the legacy Windows/Borland C++Builder old project, rewritten for standard Linux Ubuntu libraries with zero GUI dependencies.

---

## Architecture Overview

```text
Seed URLs / Sitemaps
        │
        ▼
┌───────────────────┐     robots.txt / ETag / curl_multi
│   Web Crawler     │──────────────────────────────────────┐
│  & HTML Parser    │  libxml2 DOM, srcset, lazy-load,     │
│                   │  <figure>, OpenGraph, JSON-LD        │
└────────┬──────────┘                                      ▼
         │ UTF-8 tokens + tag weights            Downloaded Images (data/images/)
         ▼                                                 │
┌───────────────────┐                                      ▼
│  SQLite3 Database │                           ┌─────────────────────┐
│  (data/robot.db)  │                           │   Visual Feature    │
└────────┬──────────┘                           │  Engine (GM++)      │
         │ Smooth TF-IDF matrix                 │  • BTH (features.bth)
         ▼                                      │  • WAV (features.wht)
┌───────────────────┐                           │  • COR (features.cor)
│    LSI Engine     │                           └──────────┬──────────┘
│  • VSM (TF-IDF)   │                                      │
│  • SDD (SDDPACK)  │                                      │
│  • SVD (Eigen3)   │                                      │
└────────┬──────────┘                                      │
         │                                                 │
         └──────────────────────┬──────────────────────────┘
                                ▼
                     ┌─────────────────────┐
                     │    Query Engine     │───► CLI (text / JSON)
                     │  Additive / Mult /  │───► HTTP/AJAX Web UI (--serve)
                     │  Two-Stage Fusion   │
                     └─────────────────────┘
                                │
                                ▼
                     ┌─────────────────────┐
                     │   LSI Inspector     │───► gnuplot PNGs + HTML5 Explorer
                     │  (PCA / t-SNE)      │
                     └─────────────────────┘
```

### Project Layout

| Module | Responsibility |
|---|---|
| `src/Crawler.{h,cpp}` | Concurrent HTTP/HTTPS crawler (`libcurl` `curl_multi`), per-host throttling, conditional `ETag`/`Last-Modified` recrawl |
| `src/RobotsTxt.{h,cpp}` | RFC 9309 `robots.txt` (`Allow`/`Disallow` wildcards, `Crawl-delay`, `Sitemap`) & XML `sitemap.xml` parser |
| `src/HtmlParser.{h,cpp}` | `libxml2` HTML parser, URL resolution, modern image extraction, tag-weighted text extraction |
| `src/Tags.{h,cpp}`, `third_party/porter_stemmer/` | HTML tag weights, UTF-8 lowercasing & tokenization, English/Polish stopwords, stateless Porter Stemmer |
| `src/Database.{h,cpp}` | SQLite3 schema, parameterized prepared statements, chunked batch lookups, recrawl/retry helpers |
| `src/LsiEngine.{h,cpp}`, `third_party/sddpack/` | Smooth TF-IDF extraction, VSM, SDD (SDDPACK), dense & sparse randomized SVD (Eigen3), query folding, image-IDF ranking |
| `src/VisualFeatures.{h,cpp}` | `GraphicsMagick++` multi-format decoding and BTH, Haar Wavelet (WAV), and Color Autocorrelogram (COR) indexing & matching |
| `src/QueryEngine.{h,cpp}` | Hybrid text + visual ranking with `additive`, `multiplicative`, and `two-stage` fusion + per-modality thresholds |
| `src/LsiInspector.{h,cpp}` | Concept-space diagnostics, 2D PCA biplot, exact 2D cosine t-SNE, similarity heatmap, gnuplot PNGs, interactive HTML5 explorer |
| `src/WebServer.{h,cpp}`, `web/index.html` | Built-in POSIX HTTP/1.1 + JSON AJAX server and single-page browser query console |
| `src/Config.{h,cpp}` | Validated JSON configuration loader/saver |
| `tests/UnitTests.cpp` | Automated CTest suite covering stemming/UTF-8, config, `robots.txt`, HTML extraction, LSI/SDD/SVD, visual descriptors, and fusion |

---

## Algorithms Used

### 1. Web Crawling & Modern HTML Extraction

- **Concurrent Polite Crawling**: Fetches pages and images concurrently via `libcurl`'s `curl_multi` interface while enforcing per-host request delays (`request_delay_ms` or `Crawl-delay` from `robots.txt`), configurable download size caps (`max_download_bytes`), and HTTP redirect handling.
- **RFC 9309 `robots.txt` & Sitemaps**: Matches the longest applicable `Allow`/`Disallow` pattern (with `*` and `$` wildcards) for the configured `User-Agent`, and parses XML `<urlset>`, `<sitemapindex>`, and `<image:image><image:loc>` entries.
- **Incremental Recrawl**: Stores HTTP `ETag` and `Last-Modified` per document and sends `If-None-Match` / `If-Modified-Since` on `--recrawl` (handling `304 Not Modified`).
- **Modern HTML5 Image Discovery (`libxml2`)**:
  - Parses `<base href>`, `<img>` (`src`, `srcset`, `data-src`, `data-srcset`, `data-original`, `data-lazy-src`, etc.), selecting the highest-resolution `srcset` candidate (safely handling commas inside CDN URLs).
  - Extracts `<picture><source>`, `<link rel="preload" as="image">`, OpenGraph/Twitter meta tags (`og:image`, `twitter:image`), and JSON-LD (`<script type="application/ld+json">`).
  - Links `<figure>` / `<figcaption>` captions to each image's `alt_text` and deduplicates thumbnail links wrapping full-resolution images (`<a href="full.jpg"><img src="thumb.jpg"></a>`).
- **Tag-Weighted Text Extraction**: Assigns higher weights to semantically important HTML elements (e.g., `<img alt>` = 7, `<h1>`/`<title>` = 6, `<h2>`/`<figcaption>` = 5, `<h3>` = 4, `<b>`/`<em>`/`<i>` = 3, `<a>` = 2, body text = 1; skips `<script>`/`<style>`/`<noscript>`).

---

### 2. Text Preprocessing, VSM, & Latent Semantic Indexing (LSI)

#### Tokenization & Normalization
- Decodes UTF-8 code points, lowercases Latin/Polish/European/Cyrillic characters, and filters tokens shorter than 3 characters or longer than 200 characters.
- Removes configurable English and/or Polish stopwords.
- Applies the **Porter Stemmer** to pure-ASCII English words while keeping non-ASCII words (e.g., Polish diacritics) intact.

#### Smooth TF-IDF Term-Document Matrix
For term $t$ in document $d$ across $N$ indexed documents with document frequency $\text{df}_t$:

$$w_{t,d} = \text{tf}_{t,d} \cdot \left(\log_{10}\!\left(\frac{N}{\text{df}_t}\right) + 1\right)$$

Each document column is $L_2$-normalized ($\hat{w}_{t,d} = w_{t,d} / \|w_{\cdot,d}\|_2$) and exported both to SQLite (`term_doc_mtx`) and in MatrixMarket coordinate format (`termdoc.mtx`).

#### Vector Space Model (VSM)
Queries are tokenized, weighted by smooth TF-IDF, $L_2$-normalized, and scored against every document via exact cosine similarity:

$$\text{sim}_{\text{VSM}}(q, d) = \sum_{t \in q} \hat{q}_t \cdot \hat{w}_{t,d}$$

#### Latent Semantic Indexing (LSI)
Approximates the $m \times n$ normalized term-document matrix $A$ in a $k$-dimensional latent concept space ($A \approx X D Y^T$) using one of two selectable decompositions (`lsi.method`):

1. **Semidiscrete Decomposition (`sdd`, via SDDPACK)**:
   - Factorizes $A \approx X_k D_k Y_k^T$ where $X_k \in \{-1, 0, +1\}^{m \times k}$, $Y_k \in \{-1, 0, +1\}^{n \times k}$, and $D_k \in \mathbb{R}^{k \times k}$ is diagonal.
   - Extremely compact storage and fast discrete projections, faithful to Kolda & O'Leary (1998) and the original project.
2. **Truncated Singular Value Decomposition (`svd`, via Eigen3)**:
   - Factorizes $A \approx U_k \Sigma_k V_k^T$ with orthonormal term/document basis matrices.
   - Automatically selects **dense `Eigen::BDCSVD`** for small/medium matrices ($m \cdot n \le 2 \times 10^6$) and **Sparse Randomized SVD** (Halko–Martinsson–Tropp 2011 with $q=2$ power iterations on `Eigen::SparseMatrix`) for large corpora.

**Query Folding**: A TF-IDF query vector $q \in \mathbb{R}^m$ is projected into concept space via $\hat{q}_k = \frac{X_k^T q}{\|X_k^T q\|_2}$ and compared against $L_2$-normalized document rows of $Y_k D_k$ using cosine similarity.

#### Document-to-Image Mapping & Specificity Weighting
Images appearing on many pages (site logos, sidebar icons, social buttons) otherwise inherit the highest document score on every query. Each candidate image $i$ therefore receives:
- Best matching document score $s_{\text{doc}}(i) = \max_{d \ni i} s(q, d)$, recording `bestDocId` for accurate source-page attribution.
- **Image-IDF specificity factor** based on total pages $f_i$ linking to image $i$:
  $$\text{spec}(i) = \frac{1}{1 + \log_2(f_i)}$$
- **Per-image metadata bonus** matching stemmed query terms against the image's `alt_text` (+0.20), filename (+0.12), and URL directory path (+0.05), scaled by $\text{spec}(i)$:
  $$S_{\text{text}}(i) = \min\!\Big(1,\; s_{\text{doc}}(i)\cdot \text{spec}(i) + \text{bonus}_{\text{meta}}(i)\Big)$$

---

### 3. Visual Feature Descriptors (CBIR)

All downloaded images are decoded once via `GraphicsMagick++` (JPEG, PNG, GIF, BMP, WebP, TIFF, etc.), alpha-composited onto a white background so transparent PNG/GIF pixels do not skew dark color bins, and indexed in a single pass into three compact binary files:

#### A. Binary Tile Histogram (`BTH` → `features.bth`, magic `WIIBTH01`)
- Resizes the image to **256×256** and divides it into an **8×8 spatial grid** (64 tiles of 32×32 pixels).
- Quantizes every pixel in HSV space into **29 perceptual color bins**: black ($V < 25$), white ($V > 75, S < 20$), 9 bright chromatic hues ($V \ge 75, S \ge 20$), 9 saturated mid-value hues ($S > 50$), and 9 desaturated mid-value hues ($S \le 50$).
- Sets a bit to `1` if the bin exceeds **4%** of the tile's pixels, producing a tightly packed **1,856-bit (232-byte)** spatial-color signature.
- **Three selectable similarity metrics** (`visual.bth_metric` / `--bth-metric`):
  - `jaccard` (default): $\frac{|A \cap B|}{|A \cup B|}$ (Tanimoto / Jaccard index on active bits)
  - `standard`: $\frac{1}{1 + d_H(A, B)}$ where $d_H$ is Hamming distance
  - `modified`: $\frac{1}{1 + 341 \cdot \frac{d_H(A, B)}{\text{popcount}(A) + \text{popcount}(B)}}$ (bit-density normalized Hamming)

#### B. 2D Haar Wavelet Signature (`WAV` → `features.wht`, magic `WIIWHT01`)
- Inspired by Jacobs, Finkelstein & Salesin (*Fast Multiresolution Image Querying*, SIGGRAPH 1995)
- Resizes the image to **128×128** and converts to **YIQ** luminance/chrominance (default, `visual.wavelet_color_space = "yiq"`) or **RGB** (`"rgb"`).
- Applies a **7-level orthonormal 2D Haar wavelet transform** ($1/\sqrt{2}$ per step along rows and columns) per channel.
- Retains the normalized DC average plus the **top 40 largest-magnitude AC coefficients** per channel, sorted by linear index `y * 128 + x` and stored as `(uint16_t pos, int8_t sign)` (**376 bytes/image**).
- **Similarity**: Merges the two sorted 40-element lists in $O(40)$ per channel, combining DC average closeness $\frac{1}{1 + 3|\mu_a - \mu_b|}$ (35%) and signed wavelet overlap $\max\!\left(0, \frac{2\cdot n_{\text{same}} - n_{\text{opp}}}{n_a + n_b}\right)$ (65%), weighted `0.50 Y + 0.25 I + 0.25 Q` (or uniform in RGB). Captures global layout and edge structure.

#### C. Color Autocorrelogram (`COR` → `features.cor`, magic `WIICOR01`)
- Implements the Huang et al. (CVPR 1997) autocorrelogram
- Resizes to **128×128** and quantizes RGB to **64 colors** (2 bits/channel: `4×4×4`).
- For each Chebyshev ($L_\infty$) ring distance $d \in \{1, 3, 5, 7\}$, computes the exact empirical conditional probability that a pixel at distance $d$ from a pixel of color $c$ has the same color $c$:
  $$\gamma_c^{(d)} = \Pr\!\Big[I(p_2) = c \;\Big|\; I(p_1) = c,\; \|p_1 - p_2\|_\infty = d\Big] \in [0, 1]$$
- Produces a **256-float (1,024-byte)** vector per image, compared via $L_1$ Bray–Curtis similarity:

$$\text{sim}_{\text{COR}}(a, b) = 1 - \frac{\sum_{k=0}^{255} |a_k - b_k|}{\sum_{k=0}^{255} (a_k + b_k)}$$

- Captures color texture and spatial coherence while remaining largely invariant to shifts, crops, and rotations.

#### Banner & Icon Filtering
Images whose aspect ratio $w/h$ lies outside `[min_aspect_ratio, max_aspect_ratio]` (default `[0.3, 3.0]`) or whose pixel area $$w \cdot h < \text{minmass}$$ (default `10,000` px²) can be filtered both at index time and at query time (`--filter-icons` / `--include-all-images`).

---

### 4. Multi-Modal Query Fusion & Thresholding

1. **Per-Modality Noise Thresholds**: Individual scores below `text_threshold`, `bth_threshold`, `wav_threshold`, or `cor_threshold` are zeroed before fusion.
2. **Combined Visual Score**: Normalized weighted blend of whichever visual descriptors are active and indexed:
   $$S_{\text{vis}} = \frac{w_{\text{bth}} S_{\text{bth}} + w_{\text{wav}} S_{\text{wav}} + w_{\text{cor}} S_{\text{cor}}}{w_{\text{bth}} + w_{\text{wav}} + w_{\text{cor}}}$$
3. **Text + Visual Fusion Modes** (`query.fusion_mode` / `--fusion`):
   - `additive` (default): $S = \frac{w_{\text{text}} S_{\text{text}} + w_{\text{vis}} S_{\text{vis}}}{w_{\text{text}} + w_{\text{vis}}}$
   - `multiplicative`: $S = S_{\text{text}} \cdot S_{\text{vis}}$ (forces candidates to match *both* modalities)
   - `two-stage`: Filters candidates to $S_{\text{text}} > 0$ (after `text_threshold`), then ranks them purely by $S_{\text{vis}}$

---

### 5. LSI Concept Space Inspection (`inspect` Mode)

`LsiInspector` analyzes the decomposed LSI matrices ($X_k, D_k, Y_k$) and produces:
- **`concepts.txt`**: Ranked top terms and top documents per latent concept (both positive and negative poles).
- **Scree plot (`scree.png`)**: Concept singular values / SDD weights and cumulative energy.
- **2D PCA Biplot (`biplot_2d.png`)**: Projects $L_2$-normalized document vectors and top terms onto the leading 2 principal components via Eigen3.
- **2D t-SNE Map (`tsne_2d.png`)**: Exact 2D t-SNE on pairwise cosine distances in concept space (binary-search perplexity calibration, early exaggeration, momentum gradient descent).
- **Cosine Similarity Heatmap (`similarity_heatmap.png`)**: Pairwise document-document similarity matrix in concept space.
- **Interactive HTML5 Explorer (`lsi_explorer.html`)**: Self-contained offline canvas viewer with pan/zoom, PCA ↔ t-SNE toggle, hover tooltips, term search, and concept inspector.

---

## Dependencies (Ubuntu)

- `g++` (C++17), `cmake`, `pkg-config`
- `libcurl4-openssl-dev` (`libcurl`) — HTTP/HTTPS crawling & downloads
- `libxml2-dev` (`libxml-2.0`) — HTML/XML DOM parsing & URI resolution
- `libsqlite3-dev` (`sqlite3`) — SQLite3 database storage
- `libjsoncpp-dev` (`jsoncpp`) — JSON config, JSON-LD parsing, CLI & Web API JSON
- `libgraphicsmagick++1-dev` (`GraphicsMagick++`) — Multi-format image decoding & resizing
- `libeigen3-dev` (`eigen3`) — Dense & sparse randomized SVD, PCA, and t-SNE
- `gnuplot` *(optional)* — Rendering PNG diagrams in `inspect` mode

```bash
sudo apt install g++ cmake pkg-config libcurl4-openssl-dev libxml2-dev \
  libsqlite3-dev libjsoncpp-dev libgraphicsmagick++1-dev libeigen3-dev gnuplot
```

---

## Build & Test

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j$(nproc)
ctest --test-dir build --output-on-failure
```

The resulting binary is `./build/web-image-indexer`.

---

## Configuration (`config.json`)

Generate a default config with `./build/web-image-indexer --config config.json init-config`. Key settings:

- `images_dir`: directory where downloaded images are saved (`data/images`)
- `database_path`: SQLite3 database file (`data/robot.db`)
- `lsi`:
  - `method`: `"sdd"` (SDDPACK) or `"svd"` (Eigen3 Truncated/Randomized SVD)
  - `matrix_path` (`data/termdoc.mtx`), `representation_path` (`data/termdoc.sdd`), `concepts` (`100`)
  - `sdd_accuracy`, `sdd_tolerance`, `sdd_max_inner_its`, `sdd_yinit`
- `visual`:
  - `features_path` (`data/features.bth`), `wavelet_features_path` (`data/features.wht`), `correlogram_features_path` (`data/features.cor`)
  - `bth_metric`: `"jaccard"`, `"modified"`, or `"standard"`
  - `wavelet_color_space`: `"yiq"` or `"rgb"`
  - `min_aspect_ratio`, `max_aspect_ratio`, `min_mass`, `filter_banners_and_icons`
- `crawler`: `seed_urls`, `max_pages`, `max_images`, `concurrency`, `request_delay_ms`, `timeout_seconds`, `max_download_bytes`, `user_agent`, `same_domain_only`, `respect_robots_txt`, `use_sitemaps`, `use_english_stopwords`, `use_polish_stopwords`, `build_index_after_crawl`
- `query`:
  - `top_k`, `text_method` (`"lsi"` or `"vsm"`), `fusion_mode` (`"additive"`, `"multiplicative"`, or `"two-stage"`)
  - `text_weight`, `visual_weight`, `bth_weight`, `wav_weight`, `cor_weight`
  - `text_threshold`, `bth_threshold`, `wav_threshold`, `cor_threshold`

---

## Usage

### 1. Crawl mode (crawl + extract + build BTH/WAV/COR & LSI indices)

```bash
./build/web-image-indexer --config config.json crawl \
  --seed https://example.com/ --max-pages 50 --max-images 200 --concurrency 4 --same-domain
```

Useful crawl flags:
- `--retry-failed` — retry previously failed (`status = 2`) documents and images
- `--recrawl` — re-check all documents using cached `ETag` / `Last-Modified` headers
- `--no-robots`, `--no-sitemaps`, `--no-index`

### 2. Index mode (rebuild visual & LSI indices without re-crawling)

```bash
./build/web-image-indexer --config config.json index
```

### 3. Query mode (CLI)

```bash
# Textual LSI or VSM query
./build/web-image-indexer --config config.json query --text "IBM thyratron" --method lsi --top-k 10
./build/web-image-indexer --config config.json query --text "IBM thyratron" --method vsm --top-k 10

# Visual query combining BTH + Haar Wavelet (WAV) + Color Autocorrelogram (COR)
./build/web-image-indexer --config config.json query --image data/images/aaaate.jpg --top-k 10

# Pure Haar Wavelet visual search
./build/web-image-indexer --config config.json query --image data/images/aaaate.jpg \
  --bth-weight 0 --wav-weight 1 --cor-weight 0

# Two-stage hybrid search (filter by text, then rank visually)
./build/web-image-indexer --config config.json query --text "IBM" --image data/images/aaaate.jpg \
  --fusion two-stage --top-k 10

# Multiplicative fusion with modified BTH metric & score thresholds, JSON output
./build/web-image-indexer --config config.json query --text "IBM" --image data/images/aaaate.jpg \
  --fusion multiplicative --bth-metric modified --text-threshold 0.1 --json
```

### 4. Interactive Web UI (`query --serve`)

Start the built-in zero-dependency HTTP/AJAX server:

```bash
./build/web-image-indexer --config config.json query --serve --host 127.0.0.1 --port 8080
```

Open `http://127.0.0.1:8080/` in your browser to search by text (LSI/VSM), drag-and-drop an example image, click **"Find Similar"** on any result, switch fusion modes (`additive`, `multiplicative`, `two-stage`), tune `BTH` / `WAV` / `COR` weights and thresholds, and inspect full-resolution previews.

HTTP endpoints exposed by `--serve`:
- `GET /` — Static AJAX web console (`web/index.html`)
- `GET /api/info` — Corpus statistics, active LSI model, available visual indices (`BTH`/`WAV`/`COR`), and defaults
- `GET /api/query` / `POST /api/query` — JSON query API supporting `text`, `method`, `fusion_mode`, `bth_metric`, `top_k`, weights, thresholds, `filter_icons`, `similar_to_img_id`, and `image_base64`
- `GET /images/<filename>` — Indexed image files (path-traversal protected)
- `GET /inspect/<filename>` — Generated LSI inspection artifacts (including `lsi_explorer.html`)

### 5. Inspect mode (LSI concept-space visualization)

```bash
./build/web-image-indexer --config config.json inspect --out-dir data/inspect --top-terms 40 --top-concepts 15
```

---

## License

This project is licensed under the **GNU General Public License v2.0 or later (`GPL-2.0-or-later`)** — see [LICENSE](LICENSE) for the full text.

Bundled third-party code (see [third_party/NOTICE](third_party/NOTICE) for full origin and license details):
- `third_party/sddpack/` (SDDPACK by Tamara G. Kolda and Dianne P. O'Leary) — `GPL-2.0-or-later`.
- `third_party/porter_stemmer/` (Canonical Porter Stemmer by Martin F. Porter) — free for any purpose ("never more restrictive than the BSD License").
