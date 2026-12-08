#include "decoder.h"

#include <SDL.h>
#include <png.h>
#include <libheif/heif.h>
#include <webp/decode.h>

#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <csetjmp>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <mutex>
#include <unordered_map>

// jpeglib.h は stdio.h の後に include する必要がある
#include <jpeglib.h>

namespace fs = std::filesystem;

namespace {

// デコーダに渡すファイル内容。mmap した領域と、メモリに読み込んだバッファの両方を指せる
struct ByteView {
    const uint8_t* ptr;
    size_t len;
    const uint8_t* data() const { return ptr; }
    size_t size() const { return len; }
};

bool readFile(const fs::path& path, std::vector<uint8_t>& out, std::string& error) {
    std::ifstream f(path, std::ios::binary | std::ios::ate);
    if (!f) {
        error = "ファイルを開けません";
        return false;
    }
    const std::streamsize size = f.tellg();
    if (size <= 0) {
        error = "空のファイルです";
        return false;
    }
    out.resize(static_cast<size_t>(size));
    f.seekg(0);
    if (!f.read(reinterpret_cast<char*>(out.data()), size)) {
        error = "読み込みに失敗しました";
        return false;
    }
    return true;
}

// ---- mmap による読み込み ----
//
// ファイル全体を読み終えてからデコードすると、ディスクの読み込みとデコードが直列になる。
// mmap なら OS の先読みがデコードと並行して進み、キャッシュに無いファイルでデコード完了が
// JPEG で約 27%、PNG で約 31% 早くなった（24MP の実測）。ファイルサイズ分の一時バッファも不要になる。
//
// ただし読んでいる最中にファイルが切り詰められると、範囲外のページに触れた時点で SIGBUS が届き、
// そのままではプロセスが落ちる。そこで SIGBUS を受けたら、切り詰められた部分を 0 埋めの
// 匿名ページで差し替えて処理を続けさせ、デコード後に結果を捨てて読み込みエラーとして扱う。
// longjmp で抜けると C++ のデストラクタやデコーダの後始末が飛ばされるため、この方式にしている。

struct GuardedRegion {
    uint8_t* begin = nullptr;
    size_t size = 0;  // ページ境界に切り上げたマッピング長
    volatile sig_atomic_t truncated = 0;
};

// SIGBUS は触れたスレッドに同期的に届くので、ワーカースレッドごとに監視範囲を持つ
thread_local GuardedRegion t_guard;
size_t g_page_size = 4096;

void onSigbus(int sig, siginfo_t* info, void*) {
    GuardedRegion& g = t_guard;
    auto* addr = static_cast<uint8_t*>(info->si_addr);
    if (g.begin && addr >= g.begin && addr < g.begin + g.size) {
        auto* from = reinterpret_cast<uint8_t*>(reinterpret_cast<uintptr_t>(addr) & ~(g_page_size - 1));
        // 切り詰められた部分以降を 0 埋めのページに差し替え、ハンドラから戻って処理を再開させる
        void* r = mmap(from, static_cast<size_t>(g.begin + g.size - from), PROT_READ,
                       MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
        if (r != MAP_FAILED) {
            g.truncated = 1;
            return;
        }
    }
    // 監視対象外（本物の不具合）は既定の動作に戻して落とし、コアダンプで調べられるようにする
    signal(sig, SIG_DFL);
}

void installSigbusHandler() {
    static std::once_flag once;
    std::call_once(once, [] {
        const long page = sysconf(_SC_PAGESIZE);
        if (page > 0) g_page_size = static_cast<size_t>(page);
        struct sigaction sa {};
        sa.sa_sigaction = onSigbus;
        sa.sa_flags = SA_SIGINFO;
        sigemptyset(&sa.sa_mask);
        if (sigaction(SIGBUS, &sa, nullptr) != 0) std::perror("sigaction(SIGBUS)");
    });
}

class MappedFile {
public:
    MappedFile() = default;
    MappedFile(const MappedFile&) = delete;
    MappedFile& operator=(const MappedFile&) = delete;
    ~MappedFile() {
        if (ptr_) munmap(ptr_, map_len_);
    }

    // 失敗時は false。mmap できないファイル（特殊なファイルシステム等）では fallback を true にする
    bool open(const fs::path& path, std::string& error, bool& fallback) {
        fallback = false;
        const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
        if (fd < 0) {
            error = "ファイルを開けません";
            return false;
        }
        struct stat st {};
        if (fstat(fd, &st) != 0 || st.st_size <= 0) {
            ::close(fd);
            error = "空のファイルです";
            return false;
        }
        size_ = static_cast<size_t>(st.st_size);
        map_len_ = (size_ + g_page_size - 1) & ~(g_page_size - 1);
        void* p = mmap(nullptr, map_len_, PROT_READ, MAP_PRIVATE, fd, 0);
        ::close(fd);  // マッピングはファイルを閉じても有効
        if (p == MAP_FAILED) {
            fallback = true;
            return false;
        }
        ptr_ = static_cast<uint8_t*>(p);
        // デコーダは先頭から順に読むので、先読みを強めにしてもらう
        madvise(ptr_, map_len_, MADV_SEQUENTIAL);
        return true;
    }

    ByteView view() const { return ByteView{ptr_, size_}; }
    uint8_t* begin() const { return ptr_; }
    size_t mapLength() const { return map_len_; }

private:
    uint8_t* ptr_ = nullptr;
    size_t size_ = 0;
    size_t map_len_ = 0;
};

std::shared_ptr<Image> decodeView(const ByteView& data, int max_dim, std::string& error);

enum class Format { Unknown, Jpeg, Png, Webp, Bmp, Heif };

// 判定に必要な先頭バイト数
constexpr size_t kSignatureBytes = 12;

// 拡張子が実体と違うファイルも多いので、形式はマジックナンバーで判定する
Format detectFormat(const uint8_t* d, size_t n) {
    if (n >= 3 && d[0] == 0xFF && d[1] == 0xD8 && d[2] == 0xFF) return Format::Jpeg;
    if (n >= 8 && std::memcmp(d, "\x89PNG\r\n\x1a\n", 8) == 0) return Format::Png;
    if (n >= 12 && std::memcmp(d, "RIFF", 4) == 0 && std::memcmp(d + 8, "WEBP", 4) == 0) return Format::Webp;
    if (n >= 2 && d[0] == 'B' && d[1] == 'M') return Format::Bmp;
    if (n >= 12 && std::memcmp(d + 4, "ftyp", 4) == 0) {
        // HEIC / AVIF は ISO BMFF の ftyp ボックスの major brand で見分ける（MP4 動画も ftyp で始まるため）
        static const char* const kBrands[] = {"heic", "heix", "heim", "heis", "hevc", "hevx",
                                              "mif1", "msf1", "avif", "avis"};
        for (const char* b : kBrands) {
            if (std::memcmp(d + 8, b, 4) == 0) return Format::Heif;
        }
    }
    return Format::Unknown;
}

// 整数倍率の平均（ボックスフィルタ）で縮小する。テクスチャ上限を超える巨大画像用
std::shared_ptr<Image> downscaleToFit(std::shared_ptr<Image> src, int max_dim) {
    const int longest = std::max(src->width, src->height);
    if (longest <= max_dim) return src;
    const int f = (longest + max_dim - 1) / max_dim;
    auto dst = std::make_shared<Image>();
    dst->width = std::max(1, src->width / f);
    dst->height = std::max(1, src->height / f);
    dst->pixels.resize(static_cast<size_t>(dst->width) * dst->height * 4);
    const size_t sstride = static_cast<size_t>(src->width) * 4;
    for (int y = 0; y < dst->height; ++y) {
        uint8_t* out = &dst->pixels[static_cast<size_t>(y) * dst->width * 4];
        for (int x = 0; x < dst->width; ++x) {
            uint32_t acc[4] = {0, 0, 0, 0};
            for (int dy = 0; dy < f; ++dy) {
                const uint8_t* in = &src->pixels[(static_cast<size_t>(y) * f + dy) * sstride +
                                                 static_cast<size_t>(x) * f * 4];
                for (int dx = 0; dx < f; ++dx, in += 4) {
                    acc[0] += in[0];
                    acc[1] += in[1];
                    acc[2] += in[2];
                    acc[3] += in[3];
                }
            }
            const uint32_t n = static_cast<uint32_t>(f) * f;
            for (int c = 0; c < 4; ++c) out[x * 4 + c] = static_cast<uint8_t>(acc[c] / n);
        }
    }
    return dst;
}

// ---- JPEG (libjpeg-turbo) ----

struct JpegError {
    jpeg_error_mgr mgr;
    jmp_buf jump;
    char message[JMSG_LENGTH_MAX];
};

void jpegErrorExit(j_common_ptr cinfo) {
    auto* err = reinterpret_cast<JpegError*>(cinfo->err);
    (*cinfo->err->format_message)(cinfo, err->message);
    longjmp(err->jump, 1);
}

// 警告（破損データの軽微なもの等）では止めずに表示を優先する
void jpegOutputMessage(j_common_ptr) {}

// longjmp で C++ オブジェクトの破棄が飛ばされないよう、setjmp を含む関数には
// デストラクタを持つ自動変数を置かず、呼び出し側が所有するオブジェクトを指すだけにする
bool decodeJpegCore(const ByteView& data, int max_dim, Image* img,
                    std::vector<JSAMPROW>* rows_buf, bool* is_cmyk_out, char* message) {
    jpeg_decompress_struct cinfo;
    JpegError jerr;
    std::vector<JSAMPROW>& rows = *rows_buf;

    cinfo.err = jpeg_std_error(&jerr.mgr);
    jerr.mgr.error_exit = jpegErrorExit;
    jerr.mgr.output_message = jpegOutputMessage;
    if (setjmp(jerr.jump)) {
        std::memcpy(message, jerr.message, JMSG_LENGTH_MAX);
        jpeg_destroy_decompress(&cinfo);
        return false;
    }

    jpeg_create_decompress(&cinfo);
    jpeg_mem_src(&cinfo, data.data(), static_cast<unsigned long>(data.size()));
    jpeg_read_header(&cinfo, TRUE);

    // DCT 段階での縮小は全画素デコードより桁違いに速いので、巨大画像はここで縮める
    cinfo.scale_num = 1;
    cinfo.scale_denom = 1;
    while (cinfo.scale_denom < 8 &&
           (static_cast<int>((cinfo.image_width + cinfo.scale_denom - 1) / cinfo.scale_denom) > max_dim ||
            static_cast<int>((cinfo.image_height + cinfo.scale_denom - 1) / cinfo.scale_denom) > max_dim)) {
        cinfo.scale_denom *= 2;
    }

    const bool is_cmyk = cinfo.jpeg_color_space == JCS_CMYK || cinfo.jpeg_color_space == JCS_YCCK;
    cinfo.out_color_space = is_cmyk ? JCS_CMYK : JCS_EXT_RGBA;
    jpeg_start_decompress(&cinfo);

    img->width = static_cast<int>(cinfo.output_width);
    img->height = static_cast<int>(cinfo.output_height);
    img->pixels.resize(static_cast<size_t>(img->width) * img->height * 4);
    const size_t stride = static_cast<size_t>(img->width) * 4;

    // CMYK も 1 画素 4 バイトなので同じバッファに出力して後で RGB に変換する
    rows.resize(cinfo.output_height);
    for (JDIMENSION y = 0; y < cinfo.output_height; ++y) rows[y] = &img->pixels[y * stride];
    while (cinfo.output_scanline < cinfo.output_height) {
        jpeg_read_scanlines(&cinfo, &rows[cinfo.output_scanline],
                            cinfo.output_height - cinfo.output_scanline);
    }
    jpeg_finish_decompress(&cinfo);
    jpeg_destroy_decompress(&cinfo);
    *is_cmyk_out = is_cmyk;
    return true;
}

std::shared_ptr<Image> decodeJpeg(const ByteView& data, int max_dim,
                                  std::string& error) {
    auto img = std::make_shared<Image>();
    std::vector<JSAMPROW> rows;
    bool is_cmyk = false;
    char message[JMSG_LENGTH_MAX] = {};
    if (!decodeJpegCore(data, max_dim, img.get(), &rows, &is_cmyk, message)) {
        error = std::string("JPEG デコード失敗: ") + message;
        return nullptr;
    }

    if (is_cmyk) {
        // Adobe 製 CMYK JPEG は値が反転して保存されている（一般的な扱いに合わせる）
        uint8_t* p = img->pixels.data();
        for (size_t i = 0, n = img->pixels.size(); i < n; i += 4) {
            const unsigned k = p[i + 3];
            p[i + 0] = static_cast<uint8_t>(p[i + 0] * k / 255);
            p[i + 1] = static_cast<uint8_t>(p[i + 1] * k / 255);
            p[i + 2] = static_cast<uint8_t>(p[i + 2] * k / 255);
            p[i + 3] = 255;
        }
    }
    return img;
}

// ---- PNG (libpng simplified API) ----

std::shared_ptr<Image> decodePng(const ByteView& data, std::string& error) {
    png_image png;
    std::memset(&png, 0, sizeof(png));
    png.version = PNG_IMAGE_VERSION;
    if (!png_image_begin_read_from_memory(&png, data.data(), data.size())) {
        error = std::string("PNG デコード失敗: ") + png.message;
        return nullptr;
    }
    png.format = PNG_FORMAT_RGBA;
    // libpng は 16bit でガンマ情報が無いと線形とみなし、中間色が明るくずれる。
    // ブラウザ等と同じく sRGB とみなす
    png.flags |= PNG_IMAGE_FLAG_16BIT_sRGB;
    auto img = std::make_shared<Image>();
    img->width = static_cast<int>(png.width);
    img->height = static_cast<int>(png.height);
    img->pixels.resize(PNG_IMAGE_SIZE(png));
    if (!png_image_finish_read(&png, nullptr, img->pixels.data(), 0, nullptr)) {
        error = std::string("PNG デコード失敗: ") + png.message;
        png_image_free(&png);
        return nullptr;
    }
    return img;
}

// ---- WebP ----

std::shared_ptr<Image> decodeWebp(const ByteView& data, std::string& error) {
    int w = 0;
    int h = 0;
    if (!WebPGetInfo(data.data(), data.size(), &w, &h)) {
        error = "WebP ヘッダが不正です";
        return nullptr;
    }
    auto img = std::make_shared<Image>();
    img->width = w;
    img->height = h;
    img->pixels.resize(static_cast<size_t>(w) * h * 4);
    if (!WebPDecodeRGBAInto(data.data(), data.size(), img->pixels.data(), img->pixels.size(),
                            w * 4)) {
        error = "WebP デコード失敗（アニメーション WebP は未対応）";
        return nullptr;
    }
    return img;
}

// ---- HEIC / AVIF (libheif) ----

uint32_t be32(const uint8_t* p) {
    return (uint32_t{p[0]} << 24) | (uint32_t{p[1]} << 16) | (uint32_t{p[2]} << 8) | p[3];
}

uint16_t be16(const uint8_t* p) { return static_cast<uint16_t>((p[0] << 8) | p[1]); }

// [begin, end) にある ISO BMFF のボックスを順に f(型, 中身の先頭, 中身の終端) に渡す
template <typename F>
void forEachBox(const uint8_t* begin, const uint8_t* end, F f) {
    const uint8_t* p = begin;
    while (end - p >= 8) {
        uint64_t size = be32(p);
        size_t header = 8;
        if (size == 1) {
            if (end - p < 16) return;
            size = (uint64_t{be32(p + 8)} << 32) | be32(p + 12);
            header = 16;
        } else if (size == 0) {
            size = static_cast<uint64_t>(end - p);
        }
        if (size < header || size > static_cast<uint64_t>(end - p)) return;
        f(std::string(reinterpret_cast<const char*>(p + 4), 4), p + header, p + size);
        p += size;
    }
}

// iOS 18 以降の HEIC は、深度マップなどの補助画像（auxl 参照）が HDR 用のトーンマップ（tmap）
// アイテムも参照している。libheif 1.17 は tmap を画像として扱わないため、
// 「存在しない画像を参照している」としてファイル全体を読めない。
// 画像でないアイテムを参照している auxl 参照を、libheif が知らない参照の種類に書き換えて無効にしたコピーを作る
// （参照先の数は変えられないので、参照先だけを差し替えると重複参照になって別のエラーになる）。
// 主画像の表示には補助画像を使わないので、見た目は変わらない。書き換えが無ければ空を返す
std::vector<uint8_t> patchAuxReferences(const ByteView& data) {
    static const char* const kImageTypes[] = {"hvc1", "av01", "grid", "iden", "iovl", "jpeg", "unci", "mski"};
    auto isImageType = [](const std::string& t) {
        for (const char* k : kImageTypes) {
            if (t == k) return true;
        }
        return false;
    };
    std::vector<uint8_t> out(data.data(), data.data() + data.size());
    uint8_t* const begin = out.data();
    uint8_t* const end = begin + out.size();
    bool patched = false;
    forEachBox(begin, end, [&](const std::string& type, const uint8_t* mb, const uint8_t* me) {
        if (type != "meta" || me - mb < 4) return;
        std::unordered_map<uint32_t, std::string> item_types;
        const uint8_t* iref = nullptr;
        const uint8_t* iref_end = nullptr;
        forEachBox(mb + 4, me, [&](const std::string& t, const uint8_t* b, const uint8_t* e) {
            if (t == "iref") {
                iref = b;
                iref_end = e;
            } else if (t == "iinf" && e - b >= 6) {
                const uint8_t* entries = b + 4 + (b[0] == 0 ? 2 : 4);
                forEachBox(entries, e, [&](const std::string& t2, const uint8_t* ib, const uint8_t* ie) {
                    if (t2 != "infe" || ie - ib < 4 || ib[0] < 2) return;
                    const size_t id_len = ib[0] == 2 ? 2 : 4;
                    if (static_cast<size_t>(ie - ib) < 4 + id_len + 2 + 4) return;
                    const uint32_t id = id_len == 2 ? be16(ib + 4) : be32(ib + 4);
                    item_types[id] = std::string(reinterpret_cast<const char*>(ib + 4 + id_len + 2), 4);
                });
            }
        });
        if (!iref || iref_end - iref < 4) return;
        const size_t w = iref[0] == 0 ? 2 : 4;
        auto readId = [w](const uint8_t* q) { return w == 2 ? uint32_t{be16(q)} : be32(q); };
        forEachBox(iref + 4, iref_end, [&](const std::string& t, const uint8_t* b, const uint8_t* e) {
            if (t != "auxl" || static_cast<size_t>(e - b) < w + 2) return;
            const uint16_t count = be16(b + w);
            if (static_cast<size_t>(e - b) < w + 2 + count * w) return;
            const uint8_t* ids = b + w + 2;
            for (int i = 0; i < count; ++i) {
                auto it = item_types.find(readId(ids + i * w));
                if (it != item_types.end() && !isImageType(it->second)) {
                    // ボックスの型は、8 バイトのヘッダなら中身の 4 バイト前にある（64bit サイズのヘッダは参照では使われない）
                    if (be32(b - 8) != static_cast<uint32_t>(e - b + 8)) return;
                    std::memcpy(const_cast<uint8_t*>(b) - 4, "xaux", 4);
                    patched = true;
                    break;
                }
            }
        });
    });
    if (!patched) out.clear();
    return out;
}

// heif_error の message は context が持つ文字列を指すことがあり、context の解放後は読めないので複製して返す
struct HeifResult {
    heif_error_code code = heif_error_Ok;
    heif_suberror_code subcode = heif_suberror_Unspecified;
    std::string message;
};

HeifResult toResult(const heif_error& e) { return {e.code, e.subcode, e.message ? e.message : ""}; }

HeifResult decodeHeifInto(const uint8_t* data, size_t size, std::shared_ptr<Image>& out) {
    struct Ctx {
        heif_context* p = heif_context_alloc();
        ~Ctx() { heif_context_free(p); }
    } ctx;
    struct Handle {
        heif_image_handle* p = nullptr;
        ~Handle() { heif_image_handle_release(p); }
    } handle;
    struct Decoded {
        heif_image* p = nullptr;
        ~Decoded() { heif_image_release(p); }
    } decoded;

    heif_error err = heif_context_read_from_memory_without_copy(ctx.p, data, size, nullptr);
    if (err.code == heif_error_Ok) err = heif_context_get_primary_image_handle(ctx.p, &handle.p);
    if (err.code == heif_error_Ok) {
        err = heif_decode_image(handle.p, &decoded.p, heif_colorspace_RGB, heif_chroma_interleaved_RGBA,
                                nullptr);
    }
    if (err.code != heif_error_Ok) return toResult(err);
    const int w = heif_image_get_width(decoded.p, heif_channel_interleaved);
    const int h = heif_image_get_height(decoded.p, heif_channel_interleaved);
    int stride = 0;
    const uint8_t* src = heif_image_get_plane_readonly(decoded.p, heif_channel_interleaved, &stride);
    if (!src || w <= 0 || h <= 0) {
        return {heif_error_Decoder_plugin_error, heif_suberror_Unspecified, "画素を取り出せません"};
    }
    auto img = std::make_shared<Image>();
    img->width = w;
    img->height = h;
    img->pixels.resize(static_cast<size_t>(w) * h * 4);
    for (int y = 0; y < h; ++y) {
        std::memcpy(&img->pixels[static_cast<size_t>(y) * w * 4], src + static_cast<size_t>(y) * stride,
                    static_cast<size_t>(w) * 4);
    }
    out = std::move(img);
    return {};
}

// 回転・反転（irot / imir）は libheif がデコード時に反映する。EXIF の Orientation は
// HEIF の仕様上これと重複する情報なので、ここでは使わない
std::shared_ptr<Image> decodeHeif(const ByteView& data, std::string& error) {
    std::shared_ptr<Image> img;
    HeifResult err = decodeHeifInto(data.data(), data.size(), img);
    if (err.code == heif_error_Invalid_input && err.subcode == heif_suberror_Nonexisting_item_referenced) {
        // 参照の不整合は libheif の版によって扱いが違うので、直したコピーで読み直す
        std::vector<uint8_t> fixed = patchAuxReferences(data);
        if (!fixed.empty()) err = decodeHeifInto(fixed.data(), fixed.size(), img);
    }
    if (err.code != heif_error_Ok) {
        error = "HEIF デコード失敗: " + err.message;
        return nullptr;
    }
    return img;
}

// ---- BMP (SDL) ----

std::shared_ptr<Image> decodeBmp(const ByteView& data, std::string& error) {
    SDL_RWops* rw = SDL_RWFromConstMem(data.data(), static_cast<int>(data.size()));
    SDL_Surface* loaded = rw ? SDL_LoadBMP_RW(rw, 1) : nullptr;
    if (!loaded) {
        error = std::string("BMP デコード失敗: ") + SDL_GetError();
        return nullptr;
    }
    SDL_Surface* rgba = SDL_ConvertSurfaceFormat(loaded, SDL_PIXELFORMAT_RGBA32, 0);
    SDL_FreeSurface(loaded);
    if (!rgba) {
        error = std::string("BMP 変換失敗: ") + SDL_GetError();
        return nullptr;
    }
    auto img = std::make_shared<Image>();
    img->width = rgba->w;
    img->height = rgba->h;
    const size_t stride = static_cast<size_t>(rgba->w) * 4;
    img->pixels.resize(stride * rgba->h);
    for (int y = 0; y < rgba->h; ++y) {
        std::memcpy(&img->pixels[y * stride],
                    static_cast<const uint8_t*>(rgba->pixels) + static_cast<size_t>(y) * rgba->pitch,
                    stride);
    }
    SDL_FreeSurface(rgba);
    return img;
}

// ---- EXIF Orientation ----

uint16_t readU16(const uint8_t* p, bool little) {
    return little ? static_cast<uint16_t>(p[0] | (p[1] << 8)) : static_cast<uint16_t>((p[0] << 8) | p[1]);
}

uint32_t readU32(const uint8_t* p, bool little) {
    return little ? (static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
                     (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24))
                  : ((static_cast<uint32_t>(p[0]) << 24) | (static_cast<uint32_t>(p[1]) << 16) |
                     (static_cast<uint32_t>(p[2]) << 8) | static_cast<uint32_t>(p[3]));
}

// TIFF 構造（EXIF 本体）の IFD0 から Orientation タグ (0x0112) を読む。無ければ 1
int orientationFromTiff(const uint8_t* t, size_t size) {
    if (size >= 6 && std::memcmp(t, "Exif\0\0", 6) == 0) {
        t += 6;
        size -= 6;
    }
    if (size < 8) return 1;
    bool little;
    if (t[0] == 'I' && t[1] == 'I') {
        little = true;
    } else if (t[0] == 'M' && t[1] == 'M') {
        little = false;
    } else {
        return 1;
    }
    if (readU16(t + 2, little) != 42) return 1;
    const uint32_t ifd = readU32(t + 4, little);
    if (ifd > size - 2) return 1;
    const uint16_t count = readU16(t + ifd, little);
    for (uint32_t i = 0; i < count; ++i) {
        const size_t entry = ifd + 2 + static_cast<size_t>(i) * 12;
        if (entry + 12 > size) return 1;
        if (readU16(t + entry, little) != 0x0112) continue;
        // 型は SHORT(3)。値は 4 バイトの値領域の先頭に左詰めで入る
        if (readU16(t + entry + 2, little) != 3) return 1;
        const int v = readU16(t + entry + 8, little);
        return (v >= 1 && v <= 8) ? v : 1;
    }
    return 1;
}

int jpegOrientation(const uint8_t* d, size_t n) {
    size_t pos = 2;
    while (pos + 4 <= n) {
        if (d[pos] != 0xFF) return 1;
        const uint8_t marker = d[pos + 1];
        if (marker == 0xFF) {  // フィルバイト
            ++pos;
            continue;
        }
        if (marker == 0xD9 || marker == 0xDA) return 1;  // EOI / SOS 以降にメタデータは無い
        if (marker == 0x01 || (marker >= 0xD0 && marker <= 0xD7)) {
            pos += 2;
            continue;
        }
        const size_t len = (static_cast<size_t>(d[pos + 2]) << 8) | d[pos + 3];
        if (len < 2 || pos + 2 + len > n) return 1;
        if (marker == 0xE1) {
            const uint8_t* payload = d + pos + 4;
            const size_t psize = len - 2;
            if (psize >= 6 && std::memcmp(payload, "Exif\0\0", 6) == 0) {
                return orientationFromTiff(payload, psize);
            }
        }
        pos += 2 + len;
    }
    return 1;
}

int pngOrientation(const uint8_t* d, size_t n) {
    size_t pos = 8;
    while (pos + 12 <= n) {
        const size_t len = readU32(d + pos, false);
        if (len > n - pos - 12) return 1;
        if (std::memcmp(d + pos + 4, "eXIf", 4) == 0) return orientationFromTiff(d + pos + 8, len);
        if (std::memcmp(d + pos + 4, "IEND", 4) == 0) return 1;
        pos += 12 + len;
    }
    return 1;
}

int webpOrientation(const uint8_t* d, size_t n) {
    size_t pos = 12;
    while (pos + 8 <= n) {
        const size_t len = readU32(d + pos + 4, true);
        if (len > n - pos - 8) return 1;
        if (std::memcmp(d + pos, "EXIF", 4) == 0) return orientationFromTiff(d + pos + 8, len);
        pos += 8 + len + (len & 1);  // チャンクは偶数境界に揃えられる
    }
    return 1;
}

// EXIF Orientation (2〜8) に従って画素を並べ替え、正立した画像を返す
std::shared_ptr<Image> applyOrientation(std::shared_ptr<Image> src, int orientation) {
    if (orientation <= 1 || orientation > 8) return src;
    const int w = src->width;
    const int h = src->height;
    const bool swap = orientation >= 5;
    auto dst = std::make_shared<Image>();
    dst->width = swap ? h : w;
    dst->height = swap ? w : h;
    dst->pixels.resize(src->pixels.size());
    const auto* in = reinterpret_cast<const uint32_t*>(src->pixels.data());
    auto* out = reinterpret_cast<uint32_t*>(dst->pixels.data());
    const size_t dw = static_cast<size_t>(dst->width);

    // 90 度回転は書き込みが列方向に飛ぶので、タイル単位で回してキャッシュミスを抑える
    constexpr int kTile = 64;
    for (int ty = 0; ty < h; ty += kTile) {
        const int ye = std::min(ty + kTile, h);
        for (int tx = 0; tx < w; tx += kTile) {
            const int xe = std::min(tx + kTile, w);
            for (int sy = ty; sy < ye; ++sy) {
                const uint32_t* row = in + static_cast<size_t>(sy) * w;
                for (int sx = tx; sx < xe; ++sx) {
                    int dx;
                    int dy;
                    switch (orientation) {
                        case 2: dx = w - 1 - sx; dy = sy; break;          // 左右反転
                        case 3: dx = w - 1 - sx; dy = h - 1 - sy; break;  // 180 度
                        case 4: dx = sx; dy = h - 1 - sy; break;          // 上下反転
                        case 5: dx = sy; dy = sx; break;                  // 転置
                        case 6: dx = h - 1 - sy; dy = sx; break;          // 時計回り 90 度
                        case 7: dx = h - 1 - sy; dy = w - 1 - sx; break;  // 反転転置
                        default: dx = sy; dy = w - 1 - sx; break;         // 8: 反時計回り 90 度
                    }
                    out[static_cast<size_t>(dy) * dw + dx] = row[sx];
                }
            }
        }
    }
    return dst;
}

}  // namespace

bool isSupportedImage(const fs::path& path) {
    std::string ext = path.extension().string();
    std::transform(ext.begin(), ext.end(), ext.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return ext == ".jpg" || ext == ".jpeg" || ext == ".jpe" || ext == ".jfif" || ext == ".png" ||
           ext == ".webp" || ext == ".bmp" || ext == ".heic" || ext == ".heif" || ext == ".hif" ||
           ext == ".avif";
}

bool hasSupportedSignature(const fs::path& path) {
    const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;
    uint8_t head[kSignatureBytes];
    const ssize_t got = ::read(fd, head, sizeof(head));
    ::close(fd);
    return got > 0 && detectFormat(head, static_cast<size_t>(got)) != Format::Unknown;
}

std::shared_ptr<Image> decodeImage(const fs::path& path, int max_dim, std::string& error) {
    installSigbusHandler();
    MappedFile file;
    bool fallback = false;
    if (!file.open(path, error, fallback)) {
        if (!fallback) return nullptr;
        // mmap できない場合は、従来どおりメモリに読み込んでからデコードする
        std::vector<uint8_t> data;
        if (!readFile(path, data, error)) return nullptr;
        return decodeImageData(data, max_dim, error);
    }

    t_guard.begin = file.begin();
    t_guard.size = file.mapLength();
    t_guard.truncated = 0;
    std::shared_ptr<Image> img = decodeView(file.view(), max_dim, error);
    const bool truncated = t_guard.truncated != 0;
    t_guard.begin = nullptr;
    t_guard.size = 0;
    if (truncated) {
        // 途中から 0 埋めのデータを読んだ結果なので、デコードできていても使わない
        error = "読み込み中にファイルが切り詰められました";
        return nullptr;
    }
    return img;
}

std::shared_ptr<Image> decodeImageData(const std::vector<uint8_t>& data, int max_dim,
                                       std::string& error) {
    return decodeView(ByteView{data.data(), data.size()}, max_dim, error);
}

namespace {

std::shared_ptr<Image> decodeView(const ByteView& data, int max_dim, std::string& error) {
    const uint8_t* d = data.data();
    const size_t n = data.size();
    std::shared_ptr<Image> img;
    int orientation = 1;
    switch (detectFormat(d, n)) {
        case Format::Jpeg:
            img = decodeJpeg(data, max_dim, error);
            orientation = jpegOrientation(d, n);
            break;
        case Format::Png:
            img = decodePng(data, error);
            orientation = pngOrientation(d, n);
            break;
        case Format::Webp:
            img = decodeWebp(data, error);
            orientation = webpOrientation(d, n);
            break;
        case Format::Bmp:
            img = decodeBmp(data, error);
            break;
        case Format::Heif:
            img = decodeHeif(data, error);
            break;
        case Format::Unknown:
            error = "未対応の形式です";
            return nullptr;
    }
    if (!img) return nullptr;
    // 縮小を先にすると回転で動かす画素数が減る
    return applyOrientation(downscaleToFit(std::move(img), max_dim), orientation);
}

}  // namespace
