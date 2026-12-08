#include <SDL.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include "decoder.h"
#include "file_list.h"
#include "image_cache.h"
#include "scale_overlay.h"
#include "thumbnail.h"

namespace fs = std::filesystem;

// CMake がビルド時に assets/iv.png から生成する
extern const uint8_t kIconPng[];
extern const size_t kIconPngSize;

namespace {

void setWindowIcon(SDL_Window* window) {
    std::string error;
    std::shared_ptr<Image> icon =
        decodeImageData(std::vector<uint8_t>(kIconPng, kIconPng + kIconPngSize), 256, error);
    if (!icon) {
        std::fprintf(stderr, "アイコンのデコード失敗: %s\n", error.c_str());
        return;
    }
    SDL_Surface* surface = SDL_CreateRGBSurfaceWithFormatFrom(
        icon->pixels.data(), icon->width, icon->height, 32, icon->width * 4, SDL_PIXELFORMAT_RGBA32);
    if (!surface) {
        std::fprintf(stderr, "アイコンのサーフェス作成失敗: %s\n", SDL_GetError());
        return;
    }
    SDL_SetWindowIcon(window, surface);  // SDL 側で画素をコピーするので、すぐ解放してよい
    SDL_FreeSurface(surface);
}

constexpr float kZoomStep = 1.2f;
// 起動時の画像の読み込みがこれより長引いたら、待たずにウィンドウを表示する
constexpr uint64_t kShowTimeoutMs = 500;
constexpr float kMinScale = 0.01f;
constexpr float kMaxScale = 64.0f;

// 空きメモリの 1/4 を先読みに使う（他のアプリを圧迫しない範囲）
size_t decideCacheBudget() {
    constexpr size_t kMiB = 1024 * 1024;
    size_t available = 0;
    std::ifstream meminfo("/proc/meminfo");
    std::string key;
    size_t value_kb = 0;
    std::string unit;
    while (meminfo >> key >> value_kb >> unit) {
        if (key == "MemAvailable:") {
            available = value_kb * 1024;
            break;
        }
    }
    if (available == 0) return 512 * kMiB;
    return std::clamp(available / 4, 256 * kMiB, 4096 * kMiB);
}

// w×h の矩形を center を中心に置いたときの左上座標。center のある画面の作業領域から
// はみ出す場合は収まるようにずらす。center がどの画面にも無ければ false
bool placeAround(SDL_Point center, int w, int h, SDL_Point& out) {
    for (int i = 0, n = SDL_GetNumVideoDisplays(); i < n; ++i) {
        SDL_Rect bounds{};
        SDL_Rect usable{};
        if (SDL_GetDisplayBounds(i, &bounds) != 0 || !SDL_PointInRect(&center, &bounds)) continue;
        if (SDL_GetDisplayUsableBounds(i, &usable) != 0) usable = bounds;
        out.x = std::clamp(center.x - w / 2, usable.x, std::max(usable.x, usable.x + usable.w - w));
        out.y = std::clamp(center.y - h / 2, usable.y, std::max(usable.y, usable.y + usable.h - h));
        return true;
    }
    return false;
}

SDL_Point cursorPosition() {
    SDL_Point p{};
    SDL_GetGlobalMouseState(&p.x, &p.y);
    return p;
}

struct Texture {
    SDL_Texture* texture = nullptr;
    int width = 0;
    int height = 0;
};

class Viewer {
public:
    // レンダラは後から attachRenderer で渡す。OpenGL の初期化（数百 ms）を待たずに
    // フォルダの列挙と 1 枚目のデコードを始められるようにするため
    Viewer(SDL_Window* window, int max_dim)
        : window_(window),
          ready_event_(SDL_RegisterEvents(2)),
          sniff_event_(ready_event_ + 1),
          cache_(decideCacheBudget(),
                 std::clamp(static_cast<int>(std::thread::hardware_concurrency()) / 2, 2, 4),
                 max_dim, [ev = ready_event_](int index) {
                     SDL_Event e{};
                     e.type = ev;
                     e.user.code = index;
                     SDL_PushEvent(&e);
                 }) {}

    ~Viewer() {
        stopSniffer();
        clearTextures();
    }

    void attachRenderer(SDL_Renderer* renderer, int max_dim) {
        renderer_ = renderer;
        overlay_.setRenderer(renderer);
        cache_.setMaxDim(max_dim);
        // 表示待ちの打ち切りは、描画できるようになった時点から数える
        show_deadline_ms_ = SDL_GetTicks64() + kShowTimeoutMs;
        dirty_ = true;
    }

