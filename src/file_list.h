#pragma once

#include <filesystem>
#include <vector>

// ディレクトリ内の対応画像を自然順（"img2" < "img10"）で列挙する
std::vector<std::filesystem::path> listImagesInDirectory(const std::filesystem::path& dir);
