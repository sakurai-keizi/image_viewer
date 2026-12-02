#pragma once

#include <SDL.h>

#include <cstdint>
#include <string>

// 画面中央に表示倍率（例: "100%"）や補間方法（例: "NEAREST"）を大きく出し、しばらくしてフェードアウトさせる。
// フォントライブラリに依存しないよう、数字は 7 セグメント風、英字は 5x7 ドットの図形で描く。
class ScaleOverlay {
public:
    explicit ScaleOverlay(SDL_Renderer* renderer) : renderer_(renderer) {}
    ~ScaleOverlay();

    ScaleOverlay(const ScaleOverlay&) = delete;
    ScaleOverlay& operator=(const ScaleOverlay&) = delete;

    // 表示を開始（表示中なら時間を延長）する
    void trigger();

    // レンダラが後から作られる場合に使う。描画前に必ず設定すること
    void setRenderer(SDL_Renderer* renderer) { renderer_ = renderer; }

    // 表示中でもすぐに消す
    void hide() { shown_ = false; }

    // フェードアウトが終わるまで true。この間は再描画を続ける必要がある
    bool active() const;

    // 現在の描画先（画面）の中央に text を描く。使える文字は数字・'%'・下記フォントにある大文字英字
    void draw(const std::string& text, int output_w, int output_h);

private:
    void rebuild(const std::string& text, int glyph_h);

    SDL_Renderer* renderer_;
    SDL_Texture* texture_ = nullptr;
    int texture_w_ = 0;
    int texture_h_ = 0;
    std::string cached_text_;
    int cached_glyph_h_ = 0;
    uint64_t start_ms_ = 0;
    bool shown_ = false;
};
