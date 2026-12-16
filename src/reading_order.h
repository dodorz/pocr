// pocr - reading order reconstruction for multi-column pages
#pragma once

#include <cstddef>
#include <string>
#include <vector>

namespace pocr {

// One detected text line: axis-aligned bounding box (page pixels) plus text.
struct TextLine {
  float left = 0.0f;
  float top = 0.0f;
  float right = 0.0f;
  float bottom = 0.0f;
  std::string text;
};

// Reorders the detected text lines into human reading order and returns the
// indices of the input lines in that order.
//
// mode:
//   "xycut"  (default) recursive XY-cut layout analysis: the page is first
//            split along full-width horizontal whitespace into bands, then
//            each band along vertical gutters into columns, recursively.
//   "row"    legacy behaviour: top-to-bottom, then left-to-right. On a
//            multi-column page this interleaves the columns line by line.
//   "cols:N" force N equal-width columns over the whole page (crude escape
//            hatch for layouts the automatic analysis cannot resolve).
//
// On an unknown mode *error is filled in and the automatic analysis is used.
std::vector<size_t> ReorderTextLines(const std::vector<TextLine> &lines,
                                     const std::string &mode,
                                     std::string *error);

}  // namespace pocr
