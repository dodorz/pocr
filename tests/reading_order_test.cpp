// pocr - reading order unit test (no OCR models, no third-party dependencies)
//
// MSVC:
//   cl /std:c++17 /EHsc /I src tests\reading_order_test.cpp src\reading_order.cpp
#include "reading_order.h"

#include <algorithm>
#include <iostream>
#include <string>
#include <vector>

namespace {

int g_failures = 0;

pocr::TextLine Line(const std::string &text, double left, double top,
                    double width = 210.0, double height = 22.0) {
  pocr::TextLine line;
  line.left = static_cast<float>(left);
  line.top = static_cast<float>(top);
  line.right = static_cast<float>(left + width);
  line.bottom = static_cast<float>(top + height);
  line.text = text;
  return line;
}

// A consistent "jitter" so that no two columns share an exact top: this is
// what makes the upstream top-only sort flip the column order within a row.
std::vector<pocr::TextLine> ThreeColumns() {
  std::vector<pocr::TextLine> lines;
  for (int i = 0; i < 6; ++i) {
    lines.push_back(Line("L" + std::to_string(i + 1), 60, 800 + i * 30 + 1.0f, 370));
    lines.push_back(Line("M" + std::to_string(i + 1), 500, 800 + i * 30 + 2.0f, 330));
    lines.push_back(Line("R" + std::to_string(i + 1), 870, 800 + i * 30 + 0.0f, 210));
  }
  return lines;
}

// Mimics the New Yorker page (proportions taken from page 52 of the Feb 6,
// 2023 issue): an illustration + its caption on top of a right-hand column of
// story text, then three text columns below.
std::vector<pocr::TextLine> MagazinePage() {
  std::vector<pocr::TextLine> lines;
  for (int i = 0; i < 21; ++i) {
    lines.push_back(Line("T" + std::to_string(i + 1), 862, 62 + i * 29.0, 214, 21));
  }
  lines.push_back(Line("CAPTION", 240, 735, 400, 21));
  lines.push_back(Line("SIGN", 795, 700, 85, 22));
  for (int i = 0; i < 21; ++i) {
    lines.push_back(Line("BL" + std::to_string(i + 1), 60, 800 + i * 29.0, 375, 21));
    lines.push_back(Line("BM" + std::to_string(i + 1), 508, 800 + i * 29.0, 322, 21));
    lines.push_back(Line("BR" + std::to_string(i + 1), 862, 800 + i * 29.0, 214, 21));
  }
  return lines;
}

std::string Join(const std::vector<std::string> &values) {
  std::string out;
  for (const auto &v : values) {
    if (!out.empty()) out += " ";
    out += v;
  }
  return out;
}

std::vector<std::string> OrderOf(const std::vector<pocr::TextLine> &lines,
                                 const std::string &mode, std::string *error) {
  std::string ignored;
  const std::vector<size_t> order =
      pocr::ReorderTextLines(lines, mode, error ? error : &ignored);
  std::vector<std::string> out;
  for (const size_t index : order) out.push_back(lines[index].text);
  return out;
}

void Check(const std::string &what, const std::vector<std::string> &actual,
           const std::vector<std::string> &expected) {
  if (actual == expected) {
    std::cout << "ok   " << what << "\n";
    return;
  }
  ++g_failures;
  std::cerr << "FAIL " << what << "\n  actual:   " << Join(actual)
            << "\n  expected: " << Join(expected) << "\n";
}

void CheckSorted(const std::string &what, const std::vector<std::string> &actual,
                 const std::vector<std::string> &expected_in_order) {
  if (actual.size() != expected_in_order.size()) {
    ++g_failures;
    std::cerr << "FAIL " << what << ": wrong number of lines\n";
    return;
  }
  auto a = actual;
  auto e = expected_in_order;
  std::sort(a.begin(), a.end());
  std::sort(e.begin(), e.end());
  Check(what, a, e);
}

std::vector<std::string> AllLines(const std::vector<pocr::TextLine> &lines) {
  std::vector<std::string> out;
  for (const auto &l : lines) out.push_back(l.text);
  return out;
}

}  // namespace