    // 起動時に渡された画像を開く。ファイルをダブルクリックして開いたとき視線を動かさずに済むよう、
    // ウィンドウは画像の等倍の大きさにしてマウスカーソル（anchor）を中心に置き、それまで表示しない
    void openAtLaunch(const fs::path& target, SDL_Point anchor) {
        anchor_ = anchor;
        has_anchor_ = true;
        show_pending_ = true;
        open(target, true);
    }

    // actual_size: true なら等倍（はみ出すなら縮小）にし、ウィンドウを画像の大きさに合わせる
    void open(const fs::path& target, bool actual_size = false) {
        std::error_code ec;
        fs::path path = fs::absolute(target, ec);
        if (ec) path = target;

        fs::path dir;
        fs::path wanted;
        if (fs::is_directory(path, ec)) {
            dir = path;
        } else {
            dir = path.parent_path();
            wanted = path;
        }
        DirectoryListing listing = scanDirectory(dir);
        std::vector<fs::path>& files = listing.images;
        auto findWanted = [&] {
            return std::find_if(files.begin(), files.end(),
                                [&](const fs::path& p) { return p.filename() == wanted.filename(); });
        };
        if (!wanted.empty() && findWanted() == files.end()) {
            // 拡張子で分からなくても、開くよう指定されたファイルは中身で判定する（1 件なので一瞬で済む）
            if (!hasSupportedSignature(wanted)) {
                SDL_SetWindowTitle(window_, ("未対応のファイル: " + wanted.filename().string()).c_str());
                return;
            }
            auto& unknown = listing.unknown;
            unknown.erase(std::remove_if(unknown.begin(), unknown.end(),
                                         [&](const fs::path& p) { return p.filename() == wanted.filename(); }),
                          unknown.end());
            files.push_back(dir / wanted.filename());
            sortNatural(files);
        }
        if (files.empty()) {
            // 表示するものが無いので、待たずにこの場で中身を判定する
            for (const fs::path& p : listing.unknown) {
                if (hasSupportedSignature(p)) files.push_back(p);
            }
            listing.unknown.clear();
            sortNatural(files);
        }
        if (files.empty()) {
            SDL_SetWindowTitle(window_, ("画像がありません: " + dir.string()).c_str());
            return;
        }
        const int index = wanted.empty() ? 0 : static_cast<int>(findWanted() - files.begin());

        stopSniffer();
        clearTextures();
        files_ = files;
        current_ = index;
        shown_ = -1;
        direction_ = 1;
        zoom_ = actual_size ? Zoom::ActualOrShrink : Zoom::Fit;
        window_fit_pending_ = actual_size && !(SDL_GetWindowFlags(window_) &
                                               (SDL_WINDOW_FULLSCREEN_DESKTOP | SDL_WINDOW_MAXIMIZED));
        cache_.setFiles(std::move(files), index);
        startSniffer(std::move(listing.unknown));
        updateTitle();
        dirty_ = true;
    }

    void step(int delta) {
        if (files_.empty()) return;
        const int n = static_cast<int>(files_.size());
        direction_ = delta >= 0 ? 1 : -1;
        current_ = ((current_ + delta) % n + n) % n;
        // 直前の倍率は引き継がない。フルスクリーンでは画面いっぱいに拡大し、
        // それ以外は等倍（はみ出すなら縮小）にして、画像が読めた時点でウィンドウを画像の大きさに合わせる
        zoom_ = isFullscreen() ? Zoom::Fit : Zoom::ActualOrShrink;
        window_fit_pending_ = !(SDL_GetWindowFlags(window_) &
                                (SDL_WINDOW_FULLSCREEN_DESKTOP | SDL_WINDOW_MAXIMIZED));
        self_resize_pending_ = false;
        // 直前のホイール操作の倍率表示がフェード中なら、次の画像には持ち越さない
        overlay_.hide();
        cache_.setCurrent(current_, direction_);
        pruneTextures();
        updateTitle();
        dirty_ = true;
    }

