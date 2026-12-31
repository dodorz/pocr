// pocr - PaddleOCR 3.x Windows OCR CLI
// Apache-2.0 (official cpp_infer src is Apache-2.0)
#include <gflags/gflags.h>

#include <windows.h>
#include <shlobj.h>
#include <shellapi.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <sstream>
#include <string>
#include <unordered_map>
#include <vector>

#include <opencv2/opencv.hpp>

#ifndef POCR_VERSION
#define POCR_VERSION "dev"
#endif

#include "clipboard.h"
#include "pdf_reader.h"
#include "reading_order.h"
#include "url_reader.h"
#include "src/api/pipelines/ocr.h"
#include "src/pipelines/ocr/result.h"
#include "src/utils/args.h"
#include "src/utils/yaml_config.h"

DEFINE_string(model, "small", "Model tier: tiny / small / medium.");
DEFINE_string(models_dir, "models", "Root directory of OCR model packages.");
DEFINE_bool(download_models, false,
            "Download OCR models and exit.");
DEFINE_string(model_size, "",
              "Model size to download: tiny / small / medium / all.");
DEFINE_string(download_dir, "localappdata",
              "Download destination: localappdata / cwd / PATH.");
DEFINE_string(pipeline_config, "",
              "Path to the PaddleX OCR pipeline config (default: "
              "<pocr.exe dir>/configs/OCR.yaml).");
DEFINE_bool(mkldnn, false,
            "Enable oneDNN/MKLDNN acceleration (can be incompatible with "
            "PP-OCRv6 models on some Paddle versions).");
DEFINE_string(out, "",
              "Output directory for text files (default: same dir as input).");
DEFINE_bool(merge, false, "Merge all results into a single text file.");
DEFINE_bool(clipboard, false,
            "Read image from clipboard instead of positional input.");
DEFINE_bool(to_clipboard, false, "Write recognized text to clipboard.");
DEFINE_double(pdf_scale, 2.0, "PDF page render scale (1.0-4.0).");

// Text detection tuning. The defaults (0 / "" / negative) mean "keep whatever
// the pipeline configuration says". PP-OCRv6 detection models expect the long
// side of the page to be about 960px, otherwise the detector runs far outside
// its training scale and the detected boxes lose the beginning of the lines.
DEFINE_int32(det_limit_side_len, 0,
             "Text detection input size limit (0 = pipeline config, "
             "PP-OCRv6 wants 960).");
DEFINE_string(det_limit_type, "",
              "Text detection size limit type: max / min "
              "(empty = pipeline config).");
DEFINE_double(det_thresh, -1.0,
              "Text detection binarization threshold (<0 = pipeline config).");
DEFINE_double(det_box_thresh, -1.0,
              "Text detection box score threshold (<0 = pipeline config).");
DEFINE_double(det_unclip_ratio, -1.0,
              "Text detection box expansion ratio (<0 = pipeline config).");
DEFINE_bool(no_unwarp, false,
            "Disable the UVDoc document unwarping preprocessor.");
DEFINE_bool(no_textline_orientation, false,
            "Disable the text line orientation classifier.");
DEFINE_string(debug_dir, "",
              "Write the detected boxes and the cropped text lines into this "
              "directory.");
// Reading order. The detector only sorts boxes top-to-bottom, which turns a
// multi-column page into a line-by-line interleaving of the columns; the
// default rebuilds the order from the box geometry (recursive XY-cut).
DEFINE_string(reading_order, "xycut",
              "Reading order: xycut (auto layout analysis) / row (legacy "
              "top-to-bottom, interleaves columns) / cols:N (force N columns).");

// Single-letter aliases
DEFINE_bool(c, false, "Alias for --clipboard");
DEFINE_bool(t, false, "Alias for --to-clipboard");
DEFINE_bool(m, false, "Alias for --merge");
DEFINE_string(M, "", "Alias for --model (tiny/small/medium)");

namespace fs = std::filesystem;

