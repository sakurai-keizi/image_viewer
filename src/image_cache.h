#pragma once

#include <condition_variable>
#include <cstddef>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include "decoder.h"

// 現在の画像を中心に、前後の画像をバックグラウンドでデコードして保持する。
// メモリ予算を超える場合は、現在位置から遠いものから捨て、それ以上の先読みを止める。
class ImageCache {
public:
    // on_ready はワーカースレッドから呼ばれる（デコード完了・失敗時。引数は画像の番号）
    ImageCache(size_t budget_bytes, int threads, int max_dim, std::function<void(int)> on_ready);
    ~ImageCache();

    ImageCache(const ImageCache&) = delete;
    ImageCache& operator=(const ImageCache&) = delete;

    // フォルダを切り替える。保持中の画像はすべて破棄する
    void setFiles(std::vector<std::filesystem::path> files, int current);

    // 同じフォルダのままファイルを追加する。old_to_new[i] は旧番号 i の新しい番号。
    // 保持中・デコード中の画像は捨てずに新しい番号へ付け替える
    void remapFiles(std::vector<std::filesystem::path> files, const std::vector<int>& old_to_new,
                    int current);

    // 表示位置を変える。direction (+1/-1) の側を多めに先読みする
    void setCurrent(int current, int direction);

    // デコード済みなら画像を返す。失敗していれば error に理由を入れて nullptr を返す
    std::shared_ptr<Image> get(int index, std::string* error) const;

    size_t usedBytes() const;

    // デコード時の縮小上限を下げる。既に上限を超えて読んだ画像は捨てて読み直す
    void setMaxDim(int max_dim);

private:
    enum class State { Loading, Ready, Failed };
    struct Slot {
        State state = State::Loading;
        std::shared_ptr<Image> image;
        std::string error;
    };

    void workerLoop();
    void rebuildOrder();
    bool pickTask(int& index) const;
    int rankOf(int index) const;
    bool makeRoom(size_t bytes, int rank);

    const size_t budget_;
    int max_dim_;
    const std::function<void(int)> on_ready_;

    mutable std::mutex mutex_;
    std::condition_variable cv_;
    bool stop_ = false;

    std::vector<std::filesystem::path> files_;
    int current_ = 0;
    int direction_ = 1;
    unsigned generation_ = 0;

    // 先読みの優先順（先頭ほど優先）と、番号→順位の逆引き
    std::vector<int> order_;
    std::unordered_map<int, int> rank_;
    // メモリ予算が尽きた順位。これ以降の順位は先読みしない
    int rank_limit_ = 0;

    std::unordered_map<int, Slot> slots_;
    size_t used_ = 0;

    std::vector<std::thread> workers_;
};
