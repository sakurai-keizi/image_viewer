#include "scale_overlay.h"

#include <algorithm>
#include <cstdio>
#include <string>

namespace {

constexpr uint64_t kHoldMs = 1000;  // はっきり見せる時間
constexpr uint64_t kFadeMs = 1000;  // その後フェードアウトにかける時間
constexpr uint8_t kPanelAlpha = 150;

// 7 セグメントの点灯パターン（bit0=上, 1=右上, 2=右下, 3=下, 4=左下, 5=左上, 6=中央）
constexpr uint8_t kDigitSegments[10] = {
    0x3F, 0x06, 0x5B, 0x4F, 0x66, 0x6D, 0x7D, 0x07, 0x7F, 0x6F,
};

// 英字の 5x7 ドット（各行の下位 5 ビット、bit4 が左端）。補間方法の表示に使う文字だけ持つ
struct LetterGlyph {
    char ch;
    uint8_t rows[7];
};
constexpr LetterGlyph kLetters[] = {
    {'A', {0x0E, 0x11, 0x11, 0x1F, 0x11, 0x11, 0x11}},
    {'B', {0x1E, 0x11, 0x11, 0x1E, 0x11, 0x11, 0x1E}},
    {'E', {0x1F, 0x10, 0x10, 0x1E, 0x10, 0x10, 0x1F}},
    {'I', {0x0E, 0x04, 0x04, 0x04, 0x04, 0x04, 0x0E}},
    {'L', {0x10, 0x10, 0x10, 0x10, 0x10, 0x10, 0x1F}},
    {'N', {0x11, 0x19, 0x15, 0x13, 0x11, 0x11, 0x11}},
    {'R', {0x1E, 0x11, 0x11, 0x1E, 0x14, 0x12, 0x11}},
    {'S', {0x0F, 0x10, 0x10, 0x0E, 0x01, 0x01, 0x1E}},
    {'T', {0x1F, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04}},
};

const LetterGlyph* findLetter(char ch) {
    for (const LetterGlyph& g : kLetters) {
        if (g.ch == ch) return &g;
    }
    return nullptr;
}

// 文字の幅（高さ h に対する）。英字はドットを正方形にするため数字より広い
float glyphWidth(char ch, float h) { return findLetter(ch) ? h * 5.0f / 7.0f : h * 0.55f; }

void fillRect(SDL_Renderer* r, float x, float y, float w, float h) {
    const SDL_FRect rect{x, y, w, h};
    SDL_RenderFillRectF(r, &rect);
}

// テクスチャに描いてから一括で半透明にするので、セグメント同士の重なりは気にしなくてよい
void drawDigit(SDL_Renderer* r, int digit, float x, float y, float w, float h, float t) {
    const uint8_t s = kDigitSegments[digit];
    const float half = h * 0.5f;
    if (s & 0x01) fillRect(r, x, y, w, t);
    if (s & 0x02) fillRect(r, x + w - t, y, t, half + t * 0.5f);
    if (s & 0x04) fillRect(r, x + w - t, y + half - t * 0.5f, t, half + t * 0.5f);
    if (s & 0x08) fillRect(r, x, y + h - t, w, t);
    if (s & 0x10) fillRect(r, x, y + half - t * 0.5f, t, half + t * 0.5f);
    if (s & 0x20) fillRect(r, x, y, t, half + t * 0.5f);
    if (s & 0x40) fillRect(r, x, y + half - t * 0.5f, w, t);
}

void drawLetter(SDL_Renderer* r, const LetterGlyph& g, float x, float y, float h) {
    const float cell = h / 7.0f;
    for (int row = 0; row < 7; ++row) {
        for (int col = 0; col < 5; ++col) {
            if (g.rows[row] & (0x10 >> col)) fillRect(r, x + col * cell, y + row * cell, cell, cell);
        }
    }
}

void drawRing(SDL_Renderer* r, float x, float y, float size, float t) {
    fillRect(r, x, y, size, t);
    fillRect(r, x, y + size - t, size, t);
    fillRect(r, x, y, t, size);
    fillRect(r, x + size - t, y, t, size);
}

void drawPercent(SDL_Renderer* r, float x, float y, float w, float h, float t) {
    const float ring = w * 0.42f;
    drawRing(r, x, y, ring, t * 0.8f);
    drawRing(r, x + w - ring, y + h - ring, ring, t * 0.8f);
    // 左下→右上の斜線を、太さ t の平行四辺形（三角形 2 枚）で描く
    const SDL_Color c{255, 255, 255, 255};
    const float dx = t * 0.6f;
    const SDL_Vertex v[4] = {
        {{x, y + h}, c, {0, 0}},
        {{x + dx, y + h}, c, {0, 0}},
        {{x + w, y}, c, {0, 0}},
        {{x + w - dx, y}, c, {0, 0}},
    };
    const int indices[6] = {0, 1, 2, 0, 2, 3};
    SDL_RenderGeometry(r, nullptr, v, 4, indices, 6);
}

}  // namespace

