#include "thumbnail.h"

#include <png.h>

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <string>

#include "decoder.h"

int runThumbnailer(int argc, char** argv) {
    if (argc != 5) {
        std::fprintf(stderr, "使い方: iv --thumbnail <大きさ> <入力> <出力 PNG>\n");
        return 2;
    }
    const int size = std::atoi(argv[2]);
    if (size <= 0) {
        std::fprintf(stderr, "大きさが不正です: %s\n", argv[2]);
        return 2;
    }
    // 長辺を size 以下にする。デコーダは整数分の 1 で縮小するので、size よりやや小さくなることがある
    std::string error;
    std::shared_ptr<Image> img = decodeImage(std::filesystem::u8path(argv[3]), size, error);
    if (!img) {
        std::fprintf(stderr, "%s: %s\n", argv[3], error.c_str());
        return 1;
    }
    png_image png{};
    png.version = PNG_IMAGE_VERSION;
    png.width = static_cast<png_uint_32>(img->width);
    png.height = static_cast<png_uint_32>(img->height);
    png.format = PNG_FORMAT_RGBA;
    if (!png_image_write_to_file(&png, argv[4], 0, img->pixels.data(), img->width * 4, nullptr)) {
        std::fprintf(stderr, "PNG 書き出し失敗: %s\n", png.message);
        return 1;
    }
    return 0;
}