int main() {
  // 1. Three columns with jitter: columns must not interleave.
  {
    const auto lines = ThreeColumns();
    std::vector<std::string> expected;
    for (const char *c : {"L", "M", "R"}) {
      for (int i = 1; i <= 6; ++i) expected.push_back(std::string(c) + std::to_string(i));
    }
    Check("three columns, xycut", OrderOf(lines, "xycut", nullptr), expected);

    std::vector<std::string> legacy;
    for (int i = 1; i <= 6; ++i) {
      legacy.push_back("L" + std::to_string(i));
      legacy.push_back("M" + std::to_string(i));
      legacy.push_back("R" + std::to_string(i));
    }
    Check("three columns, legacy row", OrderOf(lines, "row", nullptr), legacy);
    Check("three columns, cols:3", OrderOf(lines, "cols:3", nullptr), expected);
  }

  // 2. Single column with jittered tops stays top-to-bottom.
  {
    std::vector<pocr::TextLine> lines;
    for (int i = 0; i < 10; ++i) {
      lines.push_back(Line("S" + std::to_string(i + 1), 100,
                           100 + i * 30 + static_cast<float>(i % 3 - 1), 400));
    }
    std::vector<std::string> expected;
    for (int i = 1; i <= 10; ++i) expected.push_back("S" + std::to_string(i));
    Check("single column, xycut", OrderOf(lines, "xycut", nullptr), expected);
  }

  // 3. Full-width title above two columns.
  {
    std::vector<pocr::TextLine> lines;
    lines.push_back(Line("TITLE", 60, 60, 900, 40));
    for (int i = 0; i < 8; ++i) {
      lines.push_back(Line("L" + std::to_string(i + 1), 60, 130 + i * 30, 400));
      lines.push_back(Line("R" + std::to_string(i + 1), 520, 130 + i * 30, 380));
    }
    std::vector<std::string> expected{"TITLE"};
    for (int i = 1; i <= 8; ++i) expected.push_back("L" + std::to_string(i));
    for (int i = 1; i <= 8; ++i) expected.push_back("R" + std::to_string(i));
    Check("title + two columns", OrderOf(lines, "xycut", nullptr), expected);
  }

  // 4. Magazine page: illustration band, then three columns.
  //
  // The widest full-width corridor is the one between the illustration band
  // (right column of text + caption + signature) and the three columns below,
  // so the columns are no longer interleaved line by line. Inside the band the
  // caption is the left-most block, hence it is emitted first.
  {
    const auto lines = MagazinePage();
    std::vector<std::string> expected{"CAPTION"};
    for (int i = 1; i <= 21; ++i) expected.push_back("T" + std::to_string(i));
    expected.push_back("SIGN");
    for (const char *c : {"BL", "BM", "BR"}) {
      for (int i = 1; i <= 21; ++i) expected.push_back(std::string(c) + std::to_string(i));
    }
    Check("magazine page, xycut", OrderOf(lines, "xycut", nullptr), expected);

    // cols:3 is the crude escape hatch: equal thirds of the content extent.
    // The caption shares the middle band and the top text is merged into the
    // right column, so the result is column-major rather than flow-correct.
    const std::vector<std::string> forced = OrderOf(lines, "cols:3", nullptr);
    CheckSorted("magazine page, cols:3 keeps every line", forced,
                AllLines(lines));
    std::vector<std::string> forced_expected;
    for (int i = 1; i <= 21; ++i) {
      forced_expected.push_back("BL" + std::to_string(i));
    }
    forced_expected.push_back("CAPTION");
    for (int i = 1; i <= 21; ++i) {
      forced_expected.push_back("BM" + std::to_string(i));
    }
    for (int i = 1; i <= 21; ++i) {
      forced_expected.push_back("T" + std::to_string(i));
    }
    forced_expected.push_back("SIGN");
    for (int i = 1; i <= 21; ++i) {
      forced_expected.push_back("BR" + std::to_string(i));
    }
    Check("magazine page, cols:3", forced, forced_expected);
  }

  // 5. Invalid / edge-case modes.
  {
    std::string error;
    const auto order = OrderOf(MagazinePage(), "bogus", &error);
    if (error.empty()) {
      ++g_failures;
      std::cerr << "FAIL unknown mode did not report an error\n";
    } else {
      std::cout << "ok   unknown mode reports an error\n";
    }
    CheckSorted("unknown mode falls back to xycut", order,
                AllLines(MagazinePage()));

    error.clear();
    OrderOf(MagazinePage(), "cols:0", &error);
    if (error.empty()) {
      ++g_failures;
      std::cerr << "FAIL cols:0 did not report an error\n";
    } else {
      std::cout << "ok   cols:0 reports an error\n";
    }

    Check("empty input", OrderOf({}, "xycut", nullptr), {});
  }

  if (g_failures == 0) {
    std::cout << "\nall reading order tests passed\n";
    return 0;
  }
  std::cerr << "\n" << g_failures << " test(s) failed\n";
  return 1;
}