    void handle(const SDL_Event& e) {
        switch (e.type) {
            case SDL_QUIT:
                running_ = false;
                break;
            case SDL_DROPFILE:
                open(fs::u8path(e.drop.file));
                SDL_free(e.drop.file);
                break;
            case SDL_KEYDOWN:
                onKey(e.key.keysym.sym);
                break;
            case SDL_MOUSEWHEEL:
                onWheel(e.wheel.preciseY);
                break;
            case SDL_MOUSEBUTTONDOWN:
                if (e.button.button == SDL_BUTTON_LEFT) {
                    dragging_ = true;
                    if (e.button.clicks == 2) setFullscreen(!isFullscreen());
                }
                break;
            case SDL_MOUSEBUTTONUP:
                if (e.button.button == SDL_BUTTON_LEFT) dragging_ = false;
                break;
            case SDL_MOUSEMOTION:
                if (dragging_ && (e.motion.state & SDL_BUTTON_LMASK)) onDrag(e.motion.xrel, e.motion.yrel);
                break;
            case SDL_WINDOWEVENT:
                if (e.window.event == SDL_WINDOWEVENT_SIZE_CHANGED) {
                    if (self_resize_pending_) {
                        // 左右キーで画像に合わせて自分でリサイズした結果なので、表示モードはそのまま。
                        // 画像を送るたびに倍率が出ると邪魔なので、倍率表示も出さない
                        self_resize_pending_ = false;
                    } else {
                        // 手動で拡大していても、ウィンドウの大きさが変わったら（フルスクリーンの切り替えを含む）
                        // 画面いっぱいに合わせ直す
                        zoom_ = Zoom::Fit;
                        showScaleOverlay();
                    }
                    updateTitle();
                    dirty_ = true;
                } else if (e.window.event == SDL_WINDOWEVENT_EXPOSED) {
                    if (refit_after_show_) {
                        // 表示されて枠の大きさが分かったので、ウィンドウの大きさと位置を合わせ直す
                        refit_after_show_ = false;
                        if (const Texture* t = displayed()) fitWindowToImage(*t);
                    }
                    dirty_ = true;
                }
                break;
            default:
                if (e.type == sniff_event_) {
                    std::unique_ptr<std::vector<fs::path>> found(static_cast<std::vector<fs::path>*>(e.user.data1));
                    if (static_cast<unsigned>(e.user.code) == sniff_generation_) addFiles(std::move(*found));
                } else if (e.type == ready_event_) {
                    // 番号はファイル追加で付け替わることがあるので、表示中の画像が未表示なら番号違いでも描き直す
                    if (e.user.code == current_ || !textures_.count(current_)) {
                        updateTitle();
                        dirty_ = true;
                    }
                }
                break;
        }
    }

    void renderIfDirty() {
        if (!dirty_ || !renderer_) return;
        dirty_ = false;

        SDL_SetRenderDrawColor(renderer_, 24, 24, 24, 255);
        SDL_RenderClear(renderer_);

        bool drawn = false;
        if (const Texture* t = ensureTexture(current_)) {
            if (window_fit_pending_) {
                window_fit_pending_ = false;
                fitWindowToImage(*t);
            }
            shown_ = current_;
            draw(*t);
            drawn = true;
        } else if (auto it = textures_.find(shown_); it != textures_.end()) {
            // 次の画像のデコード待ちの間は、黒画面にせず直前の画像を出しておく
            draw(it->second);
            drawn = true;
        }
        if (drawn) {
            int ow = 0;
            int oh = 0;
            SDL_GetRendererOutputSize(renderer_, &ow, &oh);
            overlay_.draw(overlay_shows_filter_ ? (nearest_ ? "NEAREST" : "BILINEAR")
                                                : std::to_string(std::lround(scale_ * 100)) + "%",
                          ow, oh);
        }
        SDL_RenderPresent(renderer_);
        if (show_pending_) {
            std::string error;
            const bool failed = !files_.empty() && !cache_.get(current_, &error) && !error.empty();
            // 画像が出せた・開けなかった・読み込みが長引いている、のいずれかで表示する
            if (drawn || files_.empty() || failed || SDL_GetTicks64() >= show_deadline_ms_) {
                show_pending_ = false;
                SDL_ShowWindow(window_);
            }
        }
        // フェードアウト中・表示待ちの間は次のフレームも描く
        if (animating()) dirty_ = true;
    }

    // 入力が無くても一定間隔で描画ループを回す必要があるか
    bool animating() const { return overlay_.active() || show_pending_; }

