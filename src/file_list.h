#pragma once

#include <filesystem>
#include <vector>

struct DirectoryListing {
    // 拡張子で対応画像と分かったファイル（自然順）
    std::vector<std::filesystem::path> images;
    // 拡張子では判断できず、中身を見ないと分からないファイル（拡張子なし・見慣れない拡張子）
    std::vector<std::filesystem::path> unknown;
};

// ディレクトリ内のファイルを、拡張子で対応画像と分かるものと、中身の判定が必要なものに分ける。
// 明らかに画像でない拡張子（.txt や .mp4 など）や、未対応の画像形式は unknown に入れない
DirectoryListing scanDirectory(const std::filesystem::path& dir);

// 自然順（"img2" < "img10"、大文字小文字は区別しない）に並べる
void sortNatural(std::vector<std::filesystem::path>& files);
