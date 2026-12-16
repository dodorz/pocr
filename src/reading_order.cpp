// pocr - reading order reconstruction (recursive XY-cut)
//
// The upstream detector only sorts its boxes top-to-bottom (and left-to-right
// for identical tops), which turns any multi-column page into a line-by-line
// interleaving of the columns. This module rebuilds the reading order from the
// box geometry alone, without touching the OCR pipeline.
#include "reading_order.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <limits>
#include <utility>

namespace pocr {
namespace {

// Deep recursion is only reached on single-column regions where every split is
// equivalent to a top-to-bottom sort, so a moderate limit is safe.
constexpr int kMaxDepth = 64;

struct Part {
  float left;
  float top;
  float right;
  float bottom;
  size_t index;
};

// A whitespace corridor free of boxes, measured along the cut axis.
struct Gap {
  bool found = false;
  float low = 0.0f;
  float high = 0.0f;
  float Width() const { return high - low; }
};

std::string TrimAndLower(const std::string &s) {
  size_t begin = 0;
  size_t end = s.size();
  while (begin < end && std::isspace(static_cast<unsigned char>(s[begin]))) {
    ++begin;
  }
  while (end > begin && std::isspace(static_cast<unsigned char>(s[end - 1]))) {
    --end;
  }
  std::string out = s.substr(begin, end - begin);
  for (auto &c : out) c = static_cast<char>(std::tolower(c));
  return out;
}

float MedianHeight(const std::vector<Part> &parts) {
  std::vector<float> heights;
  heights.reserve(parts.size());
  for (const auto &p : parts) {
    if (p.bottom > p.top) heights.push_back(p.bottom - p.top);
  }
  if (heights.empty()) return 1.0f;
  const size_t mid = heights.size() / 2;
  std::nth_element(heights.begin(), heights.begin() + mid, heights.end());
  return heights[mid];
}

// Minimum corridor width worth cutting along: smaller than this and a
// "gap" is just the leading between two lines of the same column.
float MinGapWidth(const std::vector<Part> &parts) {
  return std::max(3.0f, 0.5f * MedianHeight(parts));
}

std::vector<std::pair<float, float>> MergedIntervals(
    std::vector<std::pair<float, float>> intervals) {
  std::sort(intervals.begin(), intervals.end());
  std::vector<std::pair<float, float>> merged;
  for (const auto &iv : intervals) {
    if (!merged.empty() && iv.first <= merged.back().second) {
      merged.back().second = std::max(merged.back().second, iv.second);
    } else {
      merged.push_back(iv);
    }
  }
  return merged;
}

// vertical == true: project onto x (find gutters between columns)
// vertical == false: project onto y (find horizontal whitespace bands)
Gap WidestGap(const std::vector<Part> &parts, bool vertical, float min_width) {
  std::vector<std::pair<float, float>> intervals;
  intervals.reserve(parts.size());
  for (const auto &p : parts) {
    intervals.emplace_back(vertical ? p.left : p.top,
                           vertical ? p.right : p.bottom);
  }
  const auto merged = MergedIntervals(std::move(intervals));
  Gap best;
  for (size_t i = 1; i < merged.size(); ++i) {
    const float width = merged[i].first - merged[i - 1].second;
    if (width >= min_width && (!best.found || width > best.Width())) {
      best.found = true;
      best.low = merged[i - 1].second;
      best.high = merged[i].first;
    }
  }
  return best;
}

// Leaf handling: group lines that share a baseline band, then order them
// left-to-right inside the band. The tolerance repairs the sub-pixel top
// differences that make the upstream sort flip the column order within a row.
void EmitRows(const std::vector<Part> &parts, std::vector<size_t> &out) {
  if (parts.empty()) return;
  const float tolerance = std::max(2.0f, 0.5f * MedianHeight(parts));
  std::vector<const Part *> sorted;
  sorted.reserve(parts.size());
  for (const auto &p : parts) sorted.push_back(&p);
  std::sort(sorted.begin(), sorted.end(), [](const Part *a, const Part *b) {
    if (a->top != b->top) return a->top < b->top;
    return a->left < b->left;
  });

  size_t begin = 0;
  while (begin < sorted.size()) {
    const float band_top = sorted[begin]->top;
    size_t end = begin + 1;
    while (end < sorted.size() && sorted[end]->top - band_top <= tolerance) {
      ++end;
    }
    std::sort(sorted.begin() + begin, sorted.begin() + end,
              [](const Part *a, const Part *b) { return a->left < b->left; });
    for (size_t i = begin; i < end; ++i) out.push_back(sorted[i]->index);
    begin = end;
  }
}

void CutRecursive(std::vector<Part> parts, int depth, std::vector<size_t> &out) {
  if (parts.size() <= 1 || depth >= kMaxDepth) {
    EmitRows(parts, out);
    return;
  }

  const float min_gap = MinGapWidth(parts);
  const Gap gutter = WidestGap(parts, /*vertical=*/true, min_gap);
  const Gap band = WidestGap(parts, /*vertical=*/false, min_gap);

  if (!gutter.found && !band.found) {
    EmitRows(parts, out);
    return;
  }

  // Prefer a column split: a paragraph gap inside one column must not break
  // the flow across the other columns. Only a clearly wider horizontal
  // corridor (i.e. a genuine region break, like text below an illustration)
  // wins over a detected gutter.
  const bool split_vertical =
      gutter.found && (!band.found || gutter.Width() >= 0.5f * band.Width());
  const Gap &chosen = split_vertical ? gutter : band;
  const float cut = 0.5f * (chosen.low + chosen.high);

  std::vector<Part> first;
  std::vector<Part> second;
  for (const auto &p : parts) {
    const float center =
        split_vertical ? 0.5f * (p.left + p.right) : 0.5f * (p.top + p.bottom);
    (center < cut ? first : second).push_back(p);
  }
  if (first.empty() || second.empty()) {
    EmitRows(parts, out);
    return;
  }

  CutRecursive(std::move(first), depth + 1, out);
  CutRecursive(std::move(second), depth + 1, out);
}

void ForceColumns(const std::vector<Part> &parts, int columns,
                  std::vector<size_t> &out) {
  if (parts.empty()) return;
  float min_left = std::numeric_limits<float>::max();
  float max_right = std::numeric_limits<float>::lowest();
  for (const auto &p : parts) {
    min_left = std::min(min_left, p.left);
    max_right = std::max(max_right, p.right);
  }
  const float span = max_right - min_left;
  if (!(span > 0.0f)) {
    EmitRows(parts, out);
    return;
  }

  std::vector<std::vector<Part>> buckets(static_cast<size_t>(columns));
  for (const auto &p : parts) {
    const float center = 0.5f * (p.left + p.right);
    int bucket = static_cast<int>((center - min_left) / span * columns);
    bucket = std::max(0, std::min(columns - 1, bucket));
    buckets[static_cast<size_t>(bucket)].push_back(p);
  }
  for (auto &bucket : buckets) EmitRows(bucket, out);
}

}  // namespace

std::vector<size_t> ReorderTextLines(const std::vector<TextLine> &lines,
                                     const std::string &mode,
                                     std::string *error) {
  std::vector<Part> parts;
  parts.reserve(lines.size());
  for (size_t i = 0; i < lines.size(); ++i) {
    parts.push_back({lines[i].left, lines[i].top, lines[i].right,
                     lines[i].bottom, i});
  }

  std::vector<size_t> out;
  out.reserve(parts.size());
  const std::string normalized = TrimAndLower(mode);

  if (normalized == "row") {
    EmitRows(parts, out);
    return out;
  }

  if (normalized.compare(0, 5, "cols:") == 0) {
    const std::string count_text = normalized.substr(5);
    char *end = nullptr;
    const long value = std::strtol(count_text.c_str(), &end, 10);
    if (end != count_text.c_str() && *end == '\0' && value >= 1 &&
        value <= 32) {
      ForceColumns(parts, static_cast<int>(value), out);
      return out;
    }
    if (error) {
      *error = "invalid column count in '" + mode +
               "' (expected cols:N with 1 <= N <= 32)";
    }
  } else if (!normalized.empty() && normalized != "xycut" &&
             normalized != "auto") {
    if (error) *error = "unknown reading order '" + mode + "'";
  }

  CutRecursive(std::move(parts), 0, out);
  return out;
}

}  // namespace pocr