    // 隣の画像を空き時間に GPU へ転送しておき、切り替え時の転送待ちをなくす
    bool uploadOneNeighbor() {
        if (files_.empty() || !renderer_) return false;
        // 表示する画像の転送を先に済ませる（隣の転送が割り込むと表示がその分遅れる）
        if (!textures_.count(current_)) return false;
        const int n = static_cast<int>(files_.size());
        for (int d : {direction_, -direction_}) {
            const int i = ((current_ + d) % n + n) % n;
            if (textures_.count(i)) continue;
            if (const Texture* t = ensureTexture(i)) {
                makeResident(*t);
                return true;
            }
        }
        return false;
    }

    bool running() const { return running_; }

private:
    void onKey(SDL_Keycode key) {
        switch (key) {
            case SDLK_RIGHT:
                step(+1);
                break;
            case SDLK_LEFT:
                step(-1);
                break;
            case SDLK_0:
            case SDLK_KP_0:
                zoom_ = Zoom::Fit;
                updateTitle();
                dirty_ = true;
                break;
            // Esc はフルスクリーン解除専用。押し過ぎで終了してしまわないよう、終了は q に分ける
            case SDLK_ESCAPE:
                setFullscreen(false);
                break;
            case SDLK_q:
                running_ = false;
                break;
            case SDLK_n:
                setNearest(!nearest_);
                break;
            default:
                break;
        }
    }

    void showScaleOverlay() {
        overlay_shows_filter_ = false;
        overlay_.trigger();
    }

    // 補間方法を切り替え、GPU に置いている画像すべてに反映する
    void setNearest(bool nearest) {
        nearest_ = nearest;
        for (auto& [i, t] : textures_) SDL_SetTextureScaleMode(t.texture, scaleMode());
        overlay_shows_filter_ = true;
        overlay_.trigger();
        dirty_ = true;
    }

    SDL_ScaleMode scaleMode() const { return nearest_ ? SDL_ScaleModeNearest : SDL_ScaleModeLinear; }

    bool isFullscreen() const {
        return (SDL_GetWindowFlags(window_) & SDL_WINDOW_FULLSCREEN_DESKTOP) != 0;
    }

    // 解像度を切り替えない FULLSCREEN_DESKTOP にして、切り替えを一瞬で済ませる
    // 切り替えに成功したら true
    bool setFullscreen(bool on) {
        if (on == isFullscreen()) return false;
        if (SDL_SetWindowFullscreen(window_, on ? SDL_WINDOW_FULLSCREEN_DESKTOP : 0) != 0) {
            std::fprintf(stderr, "フルスクリーン切り替え失敗: %s\n", SDL_GetError());
            return false;
        }
        // 倍率の合わせ直しは、大きさの変化を受けた SDL_WINDOWEVENT_SIZE_CHANGED 側で行う
        self_resize_pending_ = false;
        dirty_ = true;
        return true;
    }

