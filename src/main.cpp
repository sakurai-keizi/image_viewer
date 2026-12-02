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
                 }) {}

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
        fit_ = true;
        cache_.setFiles(std::move(files), index);
        updateTitle();
        dirty_ = true;
    }

    void step(int delta) {
        if (files_.empty()) return;
        const int n = static_cast<int>(files_.size());
        direction_ = delta >= 0 ? 1 : -1;
        current_ = ((current_ + delta) % n + n) % n;
        fit_ = true;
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
                    // 手動で拡大していても、ウィンドウの大きさが変わったら全体が収まるよう合わせ直す
                    if (!fit_) {
                        fit_ = true;
                        updateTitle();
                    }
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

        if (const Texture* t = ensureTexture(current_)) {
            shown_ = current_;
            draw(*t);
        } else if (auto it = textures_.find(shown_); it != textures_.end()) {
            // 次の画像のデコード待ちの間は、黒画面にせず直前の画像を出しておく
            draw(it->second);
        }
        SDL_RenderPresent(renderer_);
    }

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
                fit_ = true;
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
    void setFullscreen(bool on) {
        if (on == isFullscreen()) return;
        if (SDL_SetWindowFullscreen(window_, on ? SDL_WINDOW_FULLSCREEN_DESKTOP : 0) != 0) {
            std::fprintf(stderr, "フルスクリーン切り替え失敗: %s\n", SDL_GetError());
        }
        // 倍率の合わせ直しは、大きさの変化を受けた SDL_WINDOWEVENT_SIZE_CHANGED 側で行う
        dirty_ = true;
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

    // 自動フィット中なら現在のフィット値を固定し、以降は手動の拡大・移動に切り替える
    void leaveFit(const Texture& t) {
        if (!fit_) return;
        int ow = 0;
        int oh = 0;
        SDL_GetRendererOutputSize(renderer_, &ow, &oh);
        computeFit(t, ow, oh);
        fit_ = false;
    }

    void onWheel(float amount) {
        const Texture* t = displayed();
        if (!t || amount == 0.0f) return;
        leaveFit(*t);
        int mx = 0;
        int my = 0;
        SDL_GetMouseState(&mx, &my);
        const float ratio = pixelRatio();
        const float px = mx * ratio;
        const float py = my * ratio;
        const float next = std::clamp(scale_ * std::pow(kZoomStep, amount), kMinScale, kMaxScale);
        // カーソル下の画素が動かないように原点をずらす
        origin_x_ = px - (px - origin_x_) * (next / scale_);
        origin_y_ = py - (py - origin_y_) * (next / scale_);
        scale_ = next;
        updateTitle();
        dirty_ = true;
    }

    void onDrag(int dx, int dy) {
        const Texture* t = displayed();
        if (!t) return;
        leaveFit(*t);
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

    void draw(const Texture& t) {
        int ow = 0;
        int oh = 0;
        SDL_GetRendererOutputSize(renderer_, &ow, &oh);
        if (fit_) computeFit(t, ow, oh);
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
            if (!fit_) title += "  " + std::to_string(static_cast<int>(std::lround(scale_ * 100))) + "%";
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

    std::vector<fs::path> files_;
    int current_ = -1;
    int shown_ = -1;
    int direction_ = 1;

    std::unordered_map<int, Texture> textures_;

    bool fit_ = true;
    float scale_ = 1.0f;
    float origin_x_ = 0.0f;
    float origin_y_ = 0.0f;
    bool dragging_ = false;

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
            if (SDL_WaitEvent(&e)) viewer.handle(e);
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