ScaleOverlay::~ScaleOverlay() {
    if (texture_) SDL_DestroyTexture(texture_);
}

void ScaleOverlay::trigger() {
    start_ms_ = SDL_GetTicks64();
    shown_ = true;
}

bool ScaleOverlay::active() const {
    return shown_ && SDL_GetTicks64() - start_ms_ < kHoldMs + kFadeMs;
}

void ScaleOverlay::rebuild(const std::string& text, int glyph_h) {
    const float h = static_cast<float>(glyph_h);
    const float gap = h * 0.22f;
    const float thick = h * 0.12f;
    const float pad = h * 0.4f;
    float text_w = 0.0f;
    for (char ch : text) text_w += glyphWidth(ch, h);
    if (!text.empty()) text_w += gap * (text.size() - 1);

    const int tw = static_cast<int>(text_w + pad * 2);
    const int th = static_cast<int>(h + pad * 2);
    if (!texture_ || tw != texture_w_ || th != texture_h_) {
        if (texture_) SDL_DestroyTexture(texture_);
        texture_ = SDL_CreateTexture(renderer_, SDL_PIXELFORMAT_RGBA32, SDL_TEXTUREACCESS_TARGET, tw, th);
        if (!texture_) {
            std::fprintf(stderr, "倍率表示用テクスチャ作成失敗: %s\n", SDL_GetError());
            return;
        }
        SDL_SetTextureBlendMode(texture_, SDL_BLENDMODE_BLEND);
        texture_w_ = tw;
        texture_h_ = th;
    }

    SDL_SetRenderTarget(renderer_, texture_);
    // 下地の半透明をそのまま書き込みたいので、ブレンドせず上書きする
    SDL_SetRenderDrawBlendMode(renderer_, SDL_BLENDMODE_NONE);
    SDL_SetRenderDrawColor(renderer_, 0, 0, 0, kPanelAlpha);
    SDL_RenderClear(renderer_);
    SDL_SetRenderDrawColor(renderer_, 255, 255, 255, 255);
    float x = pad;
    for (char ch : text) {
        const float w = glyphWidth(ch, h);
        if (const LetterGlyph* g = findLetter(ch)) {
            drawLetter(renderer_, *g, x, pad, h);
        } else if (ch == '%') {
            drawPercent(renderer_, x, pad, w, h, thick);
        } else if (ch >= '0' && ch <= '9') {
            drawDigit(renderer_, ch - '0', x, pad, w, h, thick);
        }
        x += w + gap;
    }
    SDL_SetRenderTarget(renderer_, nullptr);
    cached_text_ = text;
    cached_glyph_h_ = glyph_h;
}

void ScaleOverlay::draw(const std::string& text, int output_w, int output_h) {
    if (!active()) {
        shown_ = false;
        return;
    }
    // 画面の短辺の 1/8 程度。小さいウィンドウでも読め、大画面でも邪魔になりすぎない大きさ
    const int glyph_h = std::clamp(std::min(output_w, output_h) / 8, 32, 240);
    if (!texture_ || text != cached_text_ || glyph_h != cached_glyph_h_) rebuild(text, glyph_h);
    if (!texture_) return;

    const uint64_t elapsed = SDL_GetTicks64() - start_ms_;
    float alpha = 1.0f;
    if (elapsed > kHoldMs) alpha = 1.0f - static_cast<float>(elapsed - kHoldMs) / kFadeMs;
    SDL_SetTextureAlphaMod(texture_, static_cast<uint8_t>(std::clamp(alpha, 0.0f, 1.0f) * 255));

    const SDL_Rect dst{(output_w - texture_w_) / 2, (output_h - texture_h_) / 2, texture_w_, texture_h_};
    SDL_RenderCopy(renderer_, texture_, nullptr, &dst);
}