    // ウィンドウを画像の等倍の大きさにする。画面の作業領域に入りきらない場合は、
    // 縦横比を保って入る最大の大きさにする（画像はその中に縮小表示される）
    void fitWindowToImage(const Texture& t) {
        SDL_Rect usable{};
        if (SDL_GetDisplayUsableBounds(SDL_GetWindowDisplayIndex(window_), &usable) != 0) {
            std::fprintf(stderr, "画面の作業領域の取得失敗: %s\n", SDL_GetError());
            return;
        }
        int top = 0;
        int left = 0;
        int bottom = 0;
        int right = 0;
        // 表示前のウィンドウでは枠の大きさが分からず 0 になる。その場合は表示後に合わせ直す
        // （枠を 0 として計算すると、大きな画像でタイトルバーが画面外に出てしまうため）
        SDL_GetWindowBordersSize(window_, &top, &left, &bottom, &right);
        const bool first_show = !(SDL_GetWindowFlags(window_) & SDL_WINDOW_SHOWN);
        refit_after_show_ = (top | left | bottom | right) == 0 && first_show;

        const float ratio = pixelRatio();
        const float iw = t.width / ratio;
        const float ih = t.height / ratio;
        const float aw = static_cast<float>(usable.w - left - right);
        const float ah = static_cast<float>(usable.h - top - bottom);
        float s = std::min({1.0f, aw / iw, ah / ih});
        // GNOME（mutter）は、初めて表示するウィンドウの面積が作業領域の 80% を超えると自動で最大化する。
        // 最初はそれより小さく出し、表示後に本来の大きさへ合わせ直す
        constexpr float kMaxFirstShowArea = 0.75f;
        const float area_limit = kMaxFirstShowArea * usable.w * usable.h;
        if (first_show && iw * s * ih * s > area_limit) {
            s = std::sqrt(area_limit / (iw * ih));
            refit_after_show_ = true;
        }
        const int tw = std::max(1, static_cast<int>(iw * s));
        const int th = std::max(1, static_cast<int>(ih * s));

        int cw = 0;
        int ch = 0;
        SDL_GetWindowSize(window_, &cw, &ch);
        if (tw == cw && th == ch) return;
        self_resize_pending_ = true;
        SDL_SetWindowSize(window_, tw, th);

        if (has_anchor_) {
            // 起動時: 枠を含めたウィンドウ全体の中心をカーソルに合わせる
            has_anchor_ = refit_after_show_;
            SDL_Point frame{};
            if (placeAround(anchor_, tw + left + right, th + top + bottom, frame)) {
                SDL_SetWindowPosition(window_, frame.x + left, frame.y + top);
                return;
            }
        }

        // 大きくなったぶん画面外にはみ出さないよう、位置を作業領域内に収める
        int x = 0;
        int y = 0;
        SDL_GetWindowPosition(window_, &x, &y);
        const int nx = std::clamp(x, usable.x + left, std::max(usable.x + left, usable.x + usable.w - right - tw));
        const int ny = std::clamp(y, usable.y + top, std::max(usable.y + top, usable.y + usable.h - bottom - th));
        if (nx != x || ny != y) SDL_SetWindowPosition(window_, nx, ny);
    }

    const Texture* displayed() const {
        auto it = textures_.find(shown_);
        return it == textures_.end() ? nullptr : &it->second;
    }

    // ウィンドウ座標→描画座標（HiDPI で両者が異なる場合がある）
    float pixelRatio() const {
        int ww = 0;
        int wh = 0;
        int ow = 0;
        int oh = 0;
        SDL_GetWindowSize(window_, &ww, &wh);
        SDL_GetRendererOutputSize(renderer_, &ow, &oh);
        return ww > 0 ? static_cast<float>(ow) / ww : 1.0f;
    }

    // 自動配置中なら現在の倍率と位置を固定し、以降は手動の拡大・移動に切り替える
    void leaveAuto(const Texture& t) {
        if (zoom_ == Zoom::Manual) return;
        int ow = 0;
        int oh = 0;
        SDL_GetRendererOutputSize(renderer_, &ow, &oh);
        layout(t, ow, oh);
        zoom_ = Zoom::Manual;
    }

    void onWheel(float amount) {
        const Texture* t = displayed();
        if (!t || amount == 0.0f) return;
        leaveAuto(*t);

        // 100% で一度止める（引っかかり）。止まっている間はホイール量をため、
        // 同じ向きに 1 ノッチ分たまったら抜ける。タッチパッドの細かいスクロールでも素通りしないように
        if (std::fabs(scale_ - 1.0f) < 1e-4f) {
            if ((detent_wheel_ > 0.0f) != (amount > 0.0f)) detent_wheel_ = 0.0f;
            detent_wheel_ += amount;
            if (std::fabs(detent_wheel_) < 1.0f) {
                showScaleOverlay();
                dirty_ = true;
                return;
            }
            amount = detent_wheel_;
        }
        detent_wheel_ = 0.0f;

        int mx = 0;
        int my = 0;
        SDL_GetMouseState(&mx, &my);
        const float ratio = pixelRatio();
        const float px = mx * ratio;
        const float py = my * ratio;
        float next = std::clamp(scale_ * std::pow(kZoomStep, amount), kMinScale, kMaxScale);
        // 100% をまたぐ場合と、誤差で 100% ちょうどにならない場合（1/1.2×1.2 など）は 100% に止める
        if ((scale_ < 1.0f && next > 1.0f) || (scale_ > 1.0f && next < 1.0f) ||
            std::fabs(next - 1.0f) < 1e-3f) {
            next = 1.0f;
        }
        // カーソル下の画素が動かないように原点をずらす
        origin_x_ = px - (px - origin_x_) * (next / scale_);
        origin_y_ = py - (py - origin_y_) * (next / scale_);
        scale_ = next;
        if (scale_ == 1.0f) {
            // 等倍では原点を整数にそろえ、補間で画素がにじまないようにする
            origin_x_ = std::round(origin_x_);
            origin_y_ = std::round(origin_y_);
        }
        showScaleOverlay();
        updateTitle();
        dirty_ = true;
    }

