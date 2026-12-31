// pocr - HTTP/HTTPS image download via WinHTTP (Win32 API, no external deps)
#pragma once

#include <opencv2/opencv.hpp>

#include <string>

// Downloads an image from an http:// or https:// URL into a BGR cv::Mat.
// Redirects are followed and TLS certificates are validated by WinHTTP.
// The image type is sniffed from the response body, so the URL does not need
// a file extension. Returns false and fills `error` on failure.
bool UrlDownloadImage(const std::string &url, cv::Mat &out_img,
                      std::string *error = nullptr);
