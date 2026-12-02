#include <SDL.h>

#include <algorithm>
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

struct Texture {
    SDL_Texture* texture = nullptr;
    int width = 0;
    int height = 0;
};

class Viewer {
public:
    Viewer(SDL_Window* window, SDL_Renderer* renderer, int max_dim)
        : window_(window),
          renderer_(renderer),
          ready_event_(SDL_RegisterEvents(1)),
          cache_(decideCacheBudget(),
                 std::clamp(static_cast<int>(std::thread::hardware_concurrency()) / 2, 2, 4),
                 max_dim, [ev = ready_event_](int index) {
                     SDL_Event e{};
                     e.type = ev;
                     e.user.code = index;
                     SDL_PushEvent(&e);
                 }),
          overlay_(renderer) {}

    ~Viewer() { clearTextures(); }

    void open(const fs::path& target) {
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
        std::vector<fs::path> files = listImagesInDirectory(dir);
        if (files.empty()) {
            SDL_SetWindowTitle(window_, ("画像がありません: " + dir.string()).c_str());
            return;
        }
        int index = 0;
        if (!wanted.empty()) {
            auto it = std::find_if(files.begin(), files.end(), [&](const fs::path& p) {
                return p.filename() == wanted.filename();
            });
            if (it == files.end()) {
                SDL_SetWindowTitle(window_, ("未対応のファイル: " + wanted.filename().string()).c_str());
                return;
            }
            index = static_cast<int>(it - files.begin());
        }

        clearTextures();
        files_ = files;
        current_ = index;
        shown_ = -1;
        direction_ = 1;
        zoom_ = Zoom::Fit;
        cache_.setFiles(std::move(files), index);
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
                        overlay_.trigger();
                    }
                    updateTitle();
                    dirty_ = true;
                } else if (e.window.event == SDL_WINDOWEVENT_EXPOSED) {
                    dirty_ = true;
                }
                break;
            default:
                if (e.type == ready_event_) {
                    if (e.user.code == current_) {
                        updateTitle();
                        dirty_ = true;
                    }
                }
                break;
        }
    }

    void renderIfDirty() {
        if (!dirty_) return;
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
            overlay_.draw(static_cast<int>(std::lround(scale_ * 100)), ow, oh);
        }
        SDL_RenderPresent(renderer_);
        // フェードアウト中は次のフレームも描く
        if (overlay_.active()) dirty_ = true;
    }

    // アニメーション中は、入力が無くても一定間隔で描画ループを回す必要がある
    bool animating() const { return overlay_.active(); }

    // 隣の画像を空き時間に GPU へ転送しておき、切り替え時の転送待ちをなくす
    bool uploadOneNeighbor() {
        if (files_.empty()) return false;
        const int n = static_cast<int>(files_.size());
        for (int d : {direction_, -direction_}) {
            const int i = ((current_ + d) % n + n) % n;
            if (textures_.count(i)) continue;
            if (ensureTexture(i)) return true;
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
            default:
                break;
        }
    }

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
        // 取得できない環境では 0 のまま（枠の分だけ大きめになるだけ）
        SDL_GetWindowBordersSize(window_, &top, &left, &bottom, &right);

        const float ratio = pixelRatio();
        const float iw = t.width / ratio;
        const float ih = t.height / ratio;
        const float aw = static_cast<float>(usable.w - left - right);
        const float ah = static_cast<float>(usable.h - top - bottom);
        const float s = std::min({1.0f, aw / iw, ah / ih});
        const int tw = std::max(1, static_cast<int>(iw * s));
        const int th = std::max(1, static_cast<int>(ih * s));

        int cw = 0;
        int ch = 0;
        SDL_GetWindowSize(window_, &cw, &ch);
        if (tw == cw && th == ch) return;
        self_resize_pending_ = true;
        SDL_SetWindowSize(window_, tw, th);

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
                overlay_.trigger();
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
        overlay_.trigger();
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
        SDL_SetTextureScaleMode(tex, SDL_ScaleModeLinear);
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
    SDL_Renderer* renderer_;
    const Uint32 ready_event_;
    ImageCache cache_;
    ScaleOverlay overlay_;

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
    // 自分で要求したリサイズの SIZE_CHANGED を、ユーザーのリサイズと区別するため
    bool self_resize_pending_ = false;

    bool running_ = true;
    bool dirty_ = true;
};

}  // namespace

int main(int argc, char** argv) {
    if (SDL_Init(SDL_INIT_VIDEO) != 0) {
        std::fprintf(stderr, "SDL_Init 失敗: %s\n", SDL_GetError());
        return 1;
    }
    // 拡大時の補間をバイリニアにする（テクスチャ単位でも指定するが、古いバックエンド向けの保険）
    SDL_SetHint(SDL_HINT_RENDER_SCALE_QUALITY, "linear");

    SDL_Window* window =
        SDL_CreateWindow("iv - 画像をドロップしてください", SDL_WINDOWPOS_CENTERED,
                         SDL_WINDOWPOS_CENTERED, 1280, 800,
                         SDL_WINDOW_RESIZABLE | SDL_WINDOW_ALLOW_HIGHDPI);
    if (!window) {
        std::fprintf(stderr, "ウィンドウ作成失敗: %s\n", SDL_GetError());
        SDL_Quit();
        return 1;
    }
    setWindowIcon(window);
    SDL_Renderer* renderer = SDL_CreateRenderer(window, -1, SDL_RENDERER_ACCELERATED);
    if (!renderer) renderer = SDL_CreateRenderer(window, -1, 0);
    if (!renderer) {
        std::fprintf(stderr, "レンダラ作成失敗: %s\n", SDL_GetError());
        SDL_DestroyWindow(window);
        SDL_Quit();
        return 1;
    }

    SDL_RendererInfo info{};
    SDL_GetRendererInfo(renderer, &info);
    int max_dim = std::min(info.max_texture_width, info.max_texture_height);
    if (max_dim <= 0) max_dim = 16384;

    {
        Viewer viewer(window, renderer, max_dim);
        if (argc > 1) viewer.open(fs::u8path(argv[1]));

        // イベント駆動：入力かデコード完了が来るまで眠るので、待機中の CPU 使用率はほぼ 0
        while (viewer.running()) {
            SDL_Event e;
            // 倍率表示のフェード中だけは約 60fps で描画を進める
            const bool got = viewer.animating() ? SDL_WaitEventTimeout(&e, 16) : SDL_WaitEvent(&e);
            if (got) viewer.handle(e);
            while (SDL_PollEvent(&e)) viewer.handle(e);
            viewer.renderIfDirty();
            while (viewer.running() && !SDL_HasEvents(SDL_FIRSTEVENT, SDL_LASTEVENT) &&
                   viewer.uploadOneNeighbor()) {
            }
        }
    }

    SDL_DestroyRenderer(renderer);
    SDL_DestroyWindow(window);
    SDL_Quit();
    return 0;
}