    void onDrag(int dx, int dy) {
        const Texture* t = displayed();
        if (!t) return;
        leaveAuto(*t);
        const float ratio = pixelRatio();
        origin_x_ += dx * ratio;
        origin_y_ += dy * ratio;
        dirty_ = true;
    }

    void computeFit(const Texture& t, int ow, int oh) {
        scale_ = std::min(static_cast<float>(ow) / t.width, static_cast<float>(oh) / t.height);
        origin_x_ = (ow - t.width * scale_) * 0.5f;
        origin_y_ = (oh - t.height * scale_) * 0.5f;
    }

    // 自動モードの倍率と位置を、現在の描画領域の大きさから決める
    void layout(const Texture& t, int ow, int oh) {
        if (zoom_ == Zoom::Fit || (zoom_ == Zoom::ActualOrShrink && (t.width > ow || t.height > oh))) {
            computeFit(t, ow, oh);
        } else if (zoom_ == Zoom::ActualOrShrink) {
            // 原点を整数にそろえ、等倍時に補間で画素がにじまないようにする
            scale_ = 1.0f;
            origin_x_ = std::floor((ow - t.width) * 0.5f);
            origin_y_ = std::floor((oh - t.height) * 0.5f);
        }
    }

    void draw(const Texture& t) {
        int ow = 0;
        int oh = 0;
        SDL_GetRendererOutputSize(renderer_, &ow, &oh);
        layout(t, ow, oh);
        const SDL_FRect dst{origin_x_, origin_y_, t.width * scale_, t.height * scale_};
        SDL_RenderCopyF(renderer_, t.texture, nullptr, &dst);
    }

    // NVIDIA の OpenGL ドライバは、テクスチャに渡した画素をいったん CPU 側に複製し、
    // 初めて描画されたときに GPU へ送る。隣の画像を描かずに置いておくと、複製分（24MP で約 91MiB）
    // がメモリに残り、切り替えた瞬間に GPU への転送（約 10〜14ms）が起きる。
    // 1 ピクセルだけ描いて今のうちに GPU へ送らせる。描いた点は次の描画の Clear で消える
    void makeResident(const Texture& t) {
        const SDL_Rect dot{0, 0, 1, 1};
        SDL_RenderCopy(renderer_, t.texture, nullptr, &dot);
        SDL_RenderFlush(renderer_);
    }

    const Texture* ensureTexture(int index) {
        if (index < 0) return nullptr;
        if (auto it = textures_.find(index); it != textures_.end()) return &it->second;
        std::shared_ptr<Image> img = cache_.get(index, nullptr);
        if (!img) return nullptr;
        SDL_Texture* tex = SDL_CreateTexture(renderer_, SDL_PIXELFORMAT_RGBA32,
                                             SDL_TEXTUREACCESS_STATIC, img->width, img->height);
        if (!tex) {
            std::fprintf(stderr, "テクスチャ作成失敗: %s\n", SDL_GetError());
            return nullptr;
        }
        SDL_UpdateTexture(tex, nullptr, img->pixels.data(), img->width * 4);
        SDL_SetTextureScaleMode(tex, scaleMode());
        SDL_SetTextureBlendMode(tex, SDL_BLENDMODE_BLEND);
        Texture& t = textures_[index];
        t = Texture{tex, img->width, img->height};
        return &t;
    }

    // GPU メモリには現在・前後・表示中の画像だけ残す
    void pruneTextures() {
        const int n = static_cast<int>(files_.size());
        for (auto it = textures_.begin(); it != textures_.end();) {
            const int i = it->first;
            const bool keep = i == current_ || i == shown_ || i == (current_ + 1) % n ||
                              i == (current_ - 1 + n) % n;
            if (keep) {
                ++it;
            } else {
                SDL_DestroyTexture(it->second.texture);
                it = textures_.erase(it);
            }
        }
    }

