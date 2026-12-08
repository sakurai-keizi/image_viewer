#pragma once

#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

// デコード済み画像。pixels は RGBA8 でパディングなし
struct Image {
    int width = 0;
    int height = 0;
    std::vector<uint8_t> pixels;

    size_t bytes() const { return pixels.size(); }
};

// 拡張子から対応形式かどうかを判定する
bool isSupportedImage(const std::filesystem::path& path);

// ファイル先頭のマジックナンバーで、対応形式（JPEG / PNG / WebP / BMP / HEIC / AVIF）かどうかを判定する。
// 拡張子が無い・違うファイル用。先頭 12 バイトだけを読む
bool hasSupportedSignature(const std::filesystem::path& path);

// 画像ファイルを RGBA8 にデコードする。
// 縦横どちらかが max_dim を超える場合は、GPU テクスチャに載る大きさまで縮小する。
// 失敗時は nullptr を返し、error に理由を入れる。
std::shared_ptr<Image> decodeImage(const std::filesystem::path& path, int max_dim,
                                   std::string& error);

// メモリ上の画像データをデコードする。挙動は decodeImage と同じ
std::shared_ptr<Image> decodeImageData(const std::vector<uint8_t>& data, int max_dim,
                                       std::string& error);
