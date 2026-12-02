#include "file_list.h"

#include <algorithm>
#include <cctype>
#include <string>
#include <system_error>
#include <unordered_set>

#include "decoder.h"

namespace fs = std::filesystem;

namespace {

// 数字の並びは数値として、それ以外は大文字小文字を無視して比較する
bool naturalLess(const std::string& a, const std::string& b) {
    size_t i = 0;
    size_t j = 0;
    while (i < a.size() && j < b.size()) {
        const unsigned char ca = a[i];
        const unsigned char cb = b[j];
        if (std::isdigit(ca) && std::isdigit(cb)) {
            size_t ie = i;
            size_t je = j;
            while (ie < a.size() && std::isdigit(static_cast<unsigned char>(a[ie]))) ++ie;
            while (je < b.size() && std::isdigit(static_cast<unsigned char>(b[je]))) ++je;
            // 先頭の 0 を飛ばして桁数→辞書順で比べれば、桁あふれせずに数値比較できる
            size_t is = i;
            size_t js = j;
            while (is + 1 < ie && a[is] == '0') ++is;
            while (js + 1 < je && b[js] == '0') ++js;
            if (ie - is != je - js) return ie - is < je - js;
            const int c = a.compare(is, ie - is, b, js, je - js);
            if (c != 0) return c < 0;
            i = ie;
            j = je;
            continue;
        }
        const int la = std::tolower(ca);
        const int lb = std::tolower(cb);
        if (la != lb) return la < lb;
        ++i;
        ++j;
    }
    if (a.size() - i != b.size() - j) return a.size() - i < b.size() - j;
    return a < b;
}

// 中身を確かめるまでもなく画像ではない拡張子。中身の判定は 1 件ずつファイルを開くため、
// キャッシュに無いと 1 件 0.1ms 以上かかる。判定対象を減らして、裏での判定を早く終わらせる
bool isKnownNonImage(const fs::path& path) {
    static const std::unordered_set<std::string> kSkip = {
        // 文書・テキスト
        ".txt", ".md", ".pdf", ".doc", ".docx", ".xls", ".xlsx", ".ppt", ".pptx", ".odt", ".ods",
        ".csv", ".json", ".xml", ".html", ".htm", ".log", ".ini", ".yaml", ".yml",
        // 動画・音声
        ".mp4", ".mkv", ".mov", ".avi", ".webm", ".m4v", ".wmv", ".mp3", ".wav", ".flac", ".aac",
        ".ogg", ".m4a", ".opus",
        // アーカイブ・実行ファイル
        ".zip", ".7z", ".rar", ".gz", ".tar", ".xz", ".bz2", ".zst", ".iso", ".exe", ".dll", ".so",
        ".deb", ".appimage",
        // 未対応の画像形式（拡張子で形式が分かるもの）と、画像に付随するファイル
        ".gif", ".tif", ".tiff", ".heic", ".heif", ".avif", ".svg", ".psd", ".xcf", ".ico",
        ".raw", ".cr2", ".cr3", ".nef", ".arw", ".dng", ".orf", ".rw2", ".xmp", ".thm",
        // ソースコード等
        ".c", ".cc", ".cpp", ".h", ".hpp", ".py", ".js", ".ts", ".sh", ".css",
    };
    std::string ext = path.extension().string();
    std::transform(ext.begin(), ext.end(), ext.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return kSkip.count(ext) != 0;
}

}  // namespace

void sortNatural(std::vector<fs::path>& files) {
    std::sort(files.begin(), files.end(), [](const fs::path& a, const fs::path& b) {
        return naturalLess(a.filename().string(), b.filename().string());
    });
}

DirectoryListing scanDirectory(const fs::path& dir) {
    DirectoryListing listing;
    std::error_code ec;
    for (fs::directory_iterator it(dir, fs::directory_options::skip_permission_denied, ec), end;
         !ec && it != end; it.increment(ec)) {
        std::error_code type_ec;
        if (!it->is_regular_file(type_ec)) continue;
        if (isSupportedImage(it->path())) {
            listing.images.push_back(it->path());
        } else if (!isKnownNonImage(it->path())) {
            listing.unknown.push_back(it->path());
        }
    }
    sortNatural(listing.images);
    return listing;
}