    // 拡張子で判断できないファイルの中身を裏で判定する。キャッシュに無いと 1 件 0.1ms 以上かかり、
    // 数千件あると起動が目に見えて遅れるため、先に拡張子で分かった画像だけで表示を始める
    void startSniffer(std::vector<fs::path> candidates) {
        if (candidates.empty()) return;
        sniff_stop_ = false;
        const unsigned generation = ++sniff_generation_;
        sniffer_ = std::thread([this, generation, candidates = std::move(candidates)] {
            auto found = std::make_unique<std::vector<fs::path>>();
            for (const fs::path& p : candidates) {
                if (sniff_stop_) return;
                if (hasSupportedSignature(p)) found->push_back(p);
            }
            if (found->empty()) return;
            SDL_Event e{};
            e.type = sniff_event_;
            e.user.code = static_cast<Sint32>(generation);
            e.user.data1 = found.get();
            if (SDL_PushEvent(&e) == 1) found.release();
        });
    }

    void stopSniffer() {
        ++sniff_generation_;
        sniff_stop_ = true;
        if (sniffer_.joinable()) sniffer_.join();
    }

    // 中身で画像と分かったファイルを一覧に加える。表示中の画像・先読み・テクスチャは番号を付け替えて引き継ぐ
    void addFiles(std::vector<fs::path> found) {
        if (files_.empty() || found.empty()) return;
        std::vector<fs::path> merged = files_;
        merged.insert(merged.end(), found.begin(), found.end());
        sortNatural(merged);
        std::unordered_map<std::string, int> new_index;
        for (int i = 0; i < static_cast<int>(merged.size()); ++i) new_index.emplace(merged[i].string(), i);
        std::vector<int> old_to_new(files_.size());
        for (size_t i = 0; i < files_.size(); ++i) old_to_new[i] = new_index.at(files_[i].string());

        std::unordered_map<int, Texture> moved;
        for (auto& [i, t] : textures_) moved.emplace(old_to_new[i], t);
        textures_ = std::move(moved);
        current_ = old_to_new[current_];
        if (shown_ >= 0) shown_ = old_to_new[shown_];
        files_ = merged;
        cache_.remapFiles(std::move(merged), old_to_new, current_);
        // 前後の画像が変わったかもしれないので、GPU に置く画像を選び直す
        pruneTextures();
        updateTitle();
        dirty_ = true;
    }

    void clearTextures() {
        for (auto& [i, t] : textures_) SDL_DestroyTexture(t.texture);
        textures_.clear();
    }

    void updateTitle() {
        if (files_.empty()) return;
        std::string title = "[" + std::to_string(current_ + 1) + "/" + std::to_string(files_.size()) +
                            "] " + files_[current_].filename().u8string();
        std::string error;
        std::shared_ptr<Image> img = cache_.get(current_, &error);
        if (img) {
            title += "  " + std::to_string(img->width) + "x" + std::to_string(img->height);
            if (zoom_ == Zoom::Manual) title += "  " + std::to_string(static_cast<int>(std::lround(scale_ * 100))) + "%";
        } else if (!error.empty()) {
            title += "  (" + error + ")";
        } else if (!textures_.count(current_)) {
            title += "  (読み込み中)";
        }
        SDL_SetWindowTitle(window_, title.c_str());
    }

    SDL_Window* window_;
    SDL_Renderer* renderer_ = nullptr;
    const Uint32 ready_event_;
    const Uint32 sniff_event_;
    ImageCache cache_;
    ScaleOverlay overlay_{nullptr};
    // 中央の表示が補間方法の切り替えを知らせているとき true（false なら倍率）
    bool overlay_shows_filter_ = false;
    // 拡大縮小の補間。画素の形をそのまま見られるよう、既定は Nearest Neighbor
    bool nearest_ = true;

    std::vector<fs::path> files_;
    int current_ = -1;
    int shown_ = -1;
    int direction_ = 1;

    std::unordered_map<int, Texture> textures_;

    // Fit: ウィンドウいっぱい（拡大もする） / ActualOrShrink: 等倍、はみ出すなら縮小 / Manual: ホイール・ドラッグ後
    enum class Zoom { Fit, ActualOrShrink, Manual };
    Zoom zoom_ = Zoom::Fit;
    float scale_ = 1.0f;
    float origin_x_ = 0.0f;
    float origin_y_ = 0.0f;
    bool dragging_ = false;
    // 100% で止まっている間にたまったホイール量
    float detent_wheel_ = 0.0f;
    // 次に現在の画像を描くとき、ウィンドウを画像の大きさに合わせる
    bool window_fit_pending_ = false;
    // 起動時にウィンドウの中心を合わせるマウスカーソル位置
    SDL_Point anchor_{};
    bool has_anchor_ = false;
    bool refit_after_show_ = false;
    // 起動時、ウィンドウを画像の大きさに合わせ終えるまで表示を待つ
    bool show_pending_ = false;
    uint64_t show_deadline_ms_ = 0;
    // 自分で要求したリサイズの SIZE_CHANGED を、ユーザーのリサイズと区別するため
    bool self_resize_pending_ = false;

