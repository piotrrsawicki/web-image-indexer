#include "LsiInspector.h"
#include "HtmlParser.h"

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <numeric>
#include <random>
#include <sstream>
#include <sys/wait.h>
#include <unistd.h>

#include <Eigen/Dense>
#include <json/json.h>

namespace fs = std::filesystem;

namespace wii {

namespace {

struct ConceptInfo {
    int originalIndex = 0; // 0-based column in LSI matrices
    double weight = 0.0;   // D[c]
    double absWeight = 0.0;
    double energyPct = 0.0;
    double cumEnergyPct = 0.0;
    std::vector<std::pair<std::string, score_t>> topPosTerms;
    std::vector<std::pair<std::string, score_t>> topNegTerms;
    std::vector<std::pair<std::string, score_t>> topDocs;
};

struct DocNode {
    int docIndex = 0; // 0-based row index into Adoc
    doc_id_t docId = kInvalidDocId;
    std::string url;
    std::string label;
    int imageCount = 0;
    double pcaX = 0.0, pcaY = 0.0;
    double tsneX = 0.0, tsneY = 0.0;
    std::vector<std::pair<int, score_t>> topNeighbors; // (docIndex, cosineSim)
    std::vector<std::pair<std::string, score_t>> topTerms;
};

struct TermNode {
    int termIndex = 0; // 0-based row index into X
    std::string term;
    double norm = 0.0;
    double pcaX = 0.0, pcaY = 0.0;
    double tsneX = 0.0, tsneY = 0.0;
    std::vector<std::pair<int, score_t>> topDocs; // (docIndex, cosineSim)
};

std::string escapeGnuplotString(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (char c : s) {
        if (c == '"' || c == '\\') {
            out.push_back('\\');
        }
        if (c == '\n' || c == '\r' || c == '\t') {
            out.push_back(' ');
        } else {
            out.push_back(c);
        }
    }
    return out;
}

// Exact t-SNE (van der Maaten & Hinton, 2008) on a symmetric pairwise distance matrix D (N x N).
// Returns an N x 2 matrix of 2D coordinates.
Eigen::MatrixXd computeExactTsne2D(const Eigen::MatrixXd& distMat,
                                   double targetPerplexity,
                                   int maxIterations) {
    const int n = static_cast<int>(distMat.rows());
    Eigen::MatrixXd Y = Eigen::MatrixXd::Zero(n, 2);
    if (n <= 1) return Y;
    if (n == 2) {
        Y(0, 0) = -1.0;
        Y(1, 0) = 1.0;
        return Y;
    }

    double perp = std::clamp(targetPerplexity, 2.0, std::max(2.0, static_cast<double>(n - 1) / 3.0));
    double targetEntropy = std::log(perp);

    // 1. Compute conditional probabilities P(j|i) via binary search on beta = 1/(2*sigma^2)
    Eigen::MatrixXd P = Eigen::MatrixXd::Zero(n, n);
    Eigen::MatrixXd distSq = distMat.array().square();

    for (int i = 0; i < n; ++i) {
        double betaMin = 0.0;
        double betaMax = 1e12;
        double beta = 1.0;

        Eigen::VectorXd pRow = Eigen::VectorXd::Zero(n);
        for (int iter = 0; iter < 50; ++iter) {
            double sumP = 0.0;
            for (int j = 0; j < n; ++j) {
                if (j == i) {
                    pRow(j) = 0.0;
                    continue;
                }
                double val = std::exp(-distSq(i, j) * beta);
                pRow(j) = val;
                sumP += val;
            }
            if (sumP < 1e-12) {
                sumP = 1e-12;
            }
            double H = 0.0;
            for (int j = 0; j < n; ++j) {
                if (j == i) continue;
                pRow(j) /= sumP;
                if (pRow(j) > 1e-12) {
                    H -= pRow(j) * std::log(pRow(j));
                }
            }
            double diff = H - targetEntropy;
            if (std::abs(diff) < 1e-5) break;
            if (diff > 0.0) {
                betaMin = beta;
                beta = (betaMax >= 1e11) ? (beta * 2.0) : (0.5 * (beta + betaMax));
            } else {
                betaMax = beta;
                beta = 0.5 * (beta + betaMin);
            }
        }
        P.row(i) = pRow.transpose();
    }

    // Symmetrize P and apply early exaggeration (4x for first 100 iters)
    P = (P + P.transpose()) / (2.0 * static_cast<double>(n));
    P = P.cwiseMax(1e-12);
    for (int i = 0; i < n; ++i) P(i, i) = 0.0;

    // Deterministic small Gaussian initialization
    std::mt19937 rng(42);
    std::normal_distribution<double> normal(0.0, 1e-2);
    for (int i = 0; i < n; ++i) {
        Y(i, 0) = normal(rng);
        Y(i, 1) = normal(rng);
    }

    Eigen::MatrixXd dY = Eigen::MatrixXd::Zero(n, 2);
    Eigen::MatrixXd iY = Eigen::MatrixXd::Zero(n, 2);
    Eigen::MatrixXd gains = Eigen::MatrixXd::Ones(n, 2);

    const double lr = (n < 50) ? 100.0 : 200.0;
    const double minGain = 0.01;
    const int exagIters = std::min(100, maxIterations / 3);

    Eigen::MatrixXd Pwork = P * 4.0;
    Eigen::MatrixXd num(n, n);

    for (int iter = 0; iter < maxIterations; ++iter) {
        if (iter == exagIters) {
            Pwork = P;
        }
        double momentum = (iter < 150) ? 0.5 : 0.8;

        // Pairwise squared Euclidean distances in 2D
        double sumNum = 0.0;
        for (int i = 0; i < n; ++i) {
            num(i, i) = 0.0;
            for (int j = i + 1; j < n; ++j) {
                double dx = Y(i, 0) - Y(j, 0);
                double dy = Y(i, 1) - Y(j, 1);
                double inv = 1.0 / (1.0 + dx * dx + dy * dy);
                num(i, j) = inv;
                num(j, i) = inv;
                sumNum += 2.0 * inv;
            }
        }
        if (sumNum < 1e-12) sumNum = 1e-12;

        // Gradient computation
        dY.setZero();
        for (int i = 0; i < n; ++i) {
            double gx = 0.0;
            double gy = 0.0;
            for (int j = 0; j < n; ++j) {
                if (i == j) continue;
                double qij = std::max(num(i, j) / sumNum, 1e-12);
                double mult = 4.0 * (Pwork(i, j) - qij) * num(i, j);
                gx += mult * (Y(i, 0) - Y(j, 0));
                gy += mult * (Y(i, 1) - Y(j, 1));
            }
            dY(i, 0) = gx;
            dY(i, 1) = gy;
        }

        // Adaptive gains + momentum update
        for (int i = 0; i < n; ++i) {
            for (int d = 0; d < 2; ++d) {
                bool sameSign = ((dY(i, d) > 0.0) == (iY(i, d) > 0.0));
                gains(i, d) = sameSign ? std::max(minGain, gains(i, d) * 0.8) : (gains(i, d) + 0.2);
                iY(i, d) = momentum * iY(i, d) - lr * gains(i, d) * dY(i, d);
                Y(i, d) += iY(i, d);
            }
        }

        // Re-center to zero mean
        Eigen::RowVector2d mean = Y.colwise().mean();
        Y.rowwise() -= mean;
    }

    return Y;
}

// Greedy nearest-neighbor seriation to cluster similar documents together in the similarity heatmap.
std::vector<int> seriateBySimilarity(const Eigen::MatrixXd& simMat) {
    const int n = static_cast<int>(simMat.rows());
    std::vector<int> order;
    if (n == 0) return order;
    order.reserve(static_cast<size_t>(n));

    std::vector<bool> used(static_cast<size_t>(n), false);

    // Start from document with highest total similarity to others
    int startIdx = 0;
    double bestSum = -1e9;
    for (int i = 0; i < n; ++i) {
        double s = simMat.row(i).sum();
        if (s > bestSum) {
            bestSum = s;
            startIdx = i;
        }
    }

    int cur = startIdx;
    order.push_back(cur);
    used[static_cast<size_t>(cur)] = true;

    for (int step = 1; step < n; ++step) {
        int nextIdx = -1;
        double bestSim = -1e9;
        for (int j = 0; j < n; ++j) {
            if (used[static_cast<size_t>(j)]) continue;
            if (simMat(cur, j) > bestSim) {
                bestSim = simMat(cur, j);
                nextIdx = j;
            }
        }
        if (nextIdx < 0) break;
        order.push_back(nextIdx);
        used[static_cast<size_t>(nextIdx)] = true;
        cur = nextIdx;
    }
    return order;
}

void writeInteractiveHtml(const fs::path& htmlPath,
                          const std::string& format,
                          int numDocs,
                          int numTerms,
                          int numConcepts,
                          double pc1VarPct,
                          double pc2VarPct,
                          const std::vector<ConceptInfo>& concepts,
                          const std::vector<DocNode>& docs,
                          const std::vector<TermNode>& terms,
                          const std::vector<int>& simOrder,
                          const Eigen::MatrixXd& simMat) {
    Json::Value payload;
    payload["format"] = format;
    payload["num_docs"] = numDocs;
    payload["num_terms"] = numTerms;
    payload["num_concepts"] = numConcepts;
    payload["pc1_var_pct"] = pc1VarPct;
    payload["pc2_var_pct"] = pc2VarPct;

    Json::Value docsArr(Json::arrayValue);
    for (const auto& d : docs) {
        Json::Value o;
        o["doc_id"] = d.docId;
        o["label"] = d.label;
        o["url"] = d.url;
        o["images"] = d.imageCount;
        o["pca_x"] = d.pcaX;
        o["pca_y"] = d.pcaY;
        o["tsne_x"] = d.tsneX;
        o["tsne_y"] = d.tsneY;
        Json::Value nbrs(Json::arrayValue);
        for (const auto& [idx, sc] : d.topNeighbors) {
            Json::Value nb;
            nb["label"] = docs[static_cast<size_t>(idx)].label;
            nb["score"] = sc;
            nbrs.append(nb);
        }
        o["neighbors"] = nbrs;
        Json::Value tt(Json::arrayValue);
        for (const auto& [term, sc] : d.topTerms) {
            Json::Value tv;
            tv["term"] = term;
            tv["score"] = sc;
            tt.append(tv);
        }
        o["top_terms"] = tt;
        docsArr.append(o);
    }
    payload["docs"] = docsArr;

    Json::Value termsArr(Json::arrayValue);
    for (const auto& t : terms) {
        Json::Value o;
        o["term"] = t.term;
        o["norm"] = t.norm;
        o["pca_x"] = t.pcaX;
        o["pca_y"] = t.pcaY;
        o["tsne_x"] = t.tsneX;
        o["tsne_y"] = t.tsneY;
        Json::Value td(Json::arrayValue);
        for (const auto& [dIdx, sc] : t.topDocs) {
            Json::Value dv;
            dv["label"] = docs[static_cast<size_t>(dIdx)].label;
            dv["score"] = sc;
            td.append(dv);
        }
        o["top_docs"] = td;
        termsArr.append(o);
    }
    payload["terms"] = termsArr;

    Json::Value conceptsArr(Json::arrayValue);
    for (const auto& c : concepts) {
        Json::Value o;
        o["index"] = c.originalIndex + 1;
        o["weight"] = c.weight;
        o["abs_weight"] = c.absWeight;
        o["energy_pct"] = c.energyPct;
        o["cum_energy_pct"] = c.cumEnergyPct;
        Json::Value posT(Json::arrayValue), negT(Json::arrayValue), topD(Json::arrayValue);
        for (const auto& [w, v] : c.topPosTerms) {
            Json::Value p; p["term"] = w; p["val"] = v; posT.append(p);
        }
        for (const auto& [w, v] : c.topNegTerms) {
            Json::Value p; p["term"] = w; p["val"] = v; negT.append(p);
        }
        for (const auto& [lbl, v] : c.topDocs) {
            Json::Value p; p["label"] = lbl; p["val"] = v; topD.append(p);
        }
        o["pos_terms"] = posT;
        o["neg_terms"] = negT;
        o["top_docs"] = topD;
        conceptsArr.append(o);
    }
    payload["concepts"] = conceptsArr;

    // Limit heatmap matrix in HTML to at most 80 docs to keep file size compact
    int hmN = std::min(static_cast<int>(simOrder.size()), 80);
    Json::Value hmLabels(Json::arrayValue);
    Json::Value hmValues(Json::arrayValue);
    for (int i = 0; i < hmN; ++i) {
        hmLabels.append(docs[static_cast<size_t>(simOrder[static_cast<size_t>(i)])].label);
        Json::Value row(Json::arrayValue);
        for (int j = 0; j < hmN; ++j) {
            double val = simMat(simOrder[static_cast<size_t>(i)], simOrder[static_cast<size_t>(j)]);
            row.append(std::round(val * 1000.0) / 1000.0);
        }
        hmValues.append(row);
    }
    payload["heatmap_labels"] = hmLabels;
    payload["heatmap_values"] = hmValues;

    Json::StreamWriterBuilder writer;
    writer["indentation"] = "";
    std::string rawJson = Json::writeString(writer, payload);

    // Escape sequences that could prematurely terminate <script> in HTML
    std::string jsonStr;
    jsonStr.reserve(rawJson.size() + 32);
    for (size_t i = 0; i < rawJson.size(); ++i) {
        if (rawJson[i] == '<') {
            jsonStr += "\\u003c";
        } else if (rawJson[i] == '>') {
            jsonStr += "\\u003e";
        } else if (rawJson[i] == '&') {
            jsonStr += "\\u0026";
        } else {
            jsonStr.push_back(rawJson[i]);
        }
    }

    std::ofstream out(htmlPath);
    out << R"HTML(<!DOCTYPE html>
<html lang="en">
<head>
<meta charset="UTF-8">
<meta name="viewport" content="width=device-width, initial-scale=1.0">
<title>LSI Concept Space Explorer</title>
<style>
  :root {
    --bg: #0f172a; --panel: #1e293b; --border: #334155;
    --text: #e2e8f0; --muted: #94a3b8; --doc: #38bdf8; --term: #f97316;
    --accent: #a78bfa; --hi: #facc15;
  }
  * { box-sizing: border-box; margin: 0; padding: 0; }
  body { font-family: system-ui, -apple-system, Segoe UI, Roboto, sans-serif; background: var(--bg); color: var(--text); height: 100vh; display: flex; flex-direction: column; overflow: hidden; }
  header { display: flex; align-items: center; justify-content: space-between; padding: 10px 18px; background: var(--panel); border-bottom: 1px solid var(--border); gap: 16px; flex-wrap: wrap; }
  header h1 { font-size: 16px; font-weight: 600; display: flex; align-items: center; gap: 8px; }
  .badge { font-size: 11px; padding: 2px 8px; border-radius: 999px; background: #312e81; color: #c7d2fe; text-transform: uppercase; letter-spacing: 0.05em; }
  .tabs { display: flex; gap: 6px; }
  .tab { padding: 6px 12px; border-radius: 6px; border: 1px solid var(--border); background: transparent; color: var(--text); cursor: pointer; font-size: 13px; }
  .tab.active { background: #2563eb; border-color: #3b82f6; color: #fff; }
  .controls { display: flex; align-items: center; gap: 10px; font-size: 13px; flex-wrap: wrap; }
  .controls input[type="text"] { background: var(--bg); border: 1px solid var(--border); color: var(--text); padding: 5px 10px; border-radius: 6px; width: 190px; font-size: 13px; }
  .controls label { display: flex; align-items: center; gap: 4px; color: var(--muted); cursor: pointer; }
  .btn { padding: 5px 10px; border-radius: 6px; border: 1px solid var(--border); background: var(--bg); color: var(--text); cursor: pointer; font-size: 12px; }
  .btn:hover { border-color: var(--doc); }
  main { flex: 1; display: flex; min-height: 0; position: relative; }
  .stage { flex: 1; position: relative; overflow: hidden; display: flex; align-items: center; justify-content: center; }
  canvas { display: block; width: 100%; height: 100%; cursor: grab; }
  canvas:active { cursor: grabbing; }
  aside { width: 340px; background: var(--panel); border-left: 1px solid var(--border); padding: 14px; overflow-y: auto; font-size: 13px; }
  aside h2 { font-size: 14px; margin-bottom: 8px; color: #f8fafc; }
  aside .sub { color: var(--muted); font-size: 12px; margin-bottom: 10px; word-break: break-all; }
  aside .sec { margin-top: 12px; padding-top: 10px; border-top: 1px solid var(--border); }
  aside .sec h3 { font-size: 12px; text-transform: uppercase; color: var(--muted); margin-bottom: 6px; letter-spacing: 0.04em; }
  .pill-list { display: flex; flex-wrap: wrap; gap: 5px; }
  .pill { font-size: 12px; padding: 2px 7px; border-radius: 5px; background: #0f172a; border: 1px solid var(--border); }
  .pill.pos { border-color: #0ea5e9; color: #7dd3fc; }
  .pill.neg { border-color: #f43f5e; color: #fda4af; }
  .row-item { display: flex; justify-content: space-between; padding: 3px 0; gap: 8px; font-size: 12px; border-bottom: 1px dashed rgba(148,163,184,0.12); }
  .row-item span:first-child { overflow: hidden; text-overflow: ellipsis; white-space: nowrap; }
  .row-item span:last-child { color: var(--muted); font-variant-numeric: tabular-nums; flex-shrink: 0; }
  .legend { position: absolute; bottom: 12px; left: 14px; background: rgba(15,23,42,0.85); border: 1px solid var(--border); border-radius: 8px; padding: 8px 12px; font-size: 12px; display: flex; gap: 14px; pointer-events: none; }
  .dot { display: inline-block; width: 10px; height: 10px; border-radius: 50%; margin-right: 5px; vertical-align: middle; }
  .concepts-view { width: 100%; height: 100%; overflow-y: auto; padding: 18px; display: none; }
  .concept-grid { display: grid; grid-template-columns: repeat(auto-fill, minmax(320px, 1fr)); gap: 14px; margin-top: 14px; }
  .card { background: var(--panel); border: 1px solid var(--border); border-radius: 8px; padding: 12px; }
  .card-hdr { display: flex; justify-content: space-between; margin-bottom: 8px; font-weight: 600; font-size: 13px; }
  .bar-bg { height: 6px; background: var(--bg); border-radius: 3px; overflow: hidden; margin-bottom: 10px; }
  .bar-fill { height: 100%; background: linear-gradient(90deg, #38bdf8, #a78bfa); }
  .tooltip { position: absolute; pointer-events: none; background: rgba(15,23,42,0.95); border: 1px solid var(--border); padding: 6px 10px; border-radius: 6px; font-size: 12px; display: none; max-width: 320px; z-index: 20; }
  a { color: var(--doc); text-decoration: none; }
  a:hover { text-decoration: underline; }
</style>
</head>
<body>
<header>
  <h1>LSI Concept Space Explorer <span class="badge" id="metaBadge"></span></h1>
  <div class="tabs">
    <button class="tab active" data-view="tsne">t-SNE Map</button>
    <button class="tab" data-view="pca">PCA Biplot</button>
    <button class="tab" data-view="heatmap">Similarity Heatmap</button>
    <button class="tab" data-view="concepts">Concepts &amp; Scree</button>
  </div>
  <div class="controls" id="scatterControls">
    <input type="text" id="searchBox" placeholder="Highlight docs / terms...">
    <label><input type="checkbox" id="chkDocs" checked> Docs</label>
    <label><input type="checkbox" id="chkTerms" checked> Terms</label>
    <label><input type="checkbox" id="chkLabels" checked> Labels</label>
    <button class="btn" id="btnReset">Reset View</button>
  </div>
</header>
<main>
  <div class="stage" id="canvasStage">
    <canvas id="plotCanvas"></canvas>
    <div class="legend" id="plotLegend">
      <span><i class="dot" style="background:var(--doc)"></i>Document</span>
      <span><i class="dot" style="background:var(--term)"></i>Top Term</span>
      <span><i class="dot" style="background:var(--hi)"></i>Search / Selected</span>
    </div>
    <div class="tooltip" id="tooltip"></div>
  </div>
  <div class="concepts-view" id="conceptsView"></div>
  <aside id="inspector">
    <h2>Inspector</h2>
    <div class="sub" id="summaryMeta"></div>
    <p style="color:var(--muted);font-size:12px;">Hover or click any document or term on the map to inspect its LSI coordinates, nearest neighbors, and top associated terms. Scroll to zoom, drag to pan.</p>
    <div id="selectionDetails"></div>
  </aside>
</main>
<script>
const DATA = )HTML" << jsonStr << R"HTML(;

document.getElementById('metaBadge').textContent = `${DATA.format} | k=${DATA.num_concepts}`;
document.getElementById('summaryMeta').textContent =
  `${DATA.num_docs} documents, ${DATA.num_terms} indexed terms, ${DATA.num_concepts} latent concepts. ` +
  `PCA top-2 variance: ${(DATA.pc1_var_pct + DATA.pc2_var_pct).toFixed(1)}% (PC1 ${DATA.pc1_var_pct.toFixed(1)}%, PC2 ${DATA.pc2_var_pct.toFixed(1)}%).`;

let currentView = 'tsne';
let zoom = 1.0, panX = 0, panY = 0;
let isDragging = false, dragStartX = 0, dragStartY = 0;
let hoveredItem = null, selectedItem = null;
let searchQuery = '';

const canvas = document.getElementById('plotCanvas');
const ctx = canvas.getContext('2d');
const tooltip = document.getElementById('tooltip');

function resizeCanvas() {
  const rect = canvas.parentElement.getBoundingClientRect();
  const dpr = window.devicePixelRatio || 1;
  canvas.width = Math.max(1, Math.floor(rect.width * dpr));
  canvas.height = Math.max(1, Math.floor(rect.height * dpr));
  ctx.setTransform(dpr, 0, 0, dpr, 0, 0);
  draw();
}
window.addEventListener('resize', resizeCanvas);

function getPoints() {
  const pts = [];
  const showDocs = document.getElementById('chkDocs').checked;
  const showTerms = document.getElementById('chkTerms').checked;
  if (showDocs) {
    DATA.docs.forEach((d, idx) => {
      pts.push({
        kind: 'doc', idx, label: d.label, data: d,
        x: currentView === 'tsne' ? d.tsne_x : d.pca_x,
        y: currentView === 'tsne' ? d.tsne_y : d.pca_y
      });
    });
  }
  if (showTerms) {
    DATA.terms.forEach((t, idx) => {
      pts.push({
        kind: 'term', idx, label: t.term, data: t,
        x: currentView === 'tsne' ? t.tsne_x : t.pca_x,
        y: currentView === 'tsne' ? t.tsne_y : t.pca_y
      });
    });
  }
  return pts;
}

function getBounds(pts) {
  if (!pts.length) return { minX: -1, maxX: 1, minY: -1, maxY: 1 };
  let minX = Infinity, maxX = -Infinity, minY = Infinity, maxY = -Infinity;
  for (const p of pts) {
    if (p.x < minX) minX = p.x;
    if (p.x > maxX) maxX = p.x;
    if (p.y < minY) minY = p.y;
    if (p.y > maxY) maxY = p.y;
  }
  const padX = Math.max((maxX - minX) * 0.12, 0.1);
  const padY = Math.max((maxY - minY) * 0.12, 0.1);
  return { minX: minX - padX, maxX: maxX + padX, minY: minY - padY, maxY: maxY + padY };
}

function toScreen(x, y, b, w, h) {
  const nx = (x - b.minX) / (b.maxX - b.minX);
  const ny = 1.0 - (y - b.minY) / (b.maxY - b.minY);
  const cx = w / 2, cy = h / 2;
  return [
    cx + (nx * w - cx) * zoom + panX,
    cy + (ny * h - cy) * zoom + panY
  ];
}

function drawScatter() {
  const w = canvas.clientWidth, h = canvas.clientHeight;
  ctx.clearRect(0, 0, w, h);
  const pts = getPoints();
  const b = getBounds(pts);

  // Draw origin axes
  const [ox, oy] = toScreen(0, 0, b, w, h);
  ctx.strokeStyle = 'rgba(148,163,184,0.18)';
  ctx.lineWidth = 1;
  ctx.beginPath();
  ctx.moveTo(0, oy); ctx.lineTo(w, oy);
  ctx.moveTo(ox, 0); ctx.lineTo(ox, h);
  ctx.stroke();

  const showLabels = document.getElementById('chkLabels').checked;
  const q = searchQuery.trim().toLowerCase();

  for (const p of pts) {
    const [sx, sy] = toScreen(p.x, p.y, b, w, h);
    p._sx = sx; p._sy = sy;

    const matched = q.length > 0 && (
      p.label.toLowerCase().includes(q) ||
      (p.kind === 'doc' && p.data.url.toLowerCase().includes(q))
    );
    const isSel = selectedItem && selectedItem.kind === p.kind && selectedItem.idx === p.idx;
    const isHov = hoveredItem && hoveredItem.kind === p.kind && hoveredItem.idx === p.idx;

    const r = (isSel || isHov) ? 7.5 : (matched ? 6.5 : (p.kind === 'doc' ? 5 : 4));
    ctx.fillStyle = (isSel || isHov || matched) ? '#facc15' : (p.kind === 'doc' ? '#38bdf8' : '#f97316');
    ctx.globalAlpha = (q.length > 0 && !matched && !isSel && !isHov) ? 0.22 : 0.92;

    ctx.beginPath();
    if (p.kind === 'doc') {
      ctx.arc(sx, sy, r, 0, Math.PI * 2);
    } else {
      ctx.moveTo(sx, sy - r);
      ctx.lineTo(sx + r, sy + r);
      ctx.lineTo(sx - r, sy + r);
      ctx.closePath();
    }
    ctx.fill();

    if (showLabels || matched || isSel || isHov) {
      ctx.font = (isSel || isHov || matched) ? '600 11px system-ui, sans-serif' : '10px system-ui, sans-serif';
      ctx.fillStyle = (isSel || isHov || matched) ? '#fef08a' : (p.kind === 'doc' ? '#cbd5e1' : '#fdba74');
      ctx.fillText(p.label, sx + r + 4, sy + 3);
    }
  }
  ctx.globalAlpha = 1.0;

  // Axis captions
  ctx.fillStyle = '#94a3b8';
  ctx.font = '11px system-ui, sans-serif';
  if (currentView === 'pca') {
    ctx.fillText(`PC1 (${DATA.pc1_var_pct.toFixed(1)}% var)`, w - 130, h - 14);
    ctx.fillText(`PC2 (${DATA.pc2_var_pct.toFixed(1)}% var)`, 12, 22);
  } else {
    ctx.fillText('t-SNE Dim 1', w - 85, h - 14);
    ctx.fillText('t-SNE Dim 2', 12, 22);
  }
}

function heatColor(v) {
  const t = Math.max(0, Math.min(1, v));
  const r = Math.round(15 + 240 * Math.pow(t, 1.3));
  const g = Math.round(23 + 190 * Math.pow(t, 0.85));
  const b = Math.round(60 + 180 * Math.sin(t * Math.PI * 0.75));
  return `rgb(${r},${g},${b})`;
}

let hmGeom = null;
function drawHeatmap() {
  const w = canvas.clientWidth, h = canvas.clientHeight;
  ctx.clearRect(0, 0, w, h);
  const labels = DATA.heatmap_labels || [];
  const vals = DATA.heatmap_values || [];
  const n = labels.length;
  if (!n) return;

  const padLeft = 175, padTop = 24, padRight = 24, padBottom = 155;
  const size = Math.max(100, Math.min(w - padLeft - padRight, h - padTop - padBottom));
  const cell = size / n;
  const x0 = padLeft + Math.max(0, (w - padLeft - padRight - size) / 2);
  const y0 = padTop;
  hmGeom = { x0, y0, cell, n };

  for (let i = 0; i < n; i++) {
    for (let j = 0; j < n; j++) {
      ctx.fillStyle = heatColor(vals[i][j]);
      ctx.fillRect(x0 + j * cell, y0 + i * cell, Math.ceil(cell), Math.ceil(cell));
    }
  }

  ctx.fillStyle = '#cbd5e1';
  ctx.font = `${Math.max(8, Math.min(11, Math.floor(cell * 0.85)))}px system-ui, sans-serif`;
  ctx.textAlign = 'right';
  for (let i = 0; i < n; i++) {
    ctx.fillText(labels[i], x0 - 6, y0 + (i + 0.75) * cell);
  }
  ctx.textAlign = 'left';
  for (let j = 0; j < n; j++) {
    ctx.save();
    ctx.translate(x0 + (j + 0.6) * cell, y0 + size + 8);
    ctx.rotate(Math.PI / 3);
    ctx.fillText(labels[j], 0, 0);
    ctx.restore();
  }
}

function draw() {
  if (currentView === 'tsne' || currentView === 'pca') drawScatter();
  else if (currentView === 'heatmap') drawHeatmap();
}

function escHtml(s) {
  return String(s ?? '').replace(/[&<>"']/g, ch => ({
    '&': '&amp;', '<': '&lt;', '>': '&gt;', '"': '&quot;', "'": '&#39;'
  }[ch]));
}

function safeHref(url) {
  const s = String(url ?? '');
  return (s.startsWith('http://') || s.startsWith('https://')) ? escHtml(s) : '#';
}

function renderInspector(item) {
  const box = document.getElementById('selectionDetails');
  if (!item) { box.innerHTML = ''; return; }
  if (item.kind === 'doc') {
    const d = item.data;
    box.innerHTML = `
      <div class="sec">
        <h3>Selected Document (#${Number(d.doc_id)})</h3>
        <div style="font-weight:600;margin-bottom:4px;">${escHtml(d.label)}</div>
        <div class="sub"><a href="${safeHref(d.url)}" target="_blank" rel="noopener noreferrer">${escHtml(d.url)}</a></div>
        <div class="sub">Indexed images: <b>${Number(d.images)}</b></div>
      </div>
      <div class="sec">
        <h3>Nearest Documents (LSI Cosine)</h3>
        ${d.neighbors.map(n => `<div class="row-item"><span>${escHtml(n.label)}</span><span>${Number(n.score).toFixed(3)}</span></div>`).join('')}
      </div>
      <div class="sec">
        <h3>Top Terms in Concept Space</h3>
        <div class="pill-list">${d.top_terms.map(t => `<span class="pill pos">${escHtml(t.term)} (${Number(t.score).toFixed(2)})</span>`).join('')}</div>
      </div>`;
  } else {
    const t = item.data;
    box.innerHTML = `
      <div class="sec">
        <h3>Selected Term</h3>
        <div style="font-weight:600;font-size:16px;color:var(--term);margin-bottom:6px;">${escHtml(t.term)}</div>
        <div class="sub">Concept-space norm: <b>${Number(t.norm).toFixed(4)}</b></div>
      </div>
      <div class="sec">
        <h3>Top Matching Documents</h3>
        ${t.top_docs.map(d => `<div class="row-item"><span>${escHtml(d.label)}</span><span>${Number(d.score).toFixed(3)}</span></div>`).join('')}
      </div>`;
  }
}

function renderConceptsView() {
  const el = document.getElementById('conceptsView');
  const maxW = Math.max(...DATA.concepts.map(c => c.abs_weight), 1e-6);
  el.innerHTML = `
    <h2 style="font-size:16px;margin-bottom:6px;">Top Latent Concepts (${escHtml(DATA.format.toUpperCase())})</h2>
    <p style="color:var(--muted);font-size:13px;">Ordered by |D_c| weight. Positive and negative terms define each concept axis.</p>
    <div class="concept-grid">
      ${DATA.concepts.map(c => `
        <div class="card">
          <div class="card-hdr">
            <span>Concept #${Number(c.index)}</span>
            <span style="color:var(--muted)">|D|=${Number(c.abs_weight).toFixed(3)} (${Number(c.energy_pct).toFixed(1)}% / cum ${Number(c.cum_energy_pct).toFixed(1)}%)</span>
          </div>
          <div class="bar-bg"><div class="bar-fill" style="width:${(c.abs_weight / maxW * 100).toFixed(1)}%"></div></div>
          <div style="font-size:11px;color:var(--muted);margin-bottom:4px;">Top Positive Terms</div>
          <div class="pill-list" style="margin-bottom:8px;">
            ${c.pos_terms.map(t => `<span class="pill pos">${escHtml(t.term)}</span>`).join('')}
          </div>
          ${c.neg_terms.length ? `
            <div style="font-size:11px;color:var(--muted);margin-bottom:4px;">Top Negative Terms</div>
            <div class="pill-list" style="margin-bottom:8px;">
              ${c.neg_terms.map(t => `<span class="pill neg">${escHtml(t.term)}</span>`).join('')}
            </div>` : ''}
          <div style="font-size:11px;color:var(--muted);margin-bottom:4px;">Top Documents</div>
          ${c.top_docs.map(d => `<div class="row-item"><span>${escHtml(d.label)}</span><span>${Number(d.val).toFixed(3)}</span></div>`).join('')}
        </div>`).join('')}
    </div>`;
}

function hitTest(mx, my) {
  const pts = getPoints();
  const b = getBounds(pts);
  const w = canvas.clientWidth, h = canvas.clientHeight;
  let best = null, bestD = 12;
  for (const p of pts) {
    const [sx, sy] = toScreen(p.x, p.y, b, w, h);
    const d = Math.hypot(sx - mx, sy - my);
    if (d < bestD) { bestD = d; best = p; }
  }
  return best;
}

canvas.addEventListener('mousedown', e => {
  if (currentView !== 'tsne' && currentView !== 'pca') return;
  isDragging = true;
  dragStartX = e.clientX - panX;
  dragStartY = e.clientY - panY;
});
window.addEventListener('mouseup', () => { isDragging = false; });
canvas.addEventListener('mousemove', e => {
  const rect = canvas.getBoundingClientRect();
  const mx = e.clientX - rect.left, my = e.clientY - rect.top;
  if (currentView === 'heatmap' && hmGeom) {
    const j = Math.floor((mx - hmGeom.x0) / hmGeom.cell);
    const i = Math.floor((my - hmGeom.y0) / hmGeom.cell);
    if (i >= 0 && i < hmGeom.n && j >= 0 && j < hmGeom.n) {
      tooltip.style.display = 'block';
      tooltip.style.left = (mx + 14) + 'px';
      tooltip.style.top = (my + 14) + 'px';
      tooltip.innerHTML = `<b>${escHtml(DATA.heatmap_labels[i])}</b><br>vs <b>${escHtml(DATA.heatmap_labels[j])}</b><br>Cosine: <b>${Number(DATA.heatmap_values[i][j]).toFixed(3)}</b>`;
    } else {
      tooltip.style.display = 'none';
    }
    return;
  }
  if (isDragging) {
    panX = e.clientX - dragStartX;
    panY = e.clientY - dragStartY;
    draw();
    return;
  }
  const hit = hitTest(mx, my);
  hoveredItem = hit;
  if (hit) {
    tooltip.style.display = 'block';
    tooltip.style.left = (mx + 14) + 'px';
    tooltip.style.top = (my + 14) + 'px';
    tooltip.innerHTML = hit.kind === 'doc'
      ? `<b>Doc #${Number(hit.data.doc_id)}:</b> ${escHtml(hit.label)}<br><span style="color:#94a3b8">${escHtml(hit.data.url)}</span>`
      : `<b>Term:</b> ${escHtml(hit.label)}<br><span style="color:#94a3b8">Norm: ${Number(hit.data.norm).toFixed(3)}</span>`;
  } else {
    tooltip.style.display = 'none';
  }
  draw();
});
canvas.addEventListener('click', e => {
  if (currentView !== 'tsne' && currentView !== 'pca') return;
  const rect = canvas.getBoundingClientRect();
  const hit = hitTest(e.clientX - rect.left, e.clientY - rect.top);
  if (hit) {
    selectedItem = hit;
    renderInspector(hit);
    draw();
  }
});
canvas.addEventListener('wheel', e => {
  if (currentView !== 'tsne' && currentView !== 'pca') return;
  e.preventDefault();
  const factor = e.deltaY < 0 ? 1.15 : 1 / 1.15;
  zoom = Math.max(0.25, Math.min(20, zoom * factor));
  draw();
}, { passive: false });

document.querySelectorAll('.tab').forEach(btn => {
  btn.addEventListener('click', () => {
    document.querySelectorAll('.tab').forEach(b => b.classList.remove('active'));
    btn.classList.add('active');
    currentView = btn.dataset.view;
    const isScatter = (currentView === 'tsne' || currentView === 'pca');
    document.getElementById('scatterControls').style.display = isScatter ? 'flex' : 'none';
    document.getElementById('plotLegend').style.display = isScatter ? 'flex' : 'none';
    document.getElementById('canvasStage').style.display = (currentView === 'concepts') ? 'none' : 'flex';
    document.getElementById('conceptsView').style.display = (currentView === 'concepts') ? 'block' : 'none';
    document.getElementById('inspector').style.display = isScatter ? 'block' : 'none';
    tooltip.style.display = 'none';
    if (currentView === 'concepts') renderConceptsView();
    else resizeCanvas();
  });
});

document.getElementById('searchBox').addEventListener('input', e => { searchQuery = e.target.value; draw(); });
document.getElementById('chkDocs').addEventListener('change', draw);
document.getElementById('chkTerms').addEventListener('change', draw);
document.getElementById('chkLabels').addEventListener('change', draw);
document.getElementById('btnReset').addEventListener('click', () => { zoom = 1; panX = 0; panY = 0; draw(); });

resizeCanvas();
</script>
</body>
</html>
)HTML";
    out.close();
}

void writeConceptsSummaryFile(const fs::path& summaryPath,
                              const std::string& format,
                              int numDocs,
                              int numTerms,
                              int numConcepts,
                              int topConcepts,
                              const std::vector<ConceptInfo>& allConcepts) {
    std::ofstream out(summaryPath);
    out << "LSI Concept Space Summary\n"
        << "Format: " << format
        << " | Documents: " << numDocs
        << " | Terms: " << numTerms
        << " | Concepts: " << numConcepts << "\n\n";

    int showN = std::min(topConcepts, numConcepts);
    for (int i = 0; i < showN; ++i) {
        const auto& ci = allConcepts[static_cast<size_t>(i)];
        out << "Concept #" << (ci.originalIndex + 1)
            << " | D=" << std::fixed << std::setprecision(4) << ci.weight
            << " | energy=" << std::setprecision(2) << ci.energyPct << "%"
            << " (cum " << ci.cumEnergyPct << "%)\n";
        out << "  + Terms: ";
        for (size_t j = 0; j < ci.topPosTerms.size(); ++j) {
            if (j > 0) out << ", ";
            out << ci.topPosTerms[j].first << "(" << std::setprecision(2) << ci.topPosTerms[j].second << ")";
        }
        out << "\n";
        if (!ci.topNegTerms.empty()) {
            out << "  - Terms: ";
            for (size_t j = 0; j < ci.topNegTerms.size(); ++j) {
                if (j > 0) out << ", ";
                out << ci.topNegTerms[j].first << "(" << std::setprecision(2) << ci.topNegTerms[j].second << ")";
            }
            out << "\n";
        }
        out << "  Docs:    ";
        for (size_t j = 0; j < ci.topDocs.size(); ++j) {
            if (j > 0) out << ", ";
            out << ci.topDocs[j].first << "(" << std::setprecision(2) << ci.topDocs[j].second << ")";
        }
        out << "\n\n";
    }
}

void write2DScatterPlotFiles(const fs::path& outDir,
                             const std::string& prefix,
                             const std::string& pngFilename,
                             const std::string& plotTitle,
                             const std::string& xLabel,
                             const std::string& yLabel,
                             bool drawZeroAxes,
                             bool useTsneCoords,
                             int maxDocLabels,
                             const std::vector<DocNode>& docs,
                             const std::vector<TermNode>& terms,
                             std::vector<std::string>& generatedFiles,
                             std::vector<std::string>& gpScripts) {
    fs::path docsDat = outDir / (prefix + "_docs.dat");
    fs::path termsDat = outDir / (prefix + "_terms.dat");
    std::string gpName = prefix + "_2d.gp";
    fs::path gpPath = outDir / gpName;

    {
        std::ofstream df(docsDat);
        df << "# x y label\n";
        for (size_t d = 0; d < docs.size(); ++d) {
            std::string lbl = (static_cast<int>(d) < maxDocLabels) ? docs[d].label : "";
            double x = useTsneCoords ? docs[d].tsneX : docs[d].pcaX;
            double y = useTsneCoords ? docs[d].tsneY : docs[d].pcaY;
            df << x << "\t" << y << "\t\"" << escapeGnuplotString(lbl) << "\"\n";
        }
    }
    {
        std::ofstream tf(termsDat);
        tf << "# x y term\n";
        for (const auto& t : terms) {
            double x = useTsneCoords ? t.tsneX : t.pcaX;
            double y = useTsneCoords ? t.tsneY : t.pcaY;
            tf << x << "\t" << y << "\t\"" << escapeGnuplotString(t.term) << "\"\n";
        }
    }
    {
        std::ofstream gp(gpPath);
        gp << "set terminal pngcairo size 1400,950 font 'Sans,10' background rgb '#ffffff'\n"
           << "set output '" << pngFilename << "'\n"
           << "set title '" << plotTitle << "' noenhanced\n"
           << "set xlabel '" << xLabel << "'\n"
           << "set ylabel '" << yLabel << "'\n"
           << "set grid\n";
        if (drawZeroAxes) {
            gp << "set zeroaxis lt -1 lc rgb '#94a3b8'\n";
        }
        gp << "set key top right box\n"
           << "plot '" << docsDat.filename().string() << "' using 1:2 with points pt 7 ps 1.3 lc rgb '#2563eb' title 'Documents', \\\n"
           << "     '" << docsDat.filename().string() << "' using 1:2:3 with labels offset 0.8,0.4 font 'Sans,8' tc rgb '#1e3a8a' noenhanced notitle";
        if (!terms.empty()) {
            gp << ", \\\n"
               << "     '" << termsDat.filename().string() << "' using 1:2 with points pt 9 ps 1.1 lc rgb '#ea580c' title 'Top Terms', \\\n"
               << "     '" << termsDat.filename().string() << "' using 1:2:3 with labels offset 0.8,-0.5 font 'Sans,8' tc rgb '#9a3412' noenhanced notitle";
        }
        gp << "\n";
    }

    generatedFiles.push_back(docsDat.string());
    generatedFiles.push_back(termsDat.string());
    generatedFiles.push_back(gpPath.string());
    gpScripts.push_back(gpName);
}

} // namespace

LsiInspector::LsiInspector(const Config& config, Database& db, LsiEngine& lsiEngine)
    : config_(config), db_(db), lsiEngine_(lsiEngine) {}

std::string LsiInspector::makeShortDocLabel(const std::string& url, size_t maxLen) {
    std::string path = HtmlParser::extractPathAndQuery(url);
    size_t qPos = path.find('?');
    if (qPos != std::string::npos) path = path.substr(0, qPos);
    while (path.size() > 1 && path.back() == '/') path.pop_back();

    std::string slug;
    if (path.empty() || path == "/") {
        slug = HtmlParser::extractHost(url);
    } else {
        size_t slash = path.find_last_of('/');
        slug = (slash == std::string::npos) ? path : path.substr(slash + 1);
        for (const char* ext : {".html", ".htm", ".php", ".aspx"}) {
            std::string e(ext);
            if (slug.size() > e.size() &&
                slug.compare(slug.size() - e.size(), e.size(), e) == 0) {
                slug.resize(slug.size() - e.size());
                break;
            }
        }
    }
    if (slug.empty()) slug = url;
    if (slug.size() > maxLen) {
        slug = slug.substr(0, maxLen - 1) + "~";
    }
    return slug;
}

bool LsiInspector::runGnuplotScript(const std::string& workDir, const std::string& scriptName) {
    pid_t pid = fork();
    if (pid < 0) return false;
    if (pid == 0) {
        if (chdir(workDir.c_str()) != 0) _exit(127);
        execlp("gnuplot", "gnuplot", scriptName.c_str(), static_cast<char*>(nullptr));
        _exit(127);
    }
    int status = 0;
    if (waitpid(pid, &status, 0) < 0) return false;
    return WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

InspectResult LsiInspector::run(const InspectOptions& options) {
    InspectResult res;
    if (!lsiEngine_.loadLsiRepresentation()) {
        std::cerr << "[Inspect] Failed to load LSI representation from "
                  << config_.lsi.representation_path << "\n";
        return res;
    }

    const int numDocs = lsiEngine_.numDocs();
    const int numTerms = lsiEngine_.numTerms();
    const int numConcepts = lsiEngine_.numConcepts();
    const auto& X = lsiEngine_.matrixX();
    const auto& A = lsiEngine_.matrixA();
    const auto& D = lsiEngine_.diagD();

    if (numDocs <= 0 || numTerms <= 0 || numConcepts <= 0) {
        std::cerr << "[Inspect] LSI representation is empty.\n";
        return res;
    }

    fs::path outDir(options.outDir);
    fs::create_directories(outDir);

    std::map<matrix_row_t, std::string> rowToTerm = db_.getLsiRowToTermMap();
    std::map<matrix_col_t, DocumentRecord> colToDoc = db_.getLsiColToDocInfoMap();
    std::map<doc_id_t, int> docImgCounts = db_.getDocImageCounts();

    // Build Eigen matrices:
    // Adoc (numDocs x numConcepts): L2-normalized document vectors in LSI space
    Eigen::MatrixXd Adoc(numDocs, numConcepts);
    for (int d = 0; d < numDocs; ++d) {
        for (int c = 0; c < numConcepts; ++c) {
            Adoc(d, c) = A[static_cast<size_t>(d) * static_cast<size_t>(numConcepts) + static_cast<size_t>(c)];
        }
    }

    // Tscaled (numTerms x numConcepts): X[t, c] * D[c], plus unit-normalized version Tnorm
    Eigen::MatrixXd Tscaled(numTerms, numConcepts);
    Eigen::VectorXd termNorms(numTerms);
    for (int t = 0; t < numTerms; ++t) {
        double sq = 0.0;
        for (int c = 0; c < numConcepts; ++c) {
            double v = X[static_cast<size_t>(t) * static_cast<size_t>(numConcepts) + static_cast<size_t>(c)] *
                       D[static_cast<size_t>(c)];
            Tscaled(t, c) = v;
            sq += v * v;
        }
        termNorms(t) = std::sqrt(sq);
    }

    // 1. Order concepts by |D[c]| descending and compute energy + top terms/docs
    std::vector<int> conceptOrder(static_cast<size_t>(numConcepts));
    std::iota(conceptOrder.begin(), conceptOrder.end(), 0);
    std::sort(conceptOrder.begin(), conceptOrder.end(), [&](int a, int b) {
        return std::abs(D[static_cast<size_t>(a)]) > std::abs(D[static_cast<size_t>(b)]);
    });

    double totalEnergy = 0.0;
    for (double dv : D) totalEnergy += dv * dv;
    if (totalEnergy <= 0.0) totalEnergy = 1.0;

    std::vector<DocNode> docs;
    docs.reserve(static_cast<size_t>(numDocs));
    for (int d = 0; d < numDocs; ++d) {
        DocNode node;
        node.docIndex = d;
        auto it = colToDoc.find(static_cast<matrix_col_t>(d + 1));
        if (it != colToDoc.end()) {
            node.docId = it->second.doc_id;
            node.url = it->second.url;
            node.label = makeShortDocLabel(node.url);
            auto ic = docImgCounts.find(node.docId);
            if (ic != docImgCounts.end()) node.imageCount = ic->second;
        } else {
            node.docId = static_cast<doc_id_t>(d + 1);
            node.url = "doc#" + std::to_string(d + 1);
            node.label = node.url;
        }
        docs.push_back(std::move(node));
    }

    // Disambiguate duplicate short labels (e.g., two pages with same filename)
    {
        std::map<std::string, int> seen;
        for (auto& d : docs) {
            int cnt = ++seen[d.label];
            if (cnt > 1) {
                d.label += "#" + std::to_string(d.docId);
            }
        }
    }

    std::vector<ConceptInfo> allConcepts;
    allConcepts.reserve(static_cast<size_t>(numConcepts));
    double cumEnergy = 0.0;
    for (int rank = 0; rank < numConcepts; ++rank) {
        int c = conceptOrder[static_cast<size_t>(rank)];
        ConceptInfo ci;
        ci.originalIndex = c;
        ci.weight = D[static_cast<size_t>(c)];
        ci.absWeight = std::abs(ci.weight);
        ci.energyPct = (ci.weight * ci.weight / totalEnergy) * 100.0;
        cumEnergy += ci.energyPct;
        ci.cumEnergyPct = cumEnergy;

        if (rank < options.topConcepts) {
            std::vector<std::pair<double, int>> posT, negT, topD;
            for (int t = 0; t < numTerms; ++t) {
                double val = X[static_cast<size_t>(t) * static_cast<size_t>(numConcepts) + static_cast<size_t>(c)];
                if (val > 1e-6) posT.emplace_back(val, t);
                else if (val < -1e-6) negT.emplace_back(val, t);
            }
            std::sort(posT.begin(), posT.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
            std::sort(negT.begin(), negT.end(), [](const auto& a, const auto& b) { return a.first < b.first; });

            for (size_t i = 0; i < std::min<size_t>(8, posT.size()); ++i) {
                auto it = rowToTerm.find(static_cast<matrix_row_t>(posT[i].second + 1));
                ci.topPosTerms.emplace_back(it != rowToTerm.end() ? it->second : "?", posT[i].first);
            }
            for (size_t i = 0; i < std::min<size_t>(6, negT.size()); ++i) {
                auto it = rowToTerm.find(static_cast<matrix_row_t>(negT[i].second + 1));
                ci.topNegTerms.emplace_back(it != rowToTerm.end() ? it->second : "?", negT[i].first);
            }

            for (int d = 0; d < numDocs; ++d) {
                if (std::abs(Adoc(d, c)) > 1e-4) {
                    topD.emplace_back(Adoc(d, c), d);
                }
            }
            std::sort(topD.begin(), topD.end(), [](const auto& a, const auto& b) {
                return std::abs(a.first) > std::abs(b.first);
            });
            for (size_t i = 0; i < std::min<size_t>(5, topD.size()); ++i) {
                ci.topDocs.emplace_back(docs[static_cast<size_t>(topD[i].second)].label, topD[i].first);
            }
        }
        allConcepts.push_back(std::move(ci));
    }

    // Write concepts.txt summary
    {
        fs::path summaryPath = outDir / "concepts.txt";
        writeConceptsSummaryFile(summaryPath, lsiEngine_.loadedFormat(),
                                 numDocs, numTerms, numConcepts, options.topConcepts, allConcepts);
        res.generatedFiles.push_back(summaryPath.string());
    }

    // 2. Select top terms by concept-space norm ||X[t,:] * D||
    std::vector<int> termOrder(static_cast<size_t>(numTerms));
    std::iota(termOrder.begin(), termOrder.end(), 0);
    std::sort(termOrder.begin(), termOrder.end(), [&](int a, int b) {
        return termNorms(a) > termNorms(b);
    });

    int selectedTermCount = std::min(std::max(0, options.topTerms), numTerms);
    std::vector<TermNode> terms;
    terms.reserve(static_cast<size_t>(selectedTermCount));
    Eigen::MatrixXd TselNorm(selectedTermCount, numConcepts);
    for (int i = 0; i < selectedTermCount; ++i) {
        int t = termOrder[static_cast<size_t>(i)];
        TermNode tn;
        tn.termIndex = t;
        auto it = rowToTerm.find(static_cast<matrix_row_t>(t + 1));
        tn.term = (it != rowToTerm.end()) ? it->second : ("term#" + std::to_string(t + 1));
        tn.norm = termNorms(t);
        if (tn.norm > 1e-12) {
            TselNorm.row(i) = Tscaled.row(t) / tn.norm;
        } else {
            TselNorm.row(i).setZero();
        }
        terms.push_back(std::move(tn));
    }

    // 3. Document x Document Cosine Similarity Matrix + nearest neighbors + term-doc links
    Eigen::MatrixXd simMat = Adoc * Adoc.transpose();
    for (int d = 0; d < numDocs; ++d) {
        std::vector<std::pair<double, int>> nbrs;
        nbrs.reserve(static_cast<size_t>(numDocs));
        for (int j = 0; j < numDocs; ++j) {
            if (j == d) continue;
            nbrs.emplace_back(simMat(d, j), j);
        }
        std::sort(nbrs.begin(), nbrs.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
        for (size_t i = 0; i < std::min<size_t>(5, nbrs.size()); ++i) {
            docs[static_cast<size_t>(d)].topNeighbors.emplace_back(nbrs[i].second, nbrs[i].first);
        }

        // Top terms for this document (from selected terms)
        std::vector<std::pair<double, int>> dTerms;
        for (int ti = 0; ti < selectedTermCount; ++ti) {
            double sc = Adoc.row(d).dot(TselNorm.row(ti));
            dTerms.emplace_back(sc, ti);
        }
        std::sort(dTerms.begin(), dTerms.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
        for (size_t i = 0; i < std::min<size_t>(6, dTerms.size()); ++i) {
            if (dTerms[i].first > 0.05) {
                docs[static_cast<size_t>(d)].topTerms.emplace_back(terms[static_cast<size_t>(dTerms[i].second)].term, dTerms[i].first);
            }
        }
    }

    for (int ti = 0; ti < selectedTermCount; ++ti) {
        std::vector<std::pair<double, int>> tDocs;
        for (int d = 0; d < numDocs; ++d) {
            double sc = TselNorm.row(ti).dot(Adoc.row(d));
            tDocs.emplace_back(sc, d);
        }
        std::sort(tDocs.begin(), tDocs.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
        for (size_t i = 0; i < std::min<size_t>(6, tDocs.size()); ++i) {
            if (tDocs[i].first > 0.05) {
                terms[static_cast<size_t>(ti)].topDocs.emplace_back(tDocs[i].second, tDocs[i].first);
            }
        }
    }

    // 4. 2D PCA Biplot via Eigen3 SVD on centered Adoc
    double pc1VarPct = 0.0;
    double pc2VarPct = 0.0;
    {
        Eigen::RowVectorXd meanDoc = Adoc.colwise().mean();
        Eigen::MatrixXd centered = Adoc.rowwise() - meanDoc;
        Eigen::BDCSVD<Eigen::MatrixXd> pca(centered, Eigen::ComputeThinV);
        const Eigen::VectorXd& sv = pca.singularValues();
        const Eigen::MatrixXd& V = pca.matrixV();

        double totalVar = sv.array().square().sum();
        if (totalVar <= 0.0) totalVar = 1.0;

        Eigen::MatrixXd basis = Eigen::MatrixXd::Zero(numConcepts, 2);
        if (V.cols() >= 1) {
            basis.col(0) = V.col(0);
            pc1VarPct = (sv(0) * sv(0) / totalVar) * 100.0;
        }
        if (V.cols() >= 2) {
            basis.col(1) = V.col(1);
            pc2VarPct = (sv(1) * sv(1) / totalVar) * 100.0;
        }

        Eigen::MatrixXd doc2D = centered * basis;
        double maxDocRadius = 1e-6;
        for (int d = 0; d < numDocs; ++d) {
            docs[static_cast<size_t>(d)].pcaX = doc2D(d, 0);
            docs[static_cast<size_t>(d)].pcaY = doc2D(d, 1);
            maxDocRadius = std::max(maxDocRadius, std::hypot(doc2D(d, 0), doc2D(d, 1)));
        }

        if (selectedTermCount > 0) {
            Eigen::MatrixXd term2D = TselNorm * basis;
            double maxTermRadius = 1e-6;
            for (int ti = 0; ti < selectedTermCount; ++ti) {
                maxTermRadius = std::max(maxTermRadius, std::hypot(term2D(ti, 0), term2D(ti, 1)));
            }
            double scale = (maxDocRadius * 0.9) / maxTermRadius;
            for (int ti = 0; ti < selectedTermCount; ++ti) {
                terms[static_cast<size_t>(ti)].pcaX = term2D(ti, 0) * scale;
                terms[static_cast<size_t>(ti)].pcaY = term2D(ti, 1) * scale;
            }
        }
    }

    // 5. Joint 2D Cosine-Distance t-SNE of documents (capped to maxTsneDocs) + selected top terms
    {
        const int tsneDocCount = (options.maxTsneDocs > 0) ? std::min(numDocs, options.maxTsneDocs) : numDocs;
        if (tsneDocCount < numDocs) {
            std::cout << "[Inspect] Capping t-SNE to " << tsneDocCount << " of " << numDocs
                      << " docs (use --max-tsne-docs to adjust).\n";
        }
        const int totalPts = tsneDocCount + selectedTermCount;
        Eigen::MatrixXd combined(totalPts, numConcepts);
        combined.topRows(tsneDocCount) = Adoc.topRows(tsneDocCount);
        if (selectedTermCount > 0) {
            combined.bottomRows(selectedTermCount) = TselNorm;
        }

        Eigen::MatrixXd cosAll = combined * combined.transpose();
        Eigen::MatrixXd distMat = Eigen::MatrixXd::Zero(totalPts, totalPts);
        for (int i = 0; i < totalPts; ++i) {
            for (int j = i + 1; j < totalPts; ++j) {
                double c = std::clamp(cosAll(i, j), -1.0, 1.0);
                double d = std::sqrt(std::max(0.0, 1.0 - c));
                distMat(i, j) = d;
                distMat(j, i) = d;
            }
        }

        Eigen::MatrixXd tsne2D = computeExactTsne2D(distMat, options.tsnePerplexity, options.tsneIterations);
        for (int d = 0; d < tsneDocCount; ++d) {
            docs[static_cast<size_t>(d)].tsneX = tsne2D(d, 0);
            docs[static_cast<size_t>(d)].tsneY = tsne2D(d, 1);
        }
        // Any docs beyond maxTsneDocs fall back to PCA coordinates for display continuity
        for (int d = tsneDocCount; d < numDocs; ++d) {
            docs[static_cast<size_t>(d)].tsneX = docs[static_cast<size_t>(d)].pcaX;
            docs[static_cast<size_t>(d)].tsneY = docs[static_cast<size_t>(d)].pcaY;
        }
        for (int ti = 0; ti < selectedTermCount; ++ti) {
            terms[static_cast<size_t>(ti)].tsneX = tsne2D(tsneDocCount + ti, 0);
            terms[static_cast<size_t>(ti)].tsneY = tsne2D(tsneDocCount + ti, 1);
        }
    }

    // 6. Write gnuplot data & scripts
    std::vector<std::string> gpScripts;

    // 6a. Scree plot
    {
        fs::path datPath = outDir / "scree.dat";
        fs::path gpPath = outDir / "scree.gp";
        std::ofstream dat(datPath);
        dat << "# rank abs_D energy_pct cum_energy_pct\n";
        for (int i = 0; i < numConcepts; ++i) {
            const auto& ci = allConcepts[static_cast<size_t>(i)];
            dat << (i + 1) << " " << ci.absWeight << " " << ci.energyPct << " " << ci.cumEnergyPct << "\n";
        }
        dat.close();

        std::ofstream gp(gpPath);
        gp << "set terminal pngcairo size 1200,700 enhanced font 'Sans,11' background rgb '#ffffff'\n"
           << "set output 'scree.png'\n"
           << "set title 'LSI Concept Weights & Cumulative Energy (" << lsiEngine_.loadedFormat()
           << ", k=" << numConcepts << ")' noenhanced\n"
           << "set xlabel 'Concept Rank (sorted by |D|)'\n"
           << "set ylabel '|D_c| (Concept Weight)' textcolor rgb '#2563eb'\n"
           << "set y2label 'Cumulative Energy (%)' textcolor rgb '#dc2626'\n"
           << "set y2tics 0,20,100\n"
           << "set y2range [0:105]\n"
           << "set grid ytics\n"
           << "set style fill solid 0.65 border -1\n"
           << "set boxwidth 0.75\n"
           << "plot 'scree.dat' using 1:2 with boxes lc rgb '#3b82f6' title '|D_c|' axes x1y1, \\\n"
           << "     'scree.dat' using 1:4 with linespoints lw 2 pt 7 ps 0.8 lc rgb '#dc2626' title 'Cumulative Energy (%)' axes x1y2\n";
        gp.close();
        res.generatedFiles.push_back(datPath.string());
        res.generatedFiles.push_back(gpPath.string());
        gpScripts.push_back("scree.gp");
    }

    // 6b. 2D PCA Biplot
    {
        std::ostringstream title, xLbl, yLbl;
        title << "LSI 2D PCA Concept Biplot (" << lsiEngine_.loadedFormat()
              << ": " << numDocs << " docs, " << selectedTermCount << " top terms)";
        xLbl << "PC1 (" << std::fixed << std::setprecision(1) << pc1VarPct << "% variance)";
        yLbl << "PC2 (" << std::fixed << std::setprecision(1) << pc2VarPct << "% variance)";
        write2DScatterPlotFiles(outDir, "biplot", "biplot_2d.png", title.str(), xLbl.str(), yLbl.str(),
                                /*drawZeroAxes=*/true, /*useTsneCoords=*/false, options.maxDocLabels,
                                docs, terms, res.generatedFiles, gpScripts);
    }

    // 6c. 2D t-SNE Cluster Map
    {
        std::ostringstream title;
        title << "LSI 2D Cosine t-SNE Map (" << lsiEngine_.loadedFormat()
              << ": " << numDocs << " docs, " << selectedTermCount << " top terms)";
        write2DScatterPlotFiles(outDir, "tsne", "tsne_2d.png", title.str(), "t-SNE Dim 1", "t-SNE Dim 2",
                                /*drawZeroAxes=*/false, /*useTsneCoords=*/true, options.maxDocLabels,
                                docs, terms, res.generatedFiles, gpScripts);
    }

    // 6d. Document x Document Cosine Similarity Heatmap (seriated)
    std::vector<int> simOrder = seriateBySimilarity(simMat);
    {
        fs::path datPath = outDir / "similarity.dat";
        fs::path gpPath = outDir / "similarity_heatmap.gp";

        int hmN = std::min(static_cast<int>(simOrder.size()), 60);
        std::ofstream dat(datPath);
        for (int i = 0; i < hmN; ++i) {
            for (int j = 0; j < hmN; ++j) {
                double v = simMat(simOrder[static_cast<size_t>(i)], simOrder[static_cast<size_t>(j)]);
                dat << j << " " << i << " " << std::fixed << std::setprecision(4) << v << "\n";
            }
            dat << "\n";
        }
        dat.close();

        std::ofstream gp(gpPath);
        gp << "set terminal pngcairo size 1400,1300 font 'Sans,8' background rgb '#ffffff'\n"
           << "set output 'similarity_heatmap.png'\n"
           << "set title 'Document Cosine Similarity Matrix in LSI Space (seriated)' noenhanced\n"
           << "set cbrange [0:1]\n"
           << "set cblabel 'Cosine Similarity'\n"
           << "set palette defined (0 '#0f172a', 0.35 '#1d4ed8', 0.7 '#10b981', 1 '#fde047')\n"
           << "set xrange [-0.5:" << (hmN - 0.5) << "]\n"
           << "set yrange [" << (hmN - 0.5) << ":-0.5]\n"
           << "set xtics rotate by -60 left noenhanced (";
        for (int i = 0; i < hmN; ++i) {
            if (i > 0) gp << ", ";
            gp << "\"" << escapeGnuplotString(docs[static_cast<size_t>(simOrder[static_cast<size_t>(i)])].label) << "\" " << i;
        }
        gp << ")\nset ytics noenhanced (";
        for (int i = 0; i < hmN; ++i) {
            if (i > 0) gp << ", ";
            gp << "\"" << escapeGnuplotString(docs[static_cast<size_t>(simOrder[static_cast<size_t>(i)])].label) << "\" " << i;
        }
        gp << ")\nset size square\n"
           << "plot 'similarity.dat' using 1:2:3 with image notitle\n";
        gp.close();
        res.generatedFiles.push_back(datPath.string());
        res.generatedFiles.push_back(gpPath.string());
        gpScripts.push_back("similarity_heatmap.gp");
    }

    // 7. Interactive standalone HTML explorer
    if (options.generateHtml) {
        int showN = std::min(options.topConcepts, numConcepts);
        std::vector<ConceptInfo> topConceptsVec(allConcepts.begin(), allConcepts.begin() + showN);
        fs::path htmlPath = outDir / "lsi_explorer.html";
        writeInteractiveHtml(htmlPath, lsiEngine_.loadedFormat(), numDocs, numTerms, numConcepts,
                             pc1VarPct, pc2VarPct, topConceptsVec, docs, terms, simOrder, simMat);
        res.generatedFiles.push_back(htmlPath.string());
    }

    // 8. Render PNG diagrams using gnuplot if enabled
    if (options.renderGnuplot) {
        for (const auto& script : gpScripts) {
            if (runGnuplotScript(outDir.string(), script)) {
                std::string pngName = script.substr(0, script.size() - 3) + ".png";
                res.renderedPngs.push_back((outDir / pngName).string());
            } else {
                std::cerr << "[Inspect] Warning: gnuplot failed for " << script
                          << " (is gnuplot installed in PATH?). .gp/.dat files are still available.\n";
            }
        }
    }

    // Print concise concept summary to stdout
    std::cout << "[Inspect] Loaded " << lsiEngine_.loadedFormat()
              << " LSI model (" << numDocs << " docs, " << numTerms << " terms, "
              << numConcepts << " concepts)\n";
    int previewCount = std::min(5, std::min(options.topConcepts, numConcepts));
    for (int i = 0; i < previewCount; ++i) {
        const auto& ci = allConcepts[static_cast<size_t>(i)];
        std::cout << "  Concept #" << (ci.originalIndex + 1)
                  << " (|D|=" << std::fixed << std::setprecision(3) << ci.absWeight
                  << ", " << std::setprecision(1) << ci.energyPct << "%): ";
        for (size_t j = 0; j < std::min<size_t>(5, ci.topPosTerms.size()); ++j) {
            if (j > 0) std::cout << ", ";
            std::cout << ci.topPosTerms[j].first;
        }
        std::cout << "\n";
    }

    res.ok = true;
    res.numDocs = numDocs;
    res.numTerms = numTerms;
    res.numConcepts = numConcepts;
    res.format = lsiEngine_.loadedFormat();
    return res;
}

} // namespace wii