namespace {

const std::vector<std::string> kImageExts = {
    ".png", ".jpg", ".jpeg", ".bmp", ".webp", ".tif", ".tiff"};

std::string ToLower(std::string s) {
  for (auto &c : s) c = static_cast<char>(std::tolower(c));
  return s;
}

bool HasExt(const std::string &path, const std::vector<std::string> &exts) {
  const std::string ext = ToLower(fs::path(path).extension().string());
  for (const auto &e : exts) {
    if (ext == e) return true;
  }
  return false;
}

bool IsUrl(const std::string &input) {
  const std::string lower = ToLower(input);
  return lower.rfind("http://", 0) == 0 || lower.rfind("https://", 0) == 0;
}

// Derives a safe output file stem from an image URL, e.g.
// https://host/a/scan.png?size=2 -> scan
std::string UrlStem(const std::string &url) {
  std::string path = url;
  const size_t scheme_end = path.find("://");
  if (scheme_end != std::string::npos) path.erase(0, scheme_end + 3);
  const size_t query = path.find_first_of("?#");
  if (query != std::string::npos) path.erase(query);
  while (!path.empty() && (path.back() == '/' || path.back() == '\\')) {
    path.pop_back();
  }
  // Parse the last segment manually: std::filesystem::path applies Windows
  // drive-letter rules to strings like host:port/...
  const size_t slash = path.find_last_of("/\\");
  const std::string name =
      slash == std::string::npos ? path : path.substr(slash + 1);
  const size_t dot = name.find_last_of('.');
  std::string stem = dot == std::string::npos ? name : name.substr(0, dot);
  // Percent-encoded bytes stay as-is; strip anything Windows cannot store.
  const std::string invalid = "<>:\"/\\|?*";
  for (auto &c : stem) {
    if (static_cast<unsigned char>(c) < 0x20 ||
        invalid.find(c) != std::string::npos) {
      c = '_';
    }
  }
  while (!stem.empty() && (stem.back() == ' ' || stem.back() == '.')) {
    stem.pop_back();
  }
  if (stem.empty() || stem == "." || stem == "..") stem = "url";
  return stem;
}

std::string ModelDir(const std::string &root, const std::string &name) {
  return (fs::path(root) / name).string();
}

// The upstream C++ API normally locates this file through __FILE__. That only
// works in a source checkout, not in the standalone release archive.
fs::path ExecutableDir() {
  std::vector<wchar_t> path(MAX_PATH);
  const DWORD length = GetModuleFileNameW(nullptr, path.data(),
                                           static_cast<DWORD>(path.size()));
  if (length == 0 || length == path.size()) return {};
  return fs::path(std::wstring(path.data(), length)).parent_path();
}

fs::path DocumentsDir() {
  PWSTR path = nullptr;
  const HRESULT result =
      SHGetKnownFolderPath(FOLDERID_Documents, KF_FLAG_DEFAULT, nullptr, &path);
  if (SUCCEEDED(result) && path != nullptr) {
    fs::path documents(path);
    CoTaskMemFree(path);
    return documents;
  }
  if (path != nullptr) CoTaskMemFree(path);
  std::cerr << "[warn] pocr: cannot locate Documents folder; using current "
               "directory\n";
  return fs::current_path();
}

bool MoveToRecycleBin(const fs::path &path) {
  std::wstring from = path.wstring();
  from.push_back(L'\0');  // SHFileOperation requires a double-null string.
  SHFILEOPSTRUCTW operation{};
  operation.wFunc = FO_DELETE;
  operation.pFrom = from.c_str();
  operation.fFlags = FOF_ALLOWUNDO | FOF_NOCONFIRMATION | FOF_NOERRORUI |
                     FOF_SILENT;
  const int result = SHFileOperationW(&operation);
  return result == 0 && !operation.fAnyOperationsAborted;
}

fs::path LocalAppDataModelsDir() {
  std::vector<wchar_t> value(32768);
  const DWORD length = GetEnvironmentVariableW(
      L"LOCALAPPDATA", value.data(), static_cast<DWORD>(value.size()));
  if (length == 0 || length >= value.size()) return {};
  return fs::path(std::wstring(value.data(), length)) / "pocr" / "models";
}

std::vector<std::string> ModelNamesForSize(const std::string &size) {
  std::vector<std::string> names = {"PP-LCNet_x1_0_doc_ori_infer",
                                    "UVDoc_infer",
                                    "PP-LCNet_x1_0_textline_ori_infer"};
  const std::vector<std::string> sizes =
      size == "all" ? std::vector<std::string>{"tiny", "small", "medium"}
                     : std::vector<std::string>{size};
  for (const auto &model_size : sizes) {
    names.push_back("PP-OCRv6_" + model_size + "_det_infer");
    names.push_back("PP-OCRv6_" + model_size + "_rec_infer");
  }
  return names;
}

bool IsValidModelSize(const std::string &size) {
  return size == "tiny" || size == "small" || size == "medium" ||
         size == "all";
}

bool HasModelsForSize(const fs::path &models_dir, const std::string &size) {
  for (const auto &name : ModelNamesForSize(size)) {
    if (!fs::is_directory(models_dir / name)) return false;
  }
  return true;
}

bool HasRequiredModels(const fs::path &models_dir) {
  return HasModelsForSize(models_dir, FLAGS_model);
}

std::string ResolveModelsDir() {
  // In a release package, models are installed next to pocr.exe.
  if (FLAGS_models_dir == "models") {
    const fs::path exe_models = ExecutableDir() / "models";
    const fs::path local_models = LocalAppDataModelsDir();
    const fs::path cwd_models = fs::path("models");
    const fs::path candidates[] = {exe_models, local_models, cwd_models};
    for (const auto &candidate : candidates) {
      if (HasRequiredModels(candidate)) return candidate.string();
    }
    for (const auto &candidate : candidates) {
      if (fs::is_directory(candidate)) return candidate.string();
    }
    // Auto-download uses the per-user location, so it does not require
    // administrator privileges and does not modify the installation folder.
    return local_models.string();
  }
  return FLAGS_models_dir;
}

bool DownloadModels(const fs::path &models_dir, const std::string &size) {
  if (!IsValidModelSize(size) || size.empty()) {
    std::cerr << "error: invalid download model size: " << size
              << ". Choose tiny, small, medium, or all.\n";
    return false;
  }
  if (models_dir.empty()) {
    std::cerr << "error: LOCALAPPDATA is not available; cannot choose a model "
                 "download directory.\n";
    return false;
  }
  std::error_code dir_error;
  fs::create_directories(models_dir, dir_error);
  if (!fs::is_directory(models_dir)) {
    std::cerr << "error: cannot create model directory: " << models_dir;
    if (dir_error) std::cerr << " (" << dir_error.message() << ")";
    std::cerr << "\n";
    return false;
  }
  const std::string base_url =
      "https://paddle-model-ecology.bj.bcebos.com/"
      "paddlex/official_inference_model/paddle3.0.0/";
  for (const auto &name : ModelNamesForSize(size)) {
    const fs::path model_dir = models_dir / name;
    if (fs::is_directory(model_dir)) continue;
    const fs::path archive = models_dir / (name + ".tar");
    const std::string archive_arg = "\"" + archive.string() + "\"";
    const std::string url_arg = "\"" + base_url + name + ".tar\"";
    std::cout << "Downloading " << name << "...\n";
    const std::string download = "curl.exe -fL --retry 3 -o " + archive_arg +
                                 " " + url_arg;
    if (std::system(download.c_str()) != 0) {
      std::cerr << "error: failed to download " << name << "\n";
      std::error_code ignored;
      fs::remove(archive, ignored);  // drop the partial archive
      return false;
    }
    const std::string extract = "tar.exe -xf " + archive_arg + " -C \"" +
                                models_dir.string() + "\"";
    if (std::system(extract.c_str()) != 0) {
      std::cerr << "error: failed to extract " << name << "\n";
      std::error_code ignored;
      fs::remove(archive, ignored);
      return false;
    }
    if (!fs::is_directory(model_dir)) {
      std::cerr << "error: extraction did not create model directory: "
                << model_dir << "\n";
      return false;
    }
    if (!MoveToRecycleBin(archive)) {
      std::cerr << "[warn] pocr: could not move downloaded archive to the "
                   "Recycle Bin: "
                << archive << "\n";
    }
  }
  return HasModelsForSize(models_dir, size);
}

fs::path ResolveDownloadDir() {
  if (FLAGS_download_dir == "localappdata") return LocalAppDataModelsDir();
  if (FLAGS_download_dir == "cwd") return fs::current_path() / "models";
  return fs::path(FLAGS_download_dir);
}

bool DownloadModelsCommand() {
  std::string size = FLAGS_model_size;
  if (size.empty()) {
    std::cerr << "Choose model size to download [tiny/small/medium/all]: ";
    std::getline(std::cin, size);
  }
  if (!IsValidModelSize(size)) {
    std::cerr << "error: invalid download model size: " << size
              << ". Choose tiny, small, medium, or all.\n";
    return false;
  }
  const fs::path destination = ResolveDownloadDir();
  std::cout << "Download destination: " << destination << "\n";
  return DownloadModels(destination, size);
}

bool EnsureModels(std::string &models_dir, bool model_explicit) {
  if (HasRequiredModels(models_dir)) return true;

  // An explicitly supplied directory is never populated implicitly.
  if (FLAGS_models_dir != "models") {
    std::cerr << "error: required OCR models are missing from: " << models_dir
              << "\n";
    return false;
  }

  if (!model_explicit) {
    std::cerr << "OCR models were not found in the standard locations.\n"
              << "Choose model size [tiny/small/medium] (default: "
              << FLAGS_model << "): ";
    std::string choice;
    std::getline(std::cin, choice);
    if (!choice.empty()) FLAGS_model = choice;
    if (FLAGS_model != "tiny" && FLAGS_model != "small" &&
        FLAGS_model != "medium") {
      std::cerr << "error: invalid model size: " << FLAGS_model
                << ". Choose tiny, small, or medium.\n";
      return false;
    }
  }

  // Re-resolve after a possible model-size choice: another standard location
  // may already contain the selected model.
  models_dir = ResolveModelsDir();
  if (HasRequiredModels(models_dir)) return true;

  std::cerr << "Download the " << FLAGS_model
            << " models to %LOCALAPPDATA%\\pocr\\models now? [Y/n] ";
  std::string answer;
  std::getline(std::cin, answer);
  if (!answer.empty() && answer != "y" && answer != "Y" && answer != "yes" &&
      answer != "YES") {
    std::cerr << "Model download cancelled.\n";
    return false;
  }
  models_dir = LocalAppDataModelsDir().string();
  return DownloadModels(models_dir, FLAGS_model);
}

std::string ResolvePipelineConfig() {
  if (!FLAGS_pipeline_config.empty()) {
    if (fs::is_regular_file(FLAGS_pipeline_config)) return FLAGS_pipeline_config;
    std::cerr << "error: pipeline config does not exist: "
              << FLAGS_pipeline_config << "\n";
    return {};
  }

  const fs::path exe_config = ExecutableDir() / "configs" / "OCR.yaml";
  if (fs::is_regular_file(exe_config)) return exe_config.string();

  // Also allow an unpacked config directory when pocr.exe is invoked via PATH.
  const fs::path cwd_config = fs::path("configs") / "OCR.yaml";
  if (fs::is_regular_file(cwd_config)) return cwd_config.string();

  std::cerr << "error: OCR pipeline config not found. Expected " << exe_config
            << "; reinstall the complete pocr package or pass "
               "--pipeline-config <path-to-OCR.yaml>.\n";
  return {};
}

// Loads the pipeline YAML and applies the command line overrides. The result
// is the flattened key/value map that the OCR pipeline understands.
std::unordered_map<std::string, std::string> BuildPipelineConfig(
    const std::string &config_path) {
  YamlConfig config(config_path);
  std::unordered_map<std::string, std::string> &data = config.Data();
  auto set_value = [&data](const std::string &key, const std::string &value) {
    auto it = data.find(key);
    if (it != data.end()) {
      it->second = value;
    } else {
      data[key] = value;
    }
  };

  if (FLAGS_det_limit_side_len > 0) {
    set_value("SubModules.TextDetection.limit_side_len",
              std::to_string(FLAGS_det_limit_side_len));
  }
  if (!FLAGS_det_limit_type.empty()) {
    set_value("SubModules.TextDetection.limit_type", FLAGS_det_limit_type);
  }
  if (FLAGS_det_thresh >= 0.0) {
    set_value("SubModules.TextDetection.thresh", std::to_string(FLAGS_det_thresh));
  }
  if (FLAGS_det_box_thresh >= 0.0) {
    set_value("SubModules.TextDetection.box_thresh",
              std::to_string(FLAGS_det_box_thresh));
  }
  if (FLAGS_det_unclip_ratio >= 0.0) {
    set_value("SubModules.TextDetection.unclip_ratio",
              std::to_string(FLAGS_det_unclip_ratio));
  }
  if (FLAGS_no_unwarp) {
    set_value("SubPipelines.DocPreprocessor.use_doc_unwarping", "False");
  }
  if (FLAGS_no_textline_orientation) {
    set_value("use_textline_orientation", "False");
  }
  return data;
}

// Dumps the detected boxes together with the cropped text lines. This makes
// it possible to tell whether characters are lost during detection (the crop
// is already missing them) or during recognition.
void DumpDebugOutput(const std::string &dir, const std::string &name,
                     const OCRPipelineResult &res,
                     const std::vector<size_t> &order) {
  std::error_code ec;
  fs::create_directories(dir, ec);
  if (ec) {
    std::cerr << "[warn] pocr: cannot create debug directory: " << dir << "\n";
    return;
  }
  const cv::Mat &image = res.doc_preprocessor_res.output_image;
  if (image.empty()) return;

  std::vector<int> rank(res.rec_texts.size(), -1);
  for (size_t i = 0; i < order.size(); ++i) {
    if (order[i] < rank.size()) rank[order[i]] = static_cast<int>(i);
  }

  std::ostringstream table;
  table << "index\tread_order\tleft\ttop\tright\tbottom\tscore\ttext\n";
  for (size_t i = 0; i < res.rec_boxes.size() && i < res.rec_texts.size(); ++i) {
    const std::array<float, 4> &box = res.rec_boxes[i];
    const int left = std::max(0, static_cast<int>(std::lround(box[0])));
    const int top = std::max(0, static_cast<int>(std::lround(box[1])));
    const int right = std::min(image.cols, static_cast<int>(std::lround(box[2])));
    const int bottom = std::min(image.rows, static_cast<int>(std::lround(box[3])));
    if (right <= left || bottom <= top) continue;
    const cv::Mat crop =
        image(cv::Rect(left, top, right - left, bottom - top)).clone();
    const std::string file =
        name + "_" + std::to_string(i) + "_" +
        std::to_string(left) + "-" + std::to_string(top) + ".png";
    cv::imwrite((fs::path(dir) / file).string(), crop);
    table << i << "\t" << rank[i] << "\t" << left << "\t" << top << "\t" << right
          << "\t" << bottom
          << "\t" << (i < res.rec_scores.size() ? res.rec_scores[i] : 0.0f) << "\t"
          << res.rec_texts[i] << "\n";
  }
  std::ofstream ofs((fs::path(dir) / (name + ".tsv")).string(), std::ios::binary);
  if (ofs) ofs << table.str();
}

void PrintHelp() {
  std::cout
      << "pocr - local OCR command-line tool\n\n"
      << "Usage:\n"
      << "  pocr [options] <image|pdf|dir|url> [more inputs...]\n"
      << "  pocr [options] --clipboard\n\n"
      << "Options:\n"
      << "  --model tiny|small|medium   OCR model tier (default: small)\n"
      << "  --models-dir DIR            Model root directory (default: auto)\n"
      << "  --download-models           Download models and exit\n"
      << "  --model-size SIZE           Download size: tiny/small/medium/all\n"
      << "  --download-dir DEST         Download to localappdata/cwd/PATH\n"
      << "  --pipeline-config FILE      OCR pipeline YAML path\n"
      << "  --lang LANG                 Recognition language (default: ch)\n"
      << "  --cpu-threads N             CPU inference threads (default: 8)\n"
      << "  --out DIR                   Output directory\n"
      << "  --merge                     Merge results into pocr_output.txt\n"
      << "  --clipboard                 Read an image from the clipboard\n"
      << "  --to-clipboard              Write recognized text to the clipboard\n"
      << "  --version                   Show version and exit\n"
      << "  --mkldnn                    Enable oneDNN acceleration\n"
      << "  --det-limit-side-len N      Detection input size limit (0 = config, "
         "PP-OCRv6 wants 960)\n"
      << "  --det-limit-type max|min    Detection size limit type (default max)\n"
      << "  --det-thresh F              Detection binarization threshold\n"
      << "  --det-box-thresh F          Detection box score threshold\n"
      << "  --det-unclip-ratio F        Detection box expansion ratio\n"
      << "  --no-unwarp                 Disable the UVDoc unwarping preprocessor\n"
      << "  --no-textline-orientation   Disable the text line orientation model\n"
      << "  --debug-dir DIR             Dump detected boxes and cropped lines\n"
      << "  --reading-order MODE        xycut (default) / row / cols:N\n\n"
      << "Short options:\n"
      << "  -c  same as --clipboard\n"
      << "  -t  same as --to-clipboard\n"
      << "  -m  same as --merge\n"
      << "  -M  same as --model\n"
      << "  -ct / -cmt  short boolean options can be combined\n\n"
      << "Examples:\n"
      << "  pocr image.png\n"
      << "  pocr https://example.com/scan.png\n"
      << "  pocr -ct\n"
      << "  pocr -M tiny image.png --out results\n"
      << "  pocr folder --merge --out results\n"
      << "  pocr --download-models --model-size tiny\n"
      << "  pocr --download-models --model-size all --download-dir cwd\n";
}

bool IsHelpRequest(int argc, char *argv[]) {
  for (int i = 1; i < argc; ++i) {
    if (std::string(argv[i]) == "--help" || std::string(argv[i]) == "-h") {
      return true;
    }
  }
  return false;
}

bool IsVersionRequest(int argc, char *argv[]) {
  for (int i = 1; i < argc; ++i) {
    if (std::string(argv[i]) == "--version") return true;
  }
  return false;
}

bool HasModelOption(int argc, char *argv[]) {
  for (int i = 1; i < argc; ++i) {
    const std::string arg(argv[i]);
    if (arg == "--model" || arg.rfind("--model=", 0) == 0 ||
        arg == "-M" || (arg.size() > 2 && arg.rfind("-M", 0) == 0)) {
      return true;
    }
  }
  return false;
}

bool IsShortFlagCluster(const std::string &arg) {
  if (arg.size() < 3 || arg[0] != '-' || arg[1] == '-') return false;
  return std::all_of(arg.begin() + 1, arg.end(), [](char c) {
    return c == 'c' || c == 't' || c == 'm';
  });
}

void ExpandShortFlagClusters(int &argc, char **&argv,
                             std::vector<std::string> &storage,
                             std::vector<char *> &pointers) {
  storage.reserve(argc);
  for (int i = 0; i < argc; ++i) {
    const std::string arg(argv[i]);
    if (IsShortFlagCluster(arg)) {
      for (size_t j = 1; j < arg.size(); ++j) {
        storage.push_back("-" + arg.substr(j, 1));
      }
    } else {
      storage.push_back(arg);
    }
  }
  pointers.reserve(storage.size());
  for (auto &arg : storage) pointers.push_back(arg.data());
  argc = static_cast<int>(pointers.size());
  argv = pointers.data();
}

PaddleOCRParams BuildParams(const std::string &models_dir) {
  const std::string det = "PP-OCRv6_" + FLAGS_model + "_det";
  const std::string rec = "PP-OCRv6_" + FLAGS_model + "_rec";
  const std::string &mdir = models_dir;

  PaddleOCRParams p;
  p.doc_orientation_classify_model_name = "PP-LCNet_x1_0_doc_ori";
  p.doc_orientation_classify_model_dir =
      ModelDir(mdir, "PP-LCNet_x1_0_doc_ori_infer");
  p.doc_unwarping_model_name = "UVDoc";
  p.doc_unwarping_model_dir = ModelDir(mdir, "UVDoc_infer");
  p.text_detection_model_name = det;
  p.text_detection_model_dir = ModelDir(mdir, det + "_infer");
  p.textline_orientation_model_name = "PP-LCNet_x1_0_textline_ori";
  p.textline_orientation_model_dir =
      ModelDir(mdir, "PP-LCNet_x1_0_textline_ori_infer");
  p.text_recognition_model_name = rec;
  p.text_recognition_model_dir = ModelDir(mdir, rec + "_infer");
  p.lang = FLAGS_lang.empty() ? std::string("ch") : FLAGS_lang;
  p.device = "cpu";
  p.cpu_threads = std::stoi(FLAGS_cpu_threads);
  p.enable_mkldnn = FLAGS_mkldnn;
  return p;
}

// Write an image to a temp file, return its path.
std::string SaveTempImage(const cv::Mat &img, fs::path &tmp_dir,
                          const std::string &name) {
  const fs::path p = tmp_dir / name;
  cv::imwrite(p.string(), img);
  return p.string();
}

// Collect image paths: expand dirs recursively, render PDFs to temp images.
void ExpandInputs(const std::vector<std::string> &raw_inputs,
                  std::vector<std::string> &out_images,
                  std::vector<std::string> &out_display,
                  fs::path &tmp_dir) {
  for (const auto &raw : raw_inputs) {
    if (IsUrl(raw)) {
      cv::Mat img;
      std::string error;
      if (!UrlDownloadImage(raw, img, &error)) {
        std::cerr << "[warn] pocr: failed to download " << raw << ": "
                  << error << "\n";
        continue;
      }
      const std::string tmp =
          SaveTempImage(img, tmp_dir,
                        "url_" + std::to_string(out_images.size()) + ".png");
      out_images.push_back(tmp);
      out_display.push_back(raw);
      continue;
    }

    fs::path p(raw);
    std::error_code ec;
    if (fs::is_directory(p, ec)) {
      std::vector<std::string> found;
      for (const auto &entry : fs::recursive_directory_iterator(p, ec)) {
        if (ec) break;
        if (!entry.is_regular_file(ec)) continue;
        const std::string path = entry.path().string();
        if (HasExt(path, kImageExts)) found.push_back(path);
      }
      std::sort(found.begin(), found.end());
      for (const auto &f : found) {
        out_images.push_back(f);
        out_display.push_back(f);
      }
      continue;
    }
    if (!fs::is_regular_file(p, ec)) {
      std::cerr << "[warn] pocr: skip non-existent input: " << raw << "\n";
      continue;
    }
    const std::string lower = ToLower(p.extension().string());
    if (lower == ".pdf") {
      std::vector<cv::Mat> pages;
      if (!PdfRenderPages(raw, FLAGS_pdf_scale, pages)) {
        std::cerr << "[warn] pocr: failed to open PDF: " << raw << "\n";
        continue;
      }
      for (size_t i = 0; i < pages.size(); ++i) {
        const std::string tmp =
            SaveTempImage(pages[i], tmp_dir,
                          "pdf_" + std::to_string(reinterpret_cast<uintptr_t>(
                                        p.c_str())) +
                              "_p" + std::to_string(i) + ".png");
        out_images.push_back(tmp);
        out_display.push_back(raw + " (page " + std::to_string(i + 1) + ")");
      }
    } else if (HasExt(raw, kImageExts)) {
      out_images.push_back(raw);
      out_display.push_back(raw);
    } else {
      std::cerr << "[warn] pocr: unsupported file type: " << raw << "\n";
    }
  }
}

// Returns the indices of res.rec_texts in reading order. Without usable boxes
// the engine order (already top-to-bottom) is kept.
std::vector<size_t> ReadingOrderIndices(const OCRPipelineResult &res) {
  std::vector<size_t> order;
  const size_t count = res.rec_texts.size();
  if (res.rec_boxes.size() < count) {
    for (size_t i = 0; i < count; ++i) order.push_back(i);
    return order;
  }

  std::vector<pocr::TextLine> lines;
  lines.reserve(count);
  for (size_t i = 0; i < count; ++i) {
    const std::array<float, 4> &box = res.rec_boxes[i];
    lines.push_back({box[0], box[1], box[2], box[3], res.rec_texts[i]});
  }

  std::string error;
  order = pocr::ReorderTextLines(lines, FLAGS_reading_order, &error);
  if (!error.empty()) {
    std::cerr << "[warn] pocr: reading order: " << error
              << "; using the automatic layout analysis\n";
  }
  return order;
}

std::vector<std::string> ResultLines(const OCRPipelineResult &res,
                                     const std::vector<size_t> &order) {
  std::vector<std::string> lines;
  lines.reserve(order.size());
  for (const size_t index : order) {
    if (index >= res.rec_texts.size()) continue;
    if (res.rec_texts[index].empty()) continue;
    lines.push_back(res.rec_texts[index]);
  }
  return lines;
}

bool WriteTextFile(const std::string &path, const std::string &content) {
  std::ofstream ofs(path, std::ios::binary);
  if (!ofs) return false;
  ofs << content;
  return true;
}

}  // namespace