    bool running_ = true;
    bool dirty_ = true;

    // 拡張子で判断できないファイルの判定スレッド。sniff_generation_ はフォルダを開き直すたびに進め、
    // 古いフォルダの判定結果を捨てるのに使う
    std::thread sniffer_;
    std::atomic<bool> sniff_stop_{false};
    unsigned sniff_generation_ = 0;
};

}  // namespace

int main(int argc, char** argv) {
    // サムネイル作成はファイルマネージャーから画面無しで呼ばれるので、SDL を初期化しない
    if (argc > 1 && std::string(argv[1]) == "--thumbnail") return runThumbnailer(argc, argv);
    if (SDL_Init(SDL_INIT_VIDEO) != 0) {
        std::fprintf(stderr, "SDL_Init 失敗: %s\n", SDL_GetError());
        return 1;
    }
    // 補間はテクスチャごとに SDL_SetTextureScaleMode で指定する

    constexpr int kInitialW = 1280;
    constexpr int kInitialH = 800;
    const SDL_Point cursor = cursorPosition();
    SDL_Point pos{SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED};
    placeAround(cursor, kInitialW, kInitialH, pos);
    // 画像を渡されたときは、ウィンドウを画像の大きさに合わせてから表示する
    const Uint32 hidden = argc > 1 ? SDL_WINDOW_HIDDEN : 0;
    SDL_Window* window =
        SDL_CreateWindow("iv - 画像をドロップしてください", pos.x, pos.y, kInitialW, kInitialH,
                         SDL_WINDOW_RESIZABLE | SDL_WINDOW_ALLOW_HIGHDPI | hidden);
    if (!window) {
        std::fprintf(stderr, "ウィンドウ作成失敗: %s\n", SDL_GetError());
        SDL_Quit();
        return 1;
    }
    setWindowIcon(window);

    // 描画の準備（OpenGL の初期化）より先に画像を開き、フォルダの列挙とデコードを裏で進める。
    // テクスチャ上限はレンダラができるまで分からないので、ひとまず一般的な上限で読む
    constexpr int kAssumedMaxTexture = 16384;
    auto viewer = std::make_unique<Viewer>(window, kAssumedMaxTexture);
    if (argc > 1) viewer->openAtLaunch(fs::u8path(argv[1]), cursor);

    SDL_Renderer* renderer = SDL_CreateRenderer(window, -1, SDL_RENDERER_ACCELERATED);
    if (!renderer) renderer = SDL_CreateRenderer(window, -1, 0);
    if (!renderer) {
        std::fprintf(stderr, "レンダラ作成失敗: %s\n", SDL_GetError());
        viewer.reset();
        SDL_DestroyWindow(window);
        SDL_Quit();
        return 1;
    }

    SDL_RendererInfo info{};
    SDL_GetRendererInfo(renderer, &info);
    int max_dim = std::min(info.max_texture_width, info.max_texture_height);
    if (max_dim <= 0) max_dim = kAssumedMaxTexture;
    viewer->attachRenderer(renderer, max_dim);

    {
        // イベント駆動：入力かデコード完了が来るまで眠るので、待機中の CPU 使用率はほぼ 0
        while (viewer->running()) {
            SDL_Event e;
            // 倍率表示のフェード中だけは約 60fps で描画を進める
            const bool got = viewer->animating() ? SDL_WaitEventTimeout(&e, 16) : SDL_WaitEvent(&e);
            if (got) viewer->handle(e);
            while (SDL_PollEvent(&e)) viewer->handle(e);
            viewer->renderIfDirty();
            while (viewer->running() && !SDL_HasEvents(SDL_FIRSTEVENT, SDL_LASTEVENT) &&
                   viewer->uploadOneNeighbor()) {
            }
        }
    }

    // テクスチャはレンダラより先に破棄する必要がある
    viewer.reset();
    SDL_DestroyRenderer(renderer);
    SDL_DestroyWindow(window);
    SDL_Quit();
    return 0;
}
