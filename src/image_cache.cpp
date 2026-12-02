#include "image_cache.h"

#include <algorithm>
#include <climits>

namespace {
// 進行方向に多め、逆方向に少なめ。実際の上限はメモリ予算で決まる
constexpr int kForward = 16;
constexpr int kBackward = 8;
}  // namespace

ImageCache::ImageCache(size_t budget_bytes, int threads, int max_dim,
                       std::function<void(int)> on_ready)
    : budget_(budget_bytes), max_dim_(max_dim), on_ready_(std::move(on_ready)) {
    for (int i = 0; i < threads; ++i) workers_.emplace_back([this] { workerLoop(); });
}

ImageCache::~ImageCache() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        stop_ = true;
    }
    cv_.notify_all();
    for (auto& t : workers_) t.join();
}

void ImageCache::setFiles(std::vector<std::filesystem::path> files, int current) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        files_ = std::move(files);
        slots_.clear();
        used_ = 0;
        ++generation_;
        current_ = current;
        direction_ = 1;
        rebuildOrder();
    }
    cv_.notify_all();
}

void ImageCache::setCurrent(int current, int direction) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        current_ = current;
        direction_ = direction >= 0 ? 1 : -1;
        rebuildOrder();
    }
    cv_.notify_all();
}

std::shared_ptr<Image> ImageCache::get(int index, std::string* error) const {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = slots_.find(index);
    if (it == slots_.end()) return nullptr;
    if (it->second.state == State::Failed && error) *error = it->second.error;
    return it->second.image;
}

size_t ImageCache::usedBytes() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return used_;
}

void ImageCache::rebuildOrder() {
    order_.clear();
    rank_.clear();
    const int n = static_cast<int>(files_.size());
    if (n > 0) {
        // 端で折り返す（最後の次は最初）ので、番号は剰余で正規化する
        auto add = [&](long i) {
            const int k = static_cast<int>(((i % n) + n) % n);
            if (rank_.emplace(k, static_cast<int>(order_.size())).second) order_.push_back(k);
        };
        add(current_);
        for (int k = 1; k <= std::max(kForward, kBackward); ++k) {
            if (k <= kForward) add(static_cast<long>(current_) + static_cast<long>(direction_) * k);
            if (k <= kBackward) add(static_cast<long>(current_) - static_cast<long>(direction_) * k);
        }
    }
    rank_limit_ = static_cast<int>(order_.size());
}

int ImageCache::rankOf(int index) const {
    auto it = rank_.find(index);
    return it == rank_.end() ? INT_MAX : it->second;
}

bool ImageCache::pickTask(int& index) const {
    for (int r = 0; r < rank_limit_; ++r) {
        if (slots_.find(order_[r]) == slots_.end()) {
            index = order_[r];
            return true;
        }
    }
    return false;
}

bool ImageCache::makeRoom(size_t bytes, int rank) {
    while (used_ + bytes > budget_) {
        int victim = -1;
        int worst = rank;
        for (const auto& [i, s] : slots_) {
            if (s.state != State::Ready) continue;
            const int r = rankOf(i);
            if (r > worst) {
                worst = r;
                victim = i;
            }
        }
        if (victim < 0) {
            // 表示中の画像だけは予算を超えても保持する
            return rank == 0;
        }
        // 先読み範囲内のものを追い出したら、そこから先は再デコードしない（行ったり来たりを防ぐ）
        if (worst != INT_MAX) rank_limit_ = std::min(rank_limit_, worst);
        used_ -= slots_[victim].image->bytes();
        slots_.erase(victim);
    }
    return true;
}

void ImageCache::workerLoop() {
    std::unique_lock<std::mutex> lock(mutex_);
    for (;;) {
        int index = -1;
        cv_.wait(lock, [&] { return stop_ || pickTask(index); });
        if (stop_) return;

        slots_[index].state = State::Loading;
        const std::filesystem::path path = files_[index];
        const unsigned generation = generation_;

        lock.unlock();
        std::string error;
        std::shared_ptr<Image> image = decodeImage(path, max_dim_, error);
        lock.lock();

        // デコード中にフォルダが切り替わっていたら結果は捨てる
        if (generation != generation_) continue;

        if (!image) {
            Slot& slot = slots_[index];
            slot.state = State::Failed;
            slot.error = error;
            lock.unlock();
            on_ready_(index);
            lock.lock();
            continue;
        }

        const int rank = rankOf(index);
        if (rank >= rank_limit_ || !makeRoom(image->bytes(), rank)) {
            // デコード中に先読み範囲外へ外れた、またはメモリ予算が尽きた
            slots_.erase(index);
            if (rank != INT_MAX) rank_limit_ = std::min(rank_limit_, rank);
            continue;
        }
        Slot& slot = slots_[index];
        slot.state = State::Ready;
        slot.image = std::move(image);
        used_ += slot.image->bytes();
        lock.unlock();
        on_ready_(index);
        lock.lock();
    }
}