int main(int argc, char *argv[]) {
  gflags::SetUsageMessage(
      "pocr [options] <image|pdf|dir|url> [more inputs...]\n"
      "  OCR via PaddleOCR 3.x (PP-OCRv6). "
      "Outputs one .txt per input, or one merged file with --merge.\n"
      "  -c          read image from clipboard (--clipboard)\n"
      "  -t          write recognized text to clipboard (--to-clipboard)\n"
      "  -m          merge results into one txt (--merge)\n"
      "  -M <tier>   model tier: tiny/small/medium (--model)\n"
      "  -c/-t/-m can be combined, e.g. -ct");

  if (IsVersionRequest(argc, argv)) {
    std::cout << "pocr " << POCR_VERSION << "\n";
    return 0;
  }

  if (IsHelpRequest(argc, argv)) {
    PrintHelp();
    return 0;
  }

  const bool model_explicit = HasModelOption(argc, argv);

  std::vector<std::string> expanded_args;
  std::vector<char *> expanded_argv;
  ExpandShortFlagClusters(argc, argv, expanded_args, expanded_argv);
  gflags::ParseCommandLineFlags(&argc, &argv, true);

  // Apply single-letter aliases
  if (FLAGS_c) FLAGS_clipboard = true;
  if (FLAGS_t) FLAGS_to_clipboard = true;
  if (FLAGS_m) FLAGS_merge = true;
  if (!FLAGS_M.empty()) FLAGS_model = FLAGS_M;

  if (FLAGS_download_models) {
    return DownloadModelsCommand() ? 0 : 1;
  }

  PdfGlobalInit();

  std::vector<std::string> raw_inputs;
  if (!FLAGS_input.empty()) raw_inputs.push_back(FLAGS_input);
  for (int i = 1; i < argc; ++i) raw_inputs.push_back(argv[i]);

  if (FLAGS_clipboard && raw_inputs.empty()) {
    raw_inputs.push_back("");  // sentinel for clipboard
  }
  if (raw_inputs.empty()) {
    std::cerr << "usage: pocr <image|pdf|dir|url> [--model=tiny|small|medium]\n"
                 "       pocr --clipboard [--to-clipboard]\n";
    return 1;
  }

  // Temp dir for clipboard image + PDF pages
  fs::path tmp_dir = fs::temp_directory_path() /
                     ("pocr_" + std::to_string(GetCurrentProcessId()));
  std::error_code ec;
  fs::create_directories(tmp_dir, ec);

  // Clipboard image
  bool from_clipboard = FLAGS_clipboard;
  if (FLAGS_clipboard) {
    cv::Mat img;
    if (!ClipboardReadImage(img)) {
      std::cerr << "error: clipboard has no image (CF_DIB)\n";
      return 1;
    }
    raw_inputs.clear();
    raw_inputs.push_back(SaveTempImage(img, tmp_dir, "clipboard.png"));
  }

  std::vector<std::string> images, display;
  ExpandInputs(raw_inputs, images, display, tmp_dir);
  if (from_clipboard && !display.empty()) {
    display[0] = "(clipboard)";
  }
  if (images.empty()) {
    std::cerr << "error: no recognizable inputs found\n";
    return 1;
  }

  // Build OCR engine once (all models loaded here)
  std::string models_dir = ResolveModelsDir();
  if (!EnsureModels(models_dir, model_explicit)) return 1;
  PaddleOCRParams params = BuildParams(models_dir);
  const std::string pipeline_config = ResolvePipelineConfig();
  if (pipeline_config.empty()) return 1;
  params.paddlex_config = BuildPipelineConfig(pipeline_config);
  PaddleOCR ocr(params);

  // Batch predict all images (models loaded once)
  std::vector<std::unique_ptr<BaseCVResult>> results;
  try {
    results = ocr.Predict(images);
  } catch (const std::exception &e) {
    std::cerr << "error: OCR failed: " << e.what() << "\n";
    return 1;
  }

  // Collect per-input text
  struct Item {
    std::string display;
    std::vector<std::string> lines;
  };
  std::vector<Item> items;
  for (size_t i = 0; i < results.size() && i < images.size(); ++i) {
    auto *ocr_res = dynamic_cast<OCRResult *>(results[i].get());
    if (!ocr_res) continue;
    const OCRPipelineResult &res = ocr_res->GetResult();
    const std::vector<size_t> order = ReadingOrderIndices(res);
    items.push_back({display[i], ResultLines(res, order)});
    if (!FLAGS_debug_dir.empty()) {
      std::string name = IsUrl(display[i])
                             ? UrlStem(display[i])
                             : fs::path(display[i]).stem().string();
      if (name.empty()) name = "input";
      DumpDebugOutput(FLAGS_debug_dir, name, res, order);
    }
  }

  // Output
  std::string merged;
  std::string clipboard_text;
  std::string out_dir = FLAGS_out;
  if (!out_dir.empty()) {
    fs::create_directories(out_dir, ec);
  }

  for (const auto &item : items) {
    if (!merged.empty()) merged += "\n";
    merged += "===== " + item.display + " =====\n";
    if (!clipboard_text.empty()) clipboard_text += "\n";
    for (const auto &l : item.lines) {
      merged += l + "\n";
      clipboard_text += l + "\n";
    }
  }

  if (FLAGS_to_clipboard) {
    if (!ClipboardWriteText(clipboard_text)) {
      std::cerr << "error: failed to write clipboard\n";
    }
  }

  if (FLAGS_merge) {
    fs::path out_file =
        out_dir.empty() ? fs::path("pocr_output.txt")
                        : fs::path(out_dir) / "pocr_output.txt";
    if (!WriteTextFile(out_file.string(), merged)) {
      std::cerr << "error: cannot write " << out_file << "\n";
      return 1;
    }
    std::cout << out_file.string() << "\n";
  } else {
    for (const auto &item : items) {
      std::string content;
      for (const auto &l : item.lines) content += l + "\n";
      const bool from_url = IsUrl(item.display);
      fs::path src(item.display);
      std::string stem = from_url ? UrlStem(item.display)
                                  : src.stem().string();
      if (stem == "(clipboard)") stem = "clipboard";
      fs::path out_file;
      if (out_dir.empty()) {
        fs::path parent;
        if (from_clipboard) {
          parent = DocumentsDir();
        } else if (from_url) {
          // A URL has no local input directory; write next to the cwd.
          parent = fs::current_path();
        } else {
          parent = src.parent_path();
          if (parent == tmp_dir) parent = fs::current_path();
        }
        out_file = parent / (stem + ".txt");
      } else {
        out_file = fs::path(out_dir) / (stem + ".txt");
      }
      if (!WriteTextFile(out_file.string(), content)) {
        std::cerr << "error: cannot write " << out_file << "\n";
        return 1;
      }
      std::cout << out_file.string() << "\n";
    }
  }

  // Cleanup temp files (keep if PCOR_KEEP_TMP=1 for debugging)
  std::error_code ignore;
  const char *keep = std::getenv("PCOR_KEEP_TMP");
  if (!keep || std::string(keep) != "1") {
    fs::remove_all(tmp_dir, ignore);
  }

  PdfGlobalShutdown();
  return 0;
}
